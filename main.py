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
    def __init__(self, np, initial_color):
        self.np = np
        self.r, self.g, self.b = initial_color
        self._on = False
        self.rainbow = None
        self.rainbow_step = 1
        self.rainbow_wait_ms = 250
    
    def __del__(self):
        self.np.fill((0, 0, 0))
        self.np.write()
    
    @property
    def on(self):
        return self._on
    
    @on.setter
    def on(self, value):
        self._on = bool(value)
        self._update_led()
    
    def set_color(self, r, g, b):
        if self.rainbow:
            self.stop_rainbow()
        self._set_color(r, g, b)
        for cb in self._callback:
            try:
                cb(self.r, self.g, self.b)
            except Exception as e:
                debug_print(f"Callback Error: {e}")
    
    def _set_color(self, r, g, b):
        self.r = max(0, min(255, r))
        self.g = max(0, min(255, g))
        self.b = max(0, min(255, b))
        self._update_led()

    def start_rainbow(self, step=1, wait_ms=250):
        """Startet den Regenbogen-Effekt"""
        self.rainbow_step = max(1, min(36, step))
        self.rainbow_wait_ms = max(50, min(1000, wait_ms))
        self.rainbow_start_pos = self._rgb_to_wheel_pos(self.r, self.g, self.b)
        self.rainbow = asyncio.create_task(self._rainbow_task())
        debug_print(f"Regenbogen gestartet: Step={self.rainbow_step}, Wait={self.rainbow_wait_ms}ms")

    def stop_rainbow(self):
        """Stoppt den Regenbogen-Effekt"""
        if self.rainbow:
            self.rainbow.cancel()
            self.rainbow = None

    def shutdown(self):
        M = min(max(self.r, self.g, self.b),1)
        for i in reversed(range(M)):
            self._update_led((self.r*i//M, self.g*i//M, self.b*i//M))
        self.on = False

    def save(self, path='config.py'):
        try:
            with open(path, 'r') as f:
                lines = f.readlines()

            for i, line in enumerate(lines):
                if line.startswith('red'):
                    lines[i] = f'red = {self.r}\n'
                elif line.startswith('green'):
                    lines[i] = f'green = {self.g}\n'
                elif line.startswith('blue'):
                    lines[i] = f'blue = {self.b}\n'

            with open(path, 'w') as f:
                for line in lines:
                    f.write(line)

            debug_print(f"Farbwerte gespeichert: R={self.r}, G={self.g}, B={self.b}")
        except Exception as e:
            debug_print("Fehler beim Speichern: {}".format(e))

    def _update_led(self, color=None):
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
        if pos < 85:
            return (pos * 3, 255 - pos * 3, 0)
        elif pos < 170:
            pos -= 85
            return (255 - pos * 3, 0, pos * 3)
        else:
            pos -= 170
            return (0, pos * 3, 255 - pos * 3)
    
    def _rgb_to_wheel_pos(self, r, g, b):
        best_pos = 0
        min_distance = float('inf')
        
        for pos in range(256):
            wr, wg, wb = self._wheel_to_rgb(pos)
            distance = abs(r - wr) + abs(g - wg) + abs(b - wb)
            if distance < min_distance:
                min_distance = distance
                best_pos = pos
        
        return best_pos
    
    async def _rainbow_task(self):
        """Rainbow Task - läuft im Hintergrund"""
        debug_print("Rainbow Task gestartet")
        try:
            rainbow_pos = self._rgb_to_wheel_pos(self.r, self.g, self.b)
            while self.rainbow:
                self._set_color(*self._wheel_to_rgb(rainbow_pos))
                rainbow_pos = (rainbow_pos + self.rainbow_step) % 256
                await asyncio.sleep(self.rainbow_wait_ms / 1000)
        finally:
            self.rainbow = None
            debug_print("Rainbow Task beendet")

class TimerManager:
    def __init__(self, callback=None, tick_callback=None):
        self.callback = callback  # Wird aufgerufen wenn Timer abläuft
        self.tick_callback = tick_callback  # Wird bei jedem Tick aufgerufen
        self.active = False
        self.timer_type = None
        self._remaining_time = 0
        self.default_timer = _DEFAULT_TIMER
        self._task = None
    
    @property
    def remaining_time(self):
        return self._remaining_time
    
    def start(self, timer_type, value):
        debug_print(f"Timer starten: type={timer_type}, value={value}")
        try:
            if timer_type == 'delay':
                self._remaining_time = value * 60  # Minuten in Sekunden
                self.timer_type = 'delay'
                self.active = True
                debug_print(f"Timer gestartet: {value} Minuten")
            elif timer_type == 'time':
                hour, minute = map(int, value.split(':'))
                now = time.localtime()
                target = time.mktime((now[0], now[1], now[2], hour, minute, 0, 0, 0))
                current_time = time.time()
                if target <= current_time:
                    target += 24 * 60 * 60  # Nächster Tag
                self._remaining_time = int(target - current_time)
                self.timer_type = 'time'
                self.active = True
                debug_print(f"Timer gestartet für: {value}")
        except Exception as e:
            debug_print(f"Timer Start Error: {e}")
    
    def stop(self):
        self.active = False
        self._remaining_time = 0
        debug_print("Timer gestoppt")
    
    def tick(self):
        """Timer um 1 Sekunde verringern - wird von timer_task aufgerufen"""
        if self.active and self._remaining_time > 0:
            self._remaining_time -= 1
            if self._remaining_time <= 0:
                self.active = False
                self._remaining_time = 0
                debug_print("Timer abgelaufen - Callback wird aufgerufen")
                if self.callback:
                    self.callback()
                return True
        return False
    
    async def start_task(self):
        if self._task is None:
            self._task = asyncio.create_task(self._timer_task())
            debug_print("Timer Task gestartet")
    
    async def _timer_task(self):
        debug_print("Timer Task läuft")
        while True:
            try:
                self.tick()
                if self.tick_callback:
                    await self.tick_callback()
                await asyncio.sleep(1)
            except Exception as e:
                debug_print(f"Timer Task Error: {e}")
                await asyncio.sleep(1)


class MQTTManager:
    """MQTT Management als AsyncIO Task"""
    def __init__(self, led_controller, server=None, port=1883, ):
        from mqtt_as import MQTTClient
        from mqtt_as import config as mqtt_config

        self.led_controller = led_controller
        self.config = mqtt_config
        self.client = None
        if server:
            self.config.update({
                'server': server,
                'port': port,
                'will': (_PUBLISH_TOPICS['status'], 'offline', True, 1),
            })
            self.config['subs_cb'] = self._mqtt_callback
            self.config['connect_coro'] = self._conn_handler
            self.client = MQTTClient(self.config)
    
    async def mqtt_task(self):
        """MQTT Client setup und Verbindungs-Task"""
        debug_print("MQTT Setup gestartet")

        while self.client:
            try:
                if not self.client.isconnected():
                    debug_print(f"Connecting MQTT to {self.config['server']}:{self.config['port']}")
                    if await self.client.connect():
                        debug_print("MQTT verbunden")
                        await self._publish_status()
                    else:
                        debug_print("MQTT Verbindung fehlgeschlagen, versuche erneut...")
                        await asyncio.sleep(_MQTT_RETRY_DELAY)
                else:
                    await asyncio.sleep(60)
            except Exception as e:
                debug_print(f"MQTT Error: {e}")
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
    def __init__(self, led_controller:LedController, shutdown_callback):
        self.led_controller = led_controller
        self.timer_manager = TimerManager(
            callback=shutdown_callback,
            tick_callback=self.broadcast_state
        )
        self.websocket_clients = set()
        self.app = None
        self._setup_routes()
    
    def _setup_routes(self):
        try:
            from microdot import Microdot, Response
            from microdot.cors import CORS
            from microdot.websocket import with_websocket
            
            self.app = Microdot()
            CORS(self.app, allowed_origins=['*'])
            
            @self.app.route('/')
            async def index(request):
                debug_print("Route / aufgerufen")
                try:
                    collect()
                    with open('index.html', 'r', encoding='utf-8') as html_file:
                        html = html_file.read()
                    response = Response(html, headers={'Content-Type': 'text/html'})
                    del html
                    collect()  # Garbage Collection nach HTML-Übertragung
                    return response
                except Exception as e:
                    debug_print(f"Fehler beim Laden von index.html: {e}")
                    collect()  # Auch bei Fehlern aufräumen
                    return Response("Error loading page", status_code=500)
            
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
                    self.led_controller.save()
                    return {"status": "ok"}
                except Exception as e:
                    return {"status": "error", "message": str(e)}
                
            @self.app.route('/api/webrepl', methods=['GET','POST'])
            async def api_webrepl(request):
                collect()
                try:
                    import webrepl
                    webrepl.start()
                    return {"status": "ok", "message": "WebREPL started"}
                except Exception as e:
                    debug_print(f"WebREPL Error: {e}")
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
                debug_print(f"WebSocket Nachricht empfangen: {message}")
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
                        if self.timer_manager:
                            timer_type = data.get("timer_type")
                            if timer_type == 'cancel':
                                self.timer_manager.stop()
                            else:
                                self.timer_manager.start(timer_type, data.get("value"))
                    elif message_type == 'rainbow':
                        if not data.get("on", False):
                            self.led_controller.stop_rainbow()
                        else:
                            self.led_controller.start_rainbow(
                                step=data.get("step", 1),
                                wait_ms=data.get("wait_ms", 250)
                            )
                    elif message_type == 'set_default_timer':
                        if self.timer_manager:
                            minutes = int(data.get("value", 0))
                            if minutes > 0:
                                self.timer_manager.default_timer = minutes * 60
                    
                    await self.broadcast_state()
                except Exception as e:
                    debug_print(f"WebSocket Message Error: {e}")
        except Exception as e:
            debug_print(f"WebSocket Handler Error: {e}")
        finally:
            self.websocket_clients.discard(ws)
    
    async def broadcast_state(self):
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
        state = {
            "on": self.led_controller.on,
            "r": self.led_controller.r,
            "g": self.led_controller.g,
            "b": self.led_controller.b,
            "rainbow": bool(self.led_controller.rainbow),
            "rainbow_step": self.led_controller.rainbow_step,
            "rainbow_wait_ms": self.led_controller.rainbow_wait_ms,
        }
        
        if self.timer_manager:
            state["timer_active"] = self.timer_manager.active
            state["timer_type"] = self.timer_manager.timer_type
            state["timer_remaining"] = self.timer_manager.remaining_time
            state["default_timer"] = self.timer_manager.default_timer // 60
        else:
            state["timer_active"] = False
            state["timer_type"] = None
            state["timer_remaining"] = 0
            state["default_timer"] = 15
        
        return state
    
    async def server_task(self):
        """Web Server starten"""
        if self.app:
            await self.app.start_server(host='0.0.0.0', port=80, debug=bool(_DEBUG))
    
    async def start_timer_task(self):
        """Timer Task starten"""
        if self.timer_manager:
            await self.timer_manager.start_task()

def shutdown(led_controller):
    led_controller.save()
    led_controller.shutdown()

    sta = WLAN(STA_IF)
    sta.active(False)
    time.sleep(1)
    deepsleep()

async def main():
    debug_print("=== LED Controller gestartet ===")
    
    led_controller = LedController(NP, (config.red, config.green, config.blue))
    led_controller.on = True
    frontend_manager = FrontendManager(led_controller, lambda: shutdown(led_controller))
    mqtt_manager = MQTTManager(
        led_controller,
        _MQTT_SERVER,
        _MQTT_PORT,
        ) if _MQTT_SERVER else None
    
    tasks = [
        asyncio.create_task(frontend_manager.server_task()),
        asyncio.create_task(frontend_manager.start_timer_task()),
    ]
    if mqtt_manager:
        tasks.append(asyncio.create_task(mqtt_manager.mqtt_task()))
    
    debug_print("=== System bereit ===")
    try:
        await asyncio.gather(*tasks)
    except KeyboardInterrupt:
        debug_print("\nBeende Programm...")
    except Exception:
        frontend_manager.websocket_clients.clear()
        led_controller.shutdown()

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
        collect()


