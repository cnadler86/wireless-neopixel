# MicroPython Optimization Level 1
from micropython import const, opt_level
opt_level(1)

from machine import Pin, freq, deepsleep, reset_cause, DEEPSLEEP_RESET
from micropython import const
from neopixel import NeoPixel
import asyncio
import json
import time
from network import WLAN, STA_IF, hostname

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

# Konstanten mit _ Prefix für RAM-Optimierung
_DEBUG = const(True)
_WIFI_SSID = 'Zopilote'
_WIFI_PASSWORD = '2018@Ihringen'
_MQTT_SERVER = '192.168.178.88'
_MQTT_PORT = const(1883)
_HOSTNAME = "Nachtlicht"
_QOS = const(0)
_FREQUENCY = const(80000000)
_DEFAULT_TIMER = const(60*15)
_LED_PIN = const(config.LED_PIN)
_LED_COUNT = const(config.LED_COUNT)

freq(_FREQUENCY)

def debug_print(*args):
    if _DEBUG:
        print("[DEBUG]", *args)

# MQTT Topics
_PUBLISH_TOPICS = {
    'on': 'led/on',
    'rgb': 'led/color', 
    'status': 'led/status',
}

_SUBSCRIBE_TOPICS = {
    'on': 'led/SetOn',
    'rgb': 'led/SetColor',
}

class Color:
    """RAM-optimierte Dataclass für RGB-Farben"""
    __slots__ = ('r', 'g', 'b')
    
    def __init__(self, r=255, g=255, b=255):
        self.r = max(0, min(255, r))
        self.g = max(0, min(255, g))
        self.b = max(0, min(255, b))
    
    def to_tuple(self):
        return (self.r, self.g, self.b)

class LedController:
    """Low-Level LED Controller - nur LED Funktionen"""
    __slots__ = ('np', '_color', 'on', 'rainbow', 'rainbow_step', 'rainbow_wait_ms', 'rainbow_start_pos')
    
    def __init__(self, pin, count, initial_color):
        self.np = NeoPixel(Pin(pin), count)
        self._color = initial_color
        self.on = False
        self.rainbow = False
        self.rainbow_step = 1
        self.rainbow_wait_ms = 250
        self.rainbow_start_pos = 0
    
    @property
    def color(self):
        return self._color
    
    @color.setter
    def color(self, new_color):
        if isinstance(new_color, Color):
            self._color = new_color
        elif isinstance(new_color, (tuple, list)) and len(new_color) == 3:
            self._color = Color(*new_color)
        else:
            raise ValueError("Color muss vom Typ Color oder (r,g,b) tuple/list sein")
        
        if not self.rainbow:
            self.rainbow_start_pos = self._rgb_to_wheel_pos(self._color.r, self._color.g, self._color.b)
        self.update_led()
    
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
    
    def _wheel_to_rgb(self, pos):
        """Erzeugt RGB-Farbe basierend auf Farbkreis-Wert (0-255)"""
        if pos < 85:
            return (pos * 3, 255 - pos * 3, 0)
        elif pos < 170:
            pos -= 85
            return (255 - pos * 3, 0, pos * 3)
        else:
            pos -= 170
            return (0, pos * 3, 255 - pos * 3)
    
    def _rgb_to_wheel_pos(self, r, g, b):
        """Konvertiert RGB-Werte zu Wheel-Position (0-255)"""
        best_pos = 0
        min_distance = float('inf')
        
        for pos in range(256):
            wr, wg, wb = self._wheel_to_rgb(pos)
            distance = abs(r - wr) + abs(g - wg) + abs(b - wb)
            if distance < min_distance:
                min_distance = distance
                best_pos = pos
        
        return best_pos
    
    async def rainbow_task(self):
        """Rainbow Task - läuft im Hintergrund"""
        debug_print("Rainbow Task gestartet")
        rainbow_pos = self.rainbow_start_pos
        
        while True:
            try:
                if self.rainbow:
                    self.color = Color(*self._wheel_to_rgb(rainbow_pos))
                    rainbow_pos = (rainbow_pos + self.rainbow_step) % 256
                    await asyncio.sleep(self.rainbow_wait_ms / 1000)
                else:
                    new_pos = self._rgb_to_wheel_pos(self.color.r, self.color.g, self.color.b)
                    if new_pos != rainbow_pos:
                        rainbow_pos = new_pos
                        self.rainbow_start_pos = new_pos
                    await asyncio.sleep(0.1)
            except Exception as e:
                debug_print(f"Rainbow Task Error: {e}")
                await asyncio.sleep(1)

