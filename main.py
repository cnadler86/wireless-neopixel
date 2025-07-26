# MicroPython Optimization Level 1
from micropython import const, opt_level
opt_level(1)
from machine import Pin, freq
freq(80000000)  # Set CPU frequency to 80MHz

from neopixel import NeoPixel
import config

NP = NeoPixel(Pin(config.np_pin), config.np_count)
NP.fill((config.red, config.green, config.blue))
NP.write()

import asyncio
import time
from gc import collect
from json import dumps, loads
from machine import DEEPSLEEP_RESET, deepsleep, reset_cause
from network import STA_IF, WLAN, hostname

_DEBUG = const(True)
_MQTT_SERVER = config.mqtt_server if hasattr(config, 'mqtt_server') else ''
_MQTT_PORT = const(1883)
_WIFI_TIMEOUT = const(20)  # Timeout für WLAN-Verbindung in Sekunden
_HOSTNAME = getattr(config, 'hostname', "wireless-neopixel")
_QOS = const(0)

_DEFAULT_TIMER = getattr(config, 'default_timer', const(60*15))

_MQTT_RETRY_DELAY = const(5)
_WEBSOCKET_BROADCAST_INTERVAL = const(1)
_RAINBOW_UPDATE_INTERVAL = const(100)  # ms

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

def setup_wifi(ssid, password, hostname_str):
    """WLAN-Verbindung herstellen"""
    if not ssid or not password:
        debug_print("setup_wifi: Keine WLAN-Credentials gesetzt!")
        return None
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
        while not sta.isconnected() and timeout < _WIFI_TIMEOUT:
            time.sleep(0.5)
            timeout += 1
        if not sta.isconnected():
            debug_print("WLAN Verbindung fehlgeschlagen!")
            return None
    local_ip = sta.ifconfig()[0]
    sta.config(pm=sta.PM_POWERSAVE)
    debug_print(f"WLAN verbunden: http://{local_ip}")
    return local_ip

class LedController:
    """Low-Level LED Controller - nur LED Funktionen"""
    
    def __init__(self, np, initial_color):
        self.np = np
        self.r, self.g, self.b = initial_color
        self._on = False
        self.rainbow = False
        self.rainbow_step = 1
        self.rainbow_wait_ms = 250
        self.rainbow_start_pos = 0
    
    def __del__(self):
        """Cleanup beim Zerstören des Objekts"""
        if hasattr(self, 'np'):
            self.np.fill((0, 0, 0))
            self.np.write()
    
    @property
    def on(self):
        """LED Ein/Aus Status"""
        return self._on
    
    @on.setter
    def on(self, value):
        """LED Ein/Aus setzen und automatisch aktualisieren"""
        self._on = bool(value)
        self._update_led()
    
    def set_color(self, r, g, b):
        """Farbe setzen - validiert Bereich, speichert und aktualisiert NeoPixel"""
        self.r = max(0, min(255, r))
        self.g = max(0, min(255, g))
        self.b = max(0, min(255, b))
        
        if not self.rainbow:
            self.rainbow_start_pos = self._rgb_to_wheel_pos(self.r, self.g, self.b)
        self._update_led()
    
    def _update_led(self, color=None):
        """LED-Strip aktualisieren (interne Funktion)"""
        if self.on:
            if color is None:
                color = (self.r, self.g, self.b)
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
                    rainbow_rgb = self._wheel_to_rgb(rainbow_pos)
                    self.r, self.g, self.b = rainbow_rgb  # Direkt setzen
                    self._update_led()
                    rainbow_pos = (rainbow_pos + self.rainbow_step) % 256
                    await asyncio.sleep(self.rainbow_wait_ms / 1000)
                else:
                    new_pos = self._rgb_to_wheel_pos(self.r, self.g, self.b)
                    if new_pos != rainbow_pos:
                        rainbow_pos = new_pos
                        self.rainbow_start_pos = new_pos
                    await asyncio.sleep(0.1)
            except Exception as e:
                debug_print(f"Rainbow Task Error: {e}")
                await asyncio.sleep(1)

