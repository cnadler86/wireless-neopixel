from machine import Pin, freq
from neopixel import NeoPixel
try:
    import config
except ImportError:
    with open('config.py', 'w') as f:
        f.write("LED_PIN = 48\n")
        f.write("LED_COUNT = 1\n")
        f.write("red = 100\n")
        f.write("green = 100\n")
        f.write("blue = 100\n")
    import config

# Hardware Setup
np = NeoPixel(Pin(config.LED_PIN), config.LED_COUNT)  
np.fill((config.red, config.green, config.blue))
np.write()

# Konfiguration
DEBUG = True
WIFI_SSID = 'Zopilote'
WIFI_PASSWORD = '2018@Ihringen'
MQTT_SERVER = '192.168.178.88'
MQTT_PORT = 1883
HOSTNAME= "Nachtlicht"
QOS=0
FREQUENCY = 80000000
DEFAULT_TIMER = 60*15
LED_PIN = config.LED_PIN
LED_COUNT = config.LED_COUNT

### -------------------- ###
import asyncio
import json
import time

from machine import deepsleep, reset_cause, DEEPSLEEP_RESET
from network import WLAN, STA_IF, hostname
from sys import print_exception

def debug_print(*args):
    if DEBUG:
        print("[DEBUG]", *args)

def setup_wifi():
    """WLAN-Verbindung herstellen"""
    debug_print("setup_wifi: Starte WLAN-Verbindung")
    hostname(HOSTNAME)
    sta = WLAN(STA_IF)
    sta.active(False)
    time.sleep(1)
    sta.active(True)
    if not sta.isconnected():
        debug_print(f"Verbinde mit {controller.wifi_ssid} ...")
        sta.connect(controller.wifi_ssid, controller.wifi_password)
        timeout = 0
        while not sta.isconnected() and timeout < 10:
            time.sleep(0.5)
            timeout += 1
        if not sta.isconnected():
            debug_print("WLAN Verbindung fehlgeschlagen!")
            return None
    local_ip = sta.ifconfig()[0]
    sta.config(pm=sta.PM_POWERSAVE)  # Deaktiviert Power Management
    debug_print(f"WLAN verbunden: http://{local_ip}")
    return local_ip

try:
    from umqtt import MQTTClient
    from umqtt import config as mqtt_config
except ImportError:
    if setup_wifi():
        import mip
        mip.install("github:peterhinch/micropython-mqtt")
        from umqtt import MQTTClient
        from umqtt import config as mqtt_config
try:
    from microdot import Microdot, Response
    from microdot.websocket import with_websocket
    from microdot.cors import CORS
except ImportError:
    print("please install microdot.")

freq(FREQUENCY)

class Color:
    """Dataclass für RGB-Farben"""
    def __init__(self, r=255, g=255, b=255):
        self.r = max(0, min(255, r))
        self.g = max(0, min(255, g))
        self.b = max(0, min(255, b))
    
    def to_tuple(self):
        return (self.r, self.g, self.b)
    
    def __str__(self):
        return f"Color(r={self.r}, g={self.g}, b={self.b})"