class TimerManager:
    """Timer Management"""
    __slots__ = ('active', 'end_time', 'timer_type', 'remaining', 'default_timer')
    
    def __init__(self, default_timer=_DEFAULT_TIMER):
        self.active = False
        self.end_time = None
        self.timer_type = None
        self.remaining = 0
        self.default_timer = default_timer
    
    def set_timer(self, timer_type, value):
        """Timer setzen"""
        debug_print(f"Timer setzen: type={timer_type}, value={value}")
        try:
            if timer_type == 'delay':
                self.end_time = time.time() + (value * 60)
                self.timer_type = 'delay'
                self.active = True
                debug_print(f"Timer gesetzt: {value} Minuten")
            elif timer_type == 'time':
                hour, minute = map(int, value.split(':'))
                now = time.localtime()
                target = time.mktime((now[0], now[1], now[2], hour, minute, 0, 0, 0))
                if target <= time.time():
                    target += 24 * 60 * 60
                self.end_time = target
                self.timer_type = 'time'
                self.active = True
                debug_print(f"Timer gesetzt für: {value}")
            elif timer_type == 'cancel':
                self.active = False
                self.end_time = None
                self.remaining = 0
                debug_print("Timer abgebrochen")
        except Exception as e:
            debug_print(f"Timer Error: {e}")
    
    def update(self):
        """Timer Update - gibt True zurück wenn Timer abgelaufen"""
        if self.active and self.end_time:
            remaining = self.end_time - time.time()
            self.remaining = max(0, int(remaining))
            if remaining <= 0:
                self.active = False
                self.end_time = None
                self.remaining = 0
                return True
        else:
            self.remaining = 0
        return False

class WiFiManager:
    """WiFi Management"""
    @staticmethod
    def setup_wifi(ssid, password, hostname_str):
        """WLAN-Verbindung herstellen"""
        debug_print("setup_wifi: Starte WLAN-Verbindung")
        hostname(hostname_str)
        sta = WLAN(STA_IF)
        sta.active(False)
        time.sleep(1)
        sta.active(True)
        if not sta.isconnected():
            debug_print(f"Verbinde mit {ssid} ...")
            sta.connect(ssid, password)
            timeout = 0
            while not sta.isconnected() and timeout < 10:
                time.sleep(0.5)
                timeout += 1
            if not sta.isconnected():
                debug_print("WLAN Verbindung fehlgeschlagen!")
                return None
        local_ip = sta.ifconfig()[0]
        sta.config(pm=sta.PM_POWERSAVE)
        debug_print(f"WLAN verbunden: http://{local_ip}")
        return local_ip

class MQTTManager:
    """MQTT Management als AsyncIO Task"""
    def __init__(self, server, port, led_controller, timer_manager):
        self.server = server
        self.port = port
        self.led_controller = led_controller
        self.timer_manager = timer_manager
        self.client = None
    
    async def setup_mqtt(self):
        """MQTT Client setup und Verbindungs-Task"""
        debug_print("MQTT Setup gestartet")
        while True:
            try:
                if not self.client or not self.client.isconnected():
                    from umqtt import MQTTClient
                    from umqtt import config as mqtt_config
                    
                    mqtt_config.update({
                        'ssid': _WIFI_SSID,
                        'wifi_pw': _WIFI_PASSWORD,
                        'server': self.server,
                        'port': self.port,
                        'will': (_PUBLISH_TOPICS['status'], 'offline', True, 1),
                    })
                    mqtt_config['subs_cb'] = self._mqtt_callback
                    mqtt_config['connect_coro'] = self._conn_handler
                    self.client = MQTTClient(mqtt_config)
                    debug_print(f"Connecting MQTT to {self.server}:{self.port}")
                    await self.client.connect()
                    debug_print("MQTT verbunden")
                    await self._publish_status()
                
                await asyncio.sleep(5)
            except Exception as e:
                debug_print(f"MQTT Connection Error: {e}")
                self.client = None
                await asyncio.sleep(5)
    
    async def _conn_handler(self, client):
        """MQTT Connection Handler für Subscriptions"""
        debug_print("Subscribing to topics")
        for topic in _SUBSCRIBE_TOPICS.values():
            debug_print(f"Subscribing to topic: {topic}")
            await self.client.subscribe(topic, _QOS)
    
    def _mqtt_callback(self, topic, msg, retained, properties=None):
        """MQTT Callback Handler"""
        topic_str = topic.decode()
        debug_print(f"MQTT: topic={topic_str}, msg={msg}")
        try:
            if topic_str == _SUBSCRIBE_TOPICS['on']:
                self.led_controller.on = (msg == b"true")
            elif topic_str == _SUBSCRIBE_TOPICS['rgb']:
                r, g, b = map(int, msg.decode().split(','))
                self.led_controller.color = Color(r, g, b)
            self.led_controller.update_led()
        except Exception as e:
            debug_print(f"MQTT Callback Error: {e}")
    
    async def _publish_status(self):
        """Status über MQTT publishen"""
        if self.client:
            try:
                await self.client.publish(_PUBLISH_TOPICS['status'], 'online', retain=False, qos=_QOS)
                await self.client.publish(_PUBLISH_TOPICS['rgb'], 
                    f'{self.led_controller.color.r},{self.led_controller.color.g},{self.led_controller.color.b}', 
                    retain=False, qos=_QOS)
                await self.client.publish(_PUBLISH_TOPICS['on'], 
                    'true' if self.led_controller.on else 'false', retain=False, qos=_QOS)
                debug_print("MQTT Status published")
            except Exception as e:
                debug_print(f"MQTT Publish Error: {e}")