class TimerManager:
    """Timer Management"""
    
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



class MQTTManager:
    """MQTT Management als AsyncIO Task"""
    def __init__(self, server, port, led_controller, timer_manager, wifi_ssid=None, wifi_password=None):
        self.server = server
        self.port = port
        self.wifi_ssid = wifi_ssid
        self.wifi_password = wifi_password
        self.led_controller = led_controller
        self.timer_manager = timer_manager
        self.client = None
    
    async def setup_mqtt(self):
        """MQTT Client setup und Verbindungs-Task"""
        debug_print("MQTT Setup gestartet")
        from mqtt_as import MQTTClient
        from mqtt_as import config as mqtt_config
        mqtt_config.update({
            'ssid': self.wifi_ssid if self.wifi_ssid else mqtt_config['ssid'],
            'wifi_pw': self.wifi_password if self.wifi_password else mqtt_config['wifi_pw'],
            'server': self.server if self.server else mqtt_config['server'],
            'port': self.port if self.port else mqtt_config['port'],
            'will': (_PUBLISH_TOPICS['status'], 'offline', True, 1),
        })
        mqtt_config['subs_cb'] = self._mqtt_callback
        mqtt_config['connect_coro'] = self._conn_handler
        while self.server:
            try:
                if not self.client or not self.client.isconnected():
                    self.client = MQTTClient(mqtt_config)
                    debug_print(f"Connecting MQTT to {self.server}:{self.port}")
                    await self.client.connect()
                    debug_print("MQTT verbunden")
                    await self._publish_status()
                await asyncio.sleep(5)
            except Exception as e:
                debug_print(f"MQTT Connection Error: {e}")
                self.client = None
                await asyncio.sleep(_MQTT_RETRY_DELAY)
    
    async def _conn_handler(self, client):
        """MQTT Connection Handler für Subscriptions"""
        debug_print("Subscribing to topics")
        if self.client:
            for topic in _SUBSCRIBE_TOPICS.values():
                debug_print(f"Subscribing to topic: {topic}")
                await self.client.subscribe(topic, _QOS)
    
    def _mqtt_callback(self, topic, msg, retained, properties=None):
        """MQTT Callback Handler"""
        topic_str = topic.decode()
        debug_print(f"MQTT: topic={topic_str}, msg={msg}")
        try:
            if topic_str == _SUBSCRIBE_TOPICS['on']:
                # Validierung hinzufügen
                if msg in (b"true", b"false"):
                    self.led_controller.on = (msg == b"true")
                else:
                    debug_print(f"Invalid on value: {msg}")
                    return
            elif topic_str == _SUBSCRIBE_TOPICS['rgb']:
                # Bessere RGB Validierung
                try:
                    values = msg.decode().split(',')
                    if len(values) == 3:
                        r, g, b = map(int, values)
                        if all(0 <= val <= 255 for val in (r, g, b)):
                            self.led_controller.set_color(r, g, b)
                        else:
                            debug_print(f"RGB values out of range: {r},{g},{b}")
                    else:
                        debug_print(f"Invalid RGB format: {msg}")
                except ValueError as e:
                    debug_print(f"RGB parsing error: {e}")
        except Exception as e:
            debug_print(f"MQTT Callback Error: {e}")
    
    async def _publish_status(self):
        """Status über MQTT publishen"""
        if self.client:
            try:
                await self.client.publish(_PUBLISH_TOPICS['status'], 'online', retain=False, qos=_QOS)
                await self.client.publish(_PUBLISH_TOPICS['rgb'], 
                    f'{self.led_controller.r},{self.led_controller.g},{self.led_controller.b}', 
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
            from microdot.cors import CORS
            from microdot.websocket import with_websocket
            
            self.app = Microdot()
            CORS(self.app, allowed_origins=['*'])
            
            @self.app.route('/')
            async def index(request):
                debug_print("Route / aufgerufen")
                collect()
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
        await ws.send(dumps(self._get_state()))
        
        try:
            while True:
                message = await ws.receive()
                try:
                    data = loads(message)
                    message_type = data.get('type')
                    
                    if message_type == 'toggle':
                        self.led_controller.on = not self.led_controller.on
                    elif message_type == 'rgb':
                        self.led_controller.set_color(
                            data.get("r", self.led_controller.r),
                            data.get("g", self.led_controller.g),
                            data.get("b", self.led_controller.b)
                        )
                    elif message_type == 'timer':
                        self.timer_manager.set_timer(data.get("timer_type"), data.get("value"))
                    elif message_type == 'rainbow':
                        self.led_controller.rainbow = data.get("on", False)
                        if not self.led_controller.rainbow:
                            self.led_controller._update_led()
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
            message = dumps(self._get_state())
            disconnected = set()
            for ws in list(self.websocket_clients):  # Copy erstellen
                try:
                    await ws.send(message)
                except Exception as e:
                    debug_print(f"WebSocket send failed: {e}")
                    disconnected.add(ws)
            self.websocket_clients.difference_update(disconnected)
            if disconnected:
                debug_print(f"Removed {len(disconnected)} disconnected clients")
    
    def _get_state(self):
        """Aktueller State als Dict"""
        return {
            "on": self.led_controller.on,
            "r": self.led_controller.r,
            "g": self.led_controller.g,
            "b": self.led_controller.b,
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
            # Config-Datei lesen und Farbwerte ersetzen
            with open('config.py', 'r') as f:
                lines = f.readlines()

            # Farbwerte ersetzen
            for i, line in enumerate(lines):
                if line.startswith('red'):
                    lines[i] = f'red = {self.led_controller.r}\n'
                elif line.startswith('green'):
                    lines[i] = f'green = {self.led_controller.g}\n'
                elif line.startswith('blue'):
                    lines[i] = f'blue = {self.led_controller.b}\n'

            with open('config.py', 'w') as f:
                for line in lines:
                    f.write(line)

            debug_print(f"Farbwerte gespeichert: R={self.led_controller.r}, G={self.led_controller.g}, B={self.led_controller.b}")
        except Exception as e:
            debug_print("Fehler beim Speichern: {}".format(e))
    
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
    M = max(led_controller.r, led_controller.g, led_controller.b)
    for i in reversed(range(M)):
        led_controller._update_led((led_controller.r*i//M, led_controller.g*i//M, led_controller.b*i//M))
    
    # WLAN deaktivieren
    sta = WLAN(STA_IF)
    sta.active(False)
    led_controller.on = False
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
    led_controller = LedController(NP, (config.red, config.green, config.blue))
    led_controller.on = True
    
    timer_manager = TimerManager(_DEFAULT_TIMER)
    frontend_manager = FrontendManager(led_controller, timer_manager)
    mqtt_manager = MQTTManager(_MQTT_SERVER, _MQTT_PORT, led_controller, timer_manager) if _MQTT_SERVER else None
    
    # Tasks starten
    tasks = [
        asyncio.create_task(timer_task(timer_manager, led_controller, frontend_manager)),
        asyncio.create_task(frontend_manager.start_server()),
        asyncio.create_task(led_controller.rainbow_task()),
    ]

    if mqtt_manager:
        tasks.append(asyncio.create_task(mqtt_manager.setup_mqtt()))
    
    debug_print("=== System bereit ===")
    try:
        await asyncio.gather(*tasks)
    except KeyboardInterrupt:
        debug_print("\nBeende Programm...")

if __name__ == "__main__":
    try:
        if reset_cause() == DEEPSLEEP_RESET:
            debug_print("Weckung aus Deep Sleep")
        local_ip = setup_wifi(config.wifi_ssid, config.wifi_password, _HOSTNAME)
        if not local_ip:
            debug_print("Fehler: Keine WLAN-Verbindung!")
            raise Exception('no wifi')
        asyncio.run(main())
    except KeyboardInterrupt:
        debug_print("Programm beendet")
    except Exception as e:
        debug_print(f"Kritischer Fehler: {e}")
    finally:
        collect()  # Speicherbereinigung