class LedController:
    """LED Controller Klasse mit verbesserter Architektur"""
    def __init__(self, neopixel_obj, initial_color, 
                 wifi_ssid=WIFI_SSID, wifi_password=WIFI_PASSWORD,
                 mqtt_server=MQTT_SERVER, mqtt_port=MQTT_PORT, 
                 timer_duration=DEFAULT_TIMER):
        self.np = neopixel_obj
        self._color = initial_color  # Private Attribut
        self.wifi_ssid = wifi_ssid
        self.wifi_password = wifi_password
        self.mqtt_server = mqtt_server
        self.mqtt_port = mqtt_port
        
        # State properties
        self.on = False
        if timer_duration:
            self.timer_active = True
            self.timer_end = time.time() + timer_duration
            self.timer_type = 'delay'
        else:
            self.timer_active = False
            self.timer_end = None
            self.timer_type = None
        self.timer_remaining = 0
        self.rainbow = False
        self.rainbow_step = 1
        self.rainbow_wait_ms = 250
        self.rainbow_start_pos = 0  # Startposition für Rainbow in Wheel-Koordinaten
        
        # Websocket und MQTT
        self.websocket_clients = set()
        self.client = None
        
        # Rainbow Task
        self.rainbow_task = None
        
        # Callback-Listen für automatisches Broadcasting/Publishing
        self._broadcast_callbacks = []
        self._publish_callbacks = []
    
    @property
    def color(self):
        """Getter für color property"""
        return self._color
    
    @color.setter
    def color(self, new_color):
        """Setter für color property - triggert automatisch Broadcasting/Publishing"""
        if isinstance(new_color, Color):
            self._color = new_color
        elif isinstance(new_color, (tuple, list)) and len(new_color) == 3:
            self._color = Color(*new_color)
        else:
            raise ValueError("Color muss vom Typ Color oder (r,g,b) tuple/list sein")
        
        # Rainbow-Position aktualisieren falls Rainbow nicht aktiv ist
        if not self.rainbow:
            self.rainbow_start_pos = rgb_to_wheel_pos(self._color.r, self._color.g, self._color.b)
        
        # LED automatisch aktualisieren
        self.update_led()
        
        # Automatisches Broadcasting/Publishing
        self._trigger_sync_updates()
    
    def _trigger_sync_updates(self):
        """Triggert Broadcasting und Publishing für Synchronisation"""
        
        # Broadcasting an WebSocket-Clients
        if self.websocket_clients:
            asyncio.create_task(self._broadcast_state())
        
        # Publishing über MQTT
        if self.client:
            asyncio.create_task(self._publish_status())
    
    async def _broadcast_state(self):
        """Interner Broadcasting-Handler"""
        if self.websocket_clients:
            debug_print(f"Auto-broadcast state: {self.state}")
            message = json.dumps(self.state)
            disconnected = set()
            for ws in self.websocket_clients:
                try:
                    await ws.send(message)
                except Exception:
                    debug_print("WebSocket Client disconnected beim Auto-Senden")
                    disconnected.add(ws)
            self.websocket_clients.difference_update(disconnected)
    
    async def _publish_status(self):
        """Interner MQTT Publishing-Handler"""
        if self.client:
            try:
                await self.client.publish(PUBLISH_TOPICS['status'], 'online', retain=False, qos=QOS)
                await self.client.publish(PUBLISH_TOPICS['rgb'], f'{self.color.r},{self.color.g},{self.color.b}', retain=False, qos=QOS)
                await self.client.publish(PUBLISH_TOPICS['on'], 'true' if self.on else 'false', retain=False, qos=QOS)
                debug_print("Auto-published status über MQTT")
            except Exception as e:
                debug_print(f"Auto-MQTT Publish Error: {e}")
    
    @property
    def state(self):
        """State als Dict für JSON serialization - inkl. default_timer"""
        return {
            "on": self.on,
            "r": self.color.r,
            "g": self.color.g,
            "b": self.color.b,
            "timer_active": self.timer_active,
            "timer_end": self.timer_end,
            "timer_type": self.timer_type,
            "timer_remaining": self.timer_remaining,
            "rainbow": self.rainbow,
            "rainbow_step": self.rainbow_step,
            "rainbow_wait_ms": self.rainbow_wait_ms,
            "default_timer": DEFAULT_TIMER // 60  # Minuten
        }
    
    def update_led(self, color=None):
        """LED-Strip aktualisieren"""
        if self.on:
            if color is None:
                color = self.color.to_tuple()
            else:
                color = (max(0, min(255, color[0])),
                        max(0, min(255, color[1])),
                        max(0, min(255, color[2])))
        else:
            color = (0, 0, 0)
        debug_print(f"LED Farbe gesetzt: {color}")
        self.np.fill(color)
        self.np.write()

# Globales LedController Objekt erstellen
current_color = Color(config.red, config.green, config.blue)
controller = LedController(np, current_color)
controller.on = True
controller.update_led()

def save_state():
    """State in Flash speichern"""
    try:
        if controller.on or controller.color.r != 0 or controller.color.g != 0 or controller.color.b != 0:
            with open('config.py', 'w') as config_file:
                config_file.write(f"red = {controller.color.r}\n")
                config_file.write(f"green = {controller.color.g}\n")
                config_file.write(f"blue = {controller.color.b}\n")
                config_file.write(f"LED_PIN = {LED_PIN}\n")
                config_file.write(f"LED_COUNT = {LED_COUNT}\n")
            debug_print("State gespeichert:", controller.state)
    except Exception as e:
        debug_print(f"Fehler beim Speichern des State: {e}")

app = Microdot()
CORS(app, allowed_origins=['*'])
debug_print("Microdot App und CORS initialisiert")

# MQTT Topics
PUBLISH_TOPICS = {
    'on': 'led/on',
    'rgb': 'led/color',
    'status': 'led/status',
}

SUBSCRIBE_TOPICS = {
    'on': 'led/SetOn',
    'rgb': 'led/SetColor',
}