class FrontendManager:
    """Frontend Management als AsyncIO Task"""
    def __init__(self, led_controller, timer_manager):
        self.led_controller = led_controller
        self.timer_manager = timer_manager
        self.websocket_clients = set()
        self.app = None
        self._setup_routes()
    
    def _setup_routes(self):
        """Setup Web Routes"""
        try:
            from microdot import Microdot, Response
            from microdot.websocket import with_websocket
            from microdot.cors import CORS
            
            self.app = Microdot()
            CORS(self.app, allowed_origins=['*'])
            
            @self.app.route('/')
            async def index(request):
                debug_print("Route / aufgerufen")
                with open('index.html', 'r', encoding='utf-8') as html_file:
                    html = html_file.read()
                return Response(html, headers={'Content-Type': 'text/html'})
            
            @self.app.route('/ws')
            @with_websocket
            async def websocket_handler(request, ws):
                return await self._websocket_handler(ws)
            
            @self.app.route('/api/status')
            async def api_status(request):
                return self._get_state()
            
            @self.app.route('/api/toggle', methods=['POST'])
            async def api_toggle(request):
                self.led_controller.on = not self.led_controller.on
                self.led_controller.update_led()
                return {"status": "ok", "on": self.led_controller.on}
            
            @self.app.route('/api/save_state', methods=['POST'])
            async def api_save_state(request):
                try:
                    self._save_state()
                    return {"status": "ok"}
                except Exception as e:
                    return {"status": "error", "message": str(e)}
            
        except ImportError:
            debug_print("Microdot nicht verfügbar")
    
    async def _websocket_handler(self, ws):
        """WebSocket Handler"""
        self.websocket_clients.add(ws)
        debug_print(f"WebSocket verbunden. Aktive: {len(self.websocket_clients)}")
        await ws.send(json.dumps(self._get_state()))
        
        try:
            while True:
                message = await ws.receive()
                try:
                    data = json.loads(message)
                    message_type = data.get('type')
                    
                    if message_type == 'toggle':
                        self.led_controller.on = not self.led_controller.on
                        self.led_controller.update_led()
                    elif message_type == 'rgb':
                        self.led_controller.color = Color(
                            max(0, min(255, data.get("r", self.led_controller.color.r))),
                            max(0, min(255, data.get("g", self.led_controller.color.g))),
                            max(0, min(255, data.get("b", self.led_controller.color.b)))
                        )
                    elif message_type == 'timer':
                        self.timer_manager.set_timer(data.get("timer_type"), data.get("value"))
                    elif message_type == 'rainbow':
                        self.led_controller.rainbow = data.get("on", False)
                        if not self.led_controller.rainbow:
                            self.led_controller.update_led()
                        self.led_controller.rainbow_step = max(1, min(36, data.get("step", 1)))
                        self.led_controller.rainbow_wait_ms = max(1, min(500, data.get("wait_ms", 250)))
                    elif message_type == 'set_default_timer':
                        minutes = int(data.get("value", 0))
                        if minutes > 0:
                            self.timer_manager.default_timer = minutes * 60
                    
                    await self._broadcast_state()
                except Exception as e:
                    debug_print(f"WebSocket Message Error: {e}")
        except Exception as e:
            debug_print(f"WebSocket Handler Error: {e}")
        finally:
            self.websocket_clients.discard(ws)
    
    async def _broadcast_state(self):
        """State an alle WebSocket Clients broadcasten"""
        if self.websocket_clients:
            message = json.dumps(self._get_state())
            disconnected = set()
            for ws in self.websocket_clients:
                try:
                    await ws.send(message)
                except Exception:
                    disconnected.add(ws)
            self.websocket_clients.difference_update(disconnected)
    
    def _get_state(self):
        """Aktueller State als Dict"""
        return {
            "on": self.led_controller.on,
            "r": self.led_controller.color.r,
            "g": self.led_controller.color.g,
            "b": self.led_controller.color.b,
            "timer_active": self.timer_manager.active,
            "timer_end": self.timer_manager.end_time,
            "timer_type": self.timer_manager.timer_type,
            "timer_remaining": self.timer_manager.remaining,
            "rainbow": self.led_controller.rainbow,
            "rainbow_step": self.led_controller.rainbow_step,
            "rainbow_wait_ms": self.led_controller.rainbow_wait_ms,
            "default_timer": self.timer_manager.default_timer // 60
        }
    
    def _save_state(self):
        """State in config.py speichern - nur Farbwerte überschreiben"""
        try:
            # Config-Datei lesen
            config_lines = []
            try:
                with open('config.py', 'r') as f:
                    config_lines = f.readlines()
            except Exception:
                pass
            
            # Farbwerte aktualisieren oder hinzufügen
            color_values = {
                'red': self.led_controller.color.r,
                'green': self.led_controller.color.g,
                'blue': self.led_controller.color.b,
                'LED_PIN': _LED_PIN,
                'LED_COUNT': _LED_COUNT
            }
            
            updated_lines = []
            used_keys = set()
            
            for line in config_lines:
                line_stripped = line.strip()
                updated = False
                for key, value in color_values.items():
                    if line_stripped.startswith(f"{key} ="):
                        updated_lines.append(f"{key} = {value}\n")
                        used_keys.add(key)
                        updated = True
                        break
                if not updated:
                    updated_lines.append(line)
            
            # Fehlende Werte hinzufügen
            for key, value in color_values.items():
                if key not in used_keys:
                    updated_lines.append(f"{key} = {value}\n")
            
            # Datei schreiben
            with open('config.py', 'w') as f:
                f.writelines(updated_lines)
            
            debug_print("Config gespeichert")
        except Exception as e:
            debug_print(f"Fehler beim Speichern: {e}")
    
    async def start_server(self):
        """Web Server starten"""
        if self.app:
            await self.app.start_server(host='0.0.0.0', port=80, debug=bool(_DEBUG))

def shutdown(led_controller):
    """Shutdown Funktion"""
    # Farbe in config speichern
    frontend = FrontendManager(led_controller, None)
    frontend._save_state()
    
    # LED sanft ausblenden
    M = max(led_controller.color.r, led_controller.color.g, led_controller.color.b)
    temp_color = Color(led_controller.color.r, led_controller.color.g, led_controller.color.b)
    for i in reversed(range(M)):
        led_controller.update_led([temp_color.r*i//M, temp_color.g*i//M, temp_color.b*i//M])
    
    # WLAN deaktivieren
    sta = WLAN(STA_IF)
    sta.active(False)
    led_controller.on = False
    led_controller.update_led()
    time.sleep(1)
    deepsleep()

async def timer_task(timer_manager, led_controller, frontend_manager):
    """Timer Task"""
    debug_print("Timer Task gestartet")
    while True:
        try:
            if timer_manager.update():  # Timer abgelaufen
                debug_print("Timer abgelaufen - Shutdown")
                shutdown(led_controller)
            await frontend_manager._broadcast_state()
            await asyncio.sleep(1)
        except Exception as e:
            debug_print(f"Timer Task Error: {e}")
            await asyncio.sleep(1)

async def main():
    """Hauptprogramm"""
    debug_print("=== LED Controller gestartet ===")
    
    # Manager initialisieren
    led_controller = LedController(_LED_PIN, _LED_COUNT, Color(config.red, config.green, config.blue))
    led_controller.on = True
    led_controller.update_led()
    
    timer_manager = TimerManager(_DEFAULT_TIMER)
    frontend_manager = FrontendManager(led_controller, timer_manager)
    mqtt_manager = MQTTManager(_MQTT_SERVER, _MQTT_PORT, led_controller, timer_manager)
    
    # Tasks starten
    tasks = [
        asyncio.create_task(timer_task(timer_manager, led_controller, frontend_manager)),
        asyncio.create_task(frontend_manager.start_server()),
        asyncio.create_task(mqtt_manager.setup_mqtt()),
        asyncio.create_task(led_controller.rainbow_task()),
    ]
    
    debug_print("=== System bereit ===")
    try:
        await asyncio.gather(*tasks)
    except KeyboardInterrupt:
        debug_print("\nBeende Programm...")

if __name__ == "__main__":
    try:
        if reset_cause() == DEEPSLEEP_RESET:
            debug_print("Weckung aus Deep Sleep")
        local_ip = WiFiManager.setup_wifi(_WIFI_SSID, _WIFI_PASSWORD, _HOSTNAME)
        if not local_ip:
            debug_print("Fehler: Keine WLAN-Verbindung!")
            raise Exception('no wifi')
        asyncio.run(main())
    except KeyboardInterrupt:
        debug_print("Programm beendet")
    except Exception as e:
        debug_print(f"Kritischer Fehler: {e}")