def shutdown(controller):
    save_state()
    M = max(controller.color.r, controller.color.g, controller.color.b)
    temp_color = Color(controller.color.r, controller.color.g, controller.color.b)
    for i in reversed(range(M)):
        controller.update_led([temp_color.r*i//M, temp_color.g*i//M, temp_color.b*i//M])
    sta = WLAN(STA_IF)
    sta.active(False)
    controller.on = False
    controller.update_led()
    controller.timer_active = False
    controller.timer_end = None
    controller.timer_remaining = 0
    controller._trigger_sync_updates()
    time.sleep(1)
    deepsleep()

def mqtt_callback(topic, msg, retained, properties=None):
    """MQTT Callback Handler"""
    topic_str = topic.decode()
    debug_print(f"mqtt_callback: topic={topic_str}, msg={msg}")
    try:
        if topic_str == SUBSCRIBE_TOPICS['on']:
            controller.on = (msg == b"true")
            controller._trigger_sync_updates()
        elif topic_str == SUBSCRIBE_TOPICS['rgb']:
            r, g, b = map(int, msg.decode().split(','))
            controller.color = Color(r, g, b)  # Triggert automatisch Sync
        elif topic_str == SUBSCRIBE_TOPICS['timer']:
            data = json.loads(msg.decode())
            set_timer(data.get('type'), data.get('value'))
            controller._trigger_sync_updates()
        controller.update_led()
    except Exception as e:
        debug_print(f"MQTT Callback Error: {e}")

async def setup_mqtt():
    """MQTT Client setup und Verbindungs-Task"""
    debug_print("setup_mqtt: Starte MQTT Setup")
    while True:
        try:
            if not controller.client or not controller.client.isconnected():
                mqtt_config.update({
                    'ssid': controller.wifi_ssid,
                    'wifi_pw': controller.wifi_password,
                    'server': controller.mqtt_server,
                    'port': controller.mqtt_port,
                    'will': (PUBLISH_TOPICS['status'], 'offline', True, 1),
                })
                mqtt_config['subs_cb'] = mqtt_callback
                mqtt_config['connect_coro'] = conn_han
                controller.client = MQTTClient(mqtt_config)
                debug_print(f"Connecting MQTT to {controller.mqtt_server}:{controller.mqtt_port}")
                await controller.client.connect()
                debug_print("MQTT verbunden und bereit")
                await controller._publish_status()
            
            # Warte auf MQTT Nachrichten
            # await controller.client.wait_msg()
            await asyncio.sleep(5)
        except Exception as e:
            debug_print(f"MQTT Connection Error: {e}")
            controller.client = None
            await asyncio.sleep(5)  # Warte vor erneutem Verbindungsversuch

async def conn_han(client):
    """MQTT Connection Handler für Subscriptions"""
    debug_print("Subscribing to topics")
    for topic in SUBSCRIBE_TOPICS.values():
        debug_print(f"Subscribing to topic: {topic}")
        await controller.client.subscribe(topic, QOS)

def set_timer(timer_type, value):
    """Timer setzen"""
    debug_print(f"set_timer: type={timer_type}, value={value}")
    try:
        if timer_type == 'delay':
            controller.timer_end = time.time() + (value * 60)
            controller.timer_type = 'delay'
            controller.timer_active = True
            debug_print(f"Timer gesetzt: {value} Minuten")
        elif timer_type == 'time':
            hour, minute = map(int, value.split(':'))
            now = time.localtime()
            target = time.mktime((now[0], now[1], now[2], hour, minute, 0, 0, 0))
            if target <= time.time():
                target += 24 * 60 * 60
            controller.timer_end = target
            controller.timer_type = 'time'
            controller.timer_active = True
            debug_print(f"Timer gesetzt für: {value}")
        elif timer_type == 'cancel':
            controller.timer_active = False
            controller.timer_end = None
            controller.timer_remaining = 0
            debug_print("Timer abgebrochen")    
    except Exception as e:
        debug_print(f"Timer Error: {e}")

async def timer_task():
    """Timer Task - läuft kontinuierlich"""
    debug_print("timer_task: gestartet")
    while True:
        try:
            if controller.timer_active and controller.timer_end:
                remaining = controller.timer_end - time.time()
                controller.timer_remaining = max(0, int(remaining))
                debug_print(f"Timer läuft, verbleibend: {controller.timer_remaining}s")
                if remaining <= 0:
                    controller.timer_active = False
                    controller.timer_end = None
                    controller.timer_remaining = 0
                    debug_print("Timer abgelaufen - LED ausgeschaltet")
                    shutdown(controller)
                    if controller.client:
                        await controller._publish_status()
                await controller._broadcast_state()
            else:
                controller.timer_remaining = 0
            await asyncio.sleep(1)
            
        except Exception as e:
            debug_print(f"Timer Task Error: {e}")
            await asyncio.sleep(1)

def wheel_to_rgb(pos):
    """
    Erzeugt eine RGB-Farbe basierend auf einem Farbkreis-Wert (0-255).
    """
    if pos < 85:
        return (pos * 3, 255 - pos * 3, 0)
    elif pos < 170:
        pos -= 85
        return (255 - pos * 3, 0, pos * 3)
    else:
        pos -= 170
        return (0, pos * 3, 255 - pos * 3)

def rgb_to_wheel_pos(r, g, b):
    """
    Konvertiert RGB-Werte zu Wheel-Position (0-255).
    Findet die beste Übereinstimmung durch Vergleich aller Wheel-Positionen.
    """
    best_pos = 0
    min_distance = float('inf')
    
    for pos in range(256):
        wr, wg, wb = wheel_to_rgb(pos)
        distance = abs(r - wr) + abs(g - wg) + abs(b - wb)
        if distance < min_distance:
            min_distance = distance
            best_pos = pos
    
    return best_pos

async def rainbow_task():
    """Rainbow Task - läuft im Hintergrund"""
    debug_print("rainbow_task: gestartet")
    
    # Starte bei der gespeicherten Startposition
    rainbow_pos = controller.rainbow_start_pos
    debug_print(f"Rainbow startet bei Wheel-Pos: {rainbow_pos}")
    
    while True:
        try:
            if controller.rainbow:
                # Verwende wheel-Position direkt für nahtlose Farbverläufe
                # Verwende direkt Color-Setter für automatische Synchronisation
                controller.color = Color(*wheel_to_rgb(rainbow_pos))
                
                # Weiterdrehen basierend auf step
                rainbow_pos = (rainbow_pos + controller.rainbow_step) % 256
                await asyncio.sleep(controller.rainbow_wait_ms / 1000)
            else:
                # Rainbow ist aus - aktualisiere Position basierend auf aktueller Farbe
                # falls sich die Farbe zwischenzeitlich geändert hat
                new_pos = rgb_to_wheel_pos(controller.color.r, controller.color.g, controller.color.b)
                if new_pos != rainbow_pos:
                    rainbow_pos = new_pos
                    controller.rainbow_start_pos = new_pos
                    debug_print(f"Rainbow Position aktualisiert auf: {new_pos}")
                await asyncio.sleep(0.1)  # Kurze Pause wenn Rainbow aus ist
            
        except Exception as e:
            debug_print(f"Rainbow Task Error: {e}")
            await asyncio.sleep(1)

# Web Routes
@app.route('/')
async def index(request):
    """Hauptseite mit iro.js Color Picker"""
    debug_print("Route / aufgerufen")
    with open('index.html', 'r', encoding='utf-8') as html_file:
        html = html_file.read()
    return Response(html, headers={'Content-Type': 'text/html'})

@app.route('/ws')
@with_websocket
async def websocket_handler(request, ws):
    """WebSocket Handler"""
    controller.websocket_clients.add(ws)
    debug_print(f"WebSocket verbunden. Aktive Verbindungen: {len(controller.websocket_clients)}")
    # Sende State inkl. default_timer beim Verbindungsaufbau
    await ws.send(json.dumps(controller.state))
    try:
        while True:
            message = await ws.receive()
            try:
                debug_print(f"WebSocket Nachricht empfangen: {message}")
                data = json.loads(message)
                message_type = data.get('type')
                
                if message_type == 'toggle':
                    controller.on = not controller.on
                    controller.update_led()
                    controller._trigger_sync_updates()
                    
                elif message_type == 'rgb':
                    # Farbe nur über Color-Picker setzen - automatische Synchronisation
                    controller.color = Color(
                        max(0, min(255, data.get("r", controller.color.r))),
                        max(0, min(255, data.get("g", controller.color.g))),
                        max(0, min(255, data.get("b", controller.color.b)))
                    )
                    
                elif message_type == 'timer':
                    set_timer(data.get("timer_type"), data.get("value"))
                    controller._trigger_sync_updates()
                    
                elif message_type == 'rainbow':
                    old_rainbow_state = controller.rainbow
                    controller.rainbow = data.get("on", False)
                    if not controller.rainbow:
                        controller.update_led()  # Zurück zur normalen Farbe
                    controller.rainbow_step = max(1, min(36, data.get("step", 1)))
                    controller.rainbow_wait_ms = max(1, min(500, data.get("wait_ms", 250)))
                    
                    # Rainbow-Task starten/stoppen
                    if controller.rainbow and not old_rainbow_state:
                        # Rainbow wurde aktiviert - starte Task wenn noch nicht läuft
                        if controller.rainbow_task is None or controller.rainbow_task.done():
                            # Speichere aktuelle Farbe als Startposition
                            controller.rainbow_start_pos = rgb_to_wheel_pos(controller.color.r, controller.color.g, controller.color.b)
                            controller.rainbow_task = asyncio.create_task(rainbow_task())
                            debug_print(f"Rainbow Task gestartet bei Farbe RGB({controller.color.r},{controller.color.g},{controller.color.b}) -> Wheel-Pos: {controller.rainbow_start_pos}")
                    elif not controller.rainbow and old_rainbow_state:
                        # Rainbow wurde deaktiviert - Task läuft weiter, prüft aber controller.rainbow
                        debug_print("Rainbow Task wird gestoppt")
                    
                    controller._trigger_sync_updates()
                
                elif message_type == 'set_default_timer':
                    minutes = int(data.get("value", 0))
                    if minutes > 0:
                        global DEFAULT_TIMER
                        DEFAULT_TIMER = minutes * 60
                        debug_print(f"DEFAULT_TIMER gesetzt auf {DEFAULT_TIMER} Sekunden")
                    # Optional: Rückmeldung an Client
                    await ws.send(json.dumps({"status": "ok", "default_timer": DEFAULT_TIMER}))

            except Exception as e:
                debug_print(f"WebSocket Message Error: {e}")
    except Exception as e:
        debug_print(f"WebSocket Handler Error: {e}")
    finally:
        controller.websocket_clients.discard(ws)
        debug_print(f"WebSocket getrennt. Aktive Verbindungen: {len(controller.websocket_clients)}")

@app.route('/api/status')
async def api_status(request):
    """API Endpoint für Status"""
    debug_print("API /api/status aufgerufen")
    return controller.state

@app.route('/api/toggle', methods=['POST'])
async def api_toggle(request):
    """API Endpoint für Toggle"""
    debug_print("API /api/toggle aufgerufen")
    controller.on = not controller.on
    controller.update_led()
    controller._trigger_sync_updates()
    return {"status": "ok", "on": controller.on}

@app.route('/api/webrepl', methods=['GET'])
async def api_webrepl(request):
    try:
        import webrepl
        webrepl.start()
        return {"status": "ok"}
    except Exception:
        return {"status": "error", "message": "WebREPL could not be started"}

@app.route('/api/save_state', methods=['POST'])
async def api_save_state(request):
    """API Endpoint zum Speichern der aktuellen Farbe"""
    try:
        save_state()
        return {"status": "ok"}
    except Exception as e:
        return {"status": "error", "message": str(e)}

async def cleanup():
    """Aufräumarbeiten"""
    debug_print("Cleanup...")
    if controller.client:
        await controller.client.publish(PUBLISH_TOPICS['status'], 'offline', retain=True, qos=QOS)
        await controller.client.disconnect()
    for ws in controller.websocket_clients.copy():
        try:
            await ws.close()
        except Exception:
            pass
    controller.websocket_clients.clear()

async def main():
    """Hauptprogramm"""
    debug_print("=== LED Controller gestartet ===")

    # Haupttasks starten
    tasks = [
        asyncio.create_task(timer_task()),  # Timer Task aktiviert
        asyncio.create_task(app.start_server(host='0.0.0.0', port=80, debug=DEBUG)),
        asyncio.create_task(setup_mqtt()),  # MQTT Setup Task
    ]
    
    # Rainbow Task wird bei Bedarf vom WebSocket Handler gestartet
    debug_print("=== System bereit ===")
    try:
        await asyncio.gather(*tasks)
    except KeyboardInterrupt:
        debug_print("\nBeende Programm...")
        # Stoppe Rainbow Task falls läuft
        if controller.rainbow_task and not controller.rainbow_task.done():
            controller.rainbow_task.cancel()
        await cleanup()

if __name__ == "__main__":
    try:
        if reset_cause() == DEEPSLEEP_RESET:
            debug_print("Weckung aus Deep Sleep")
        local_ip = setup_wifi()
        if not local_ip:
            debug_print("Fehler: Keine WLAN-Verbindung!")
            raise Exception('no wifi')
        asyncio.run(main())
    except KeyboardInterrupt:
        debug_print("Programm beendet")
    except Exception as e:
        print_exception(e)
        debug_print(f"Kritischer Fehler: {e}")
    finally:
        # Aufräumen vor Beendigung
        asyncio.run(cleanup())
        debug_print("Aufräumarbeiten abgeschlossen")


