from micropython import const, opt_level
opt_level(1)
from machine import Pin, freq
freq(80000000)

import config
from neopixel import NeoPixel

NP = NeoPixel(Pin(config.np_pin), config.np_count)
NP.fill((config.red, config.green, config.blue))
NP.write()

import asyncio
import logging
import time

from gc import collect
from json import dumps, loads
from machine import DEEPSLEEP_RESET, deepsleep, reset_cause
from network import STA_IF, WLAN, hostname

logging.basicConfig(level=logging.INFO)
log = logging.getLogger(__name__)

_WIFI_TIMEOUT = const(10)  # Timeout für WLAN-Verbindung in Sekunden
_HOSTNAME = getattr(config, 'hostname', "wireless-neopixel")

_DEFAULT_TIMER = getattr(config, 'default_timer', const(15)) # Default Timer in Minuten

_MQTT_SERVER = config.mqtt_server if hasattr(config, 'mqtt_server') else ''
_MQTT_PORT = config.mqtt_port if hasattr(config, 'mqtt_port') else const(1883)
_MQTT_RETRY_DELAY = const(5)
_QOS = const(0)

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

async def setup_wifi(ssid, password, host_str=''):
    if not ssid or not password:
        print("setup_wifi: Keine WLAN-Credentials gesetzt!")
        return None
    if host_str:
        hostname(host_str)
    sta = WLAN(STA_IF)
    sta.active(False)
    time.sleep(1)
    sta.active(True)
    log.info(f"Verbinde mit {ssid} ...")
    sta.connect(ssid, password)
    timeout = 0
    while not sta.isconnected() and timeout < _WIFI_TIMEOUT:
        time.sleep(1)
        timeout += 1
    if not sta.isconnected():
        log.debug("WLAN Verbindung fehlgeschlagen!")
        return None
    local_ip = sta.ifconfig()[0]
    sta.config(pm=sta.PM_POWERSAVE)
    log.info(f"WLAN verbunden: http://{local_ip}")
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
        self.stop_rainbow()
        self._set_color(r, g, b)
    
    def _val_color(self, value):
        return max(0, min(255, value))

    def _set_color(self, r, g, b):
        self.r = self._val_color(r)
        self.g = self._val_color(g)
        self.b = self._val_color(b)
        self._update_led()

    def start_rainbow(self, step=1, wait_ms=250):
        """Startet den Regenbogen-Effekt"""
        self.rainbow_step = max(1, min(36, step))
        self.rainbow_wait_ms = max(100, min(1000, wait_ms))
        self.rainbow_start_pos = self._rgb_to_wheel_pos(self.r, self.g, self.b)
        self.rainbow = asyncio.create_task(self._rainbow_task())
        log.debug(f"Regenbogen gestartet: Step={self.rainbow_step}, Wait={self.rainbow_wait_ms}ms")

    def stop_rainbow(self):
        """Stoppt den Regenbogen-Effekt"""
        if self.rainbow:
            self.rainbow.cancel()
            self.rainbow = None

    def shutdown(self):
        self.stop_rainbow()
        M = max(self.r, self.g, self.b, 1)
        for i in reversed(range(M)):
            self._update_led((self.r*i//M, self.g*i//M, self.b*i//M))
            time.sleep(0.001)
        self.on = False

    def save(self, path='config.py'):
        if self.rainbow:
            return False  # Rainbow läuft, nicht speichern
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

            log.debug(f"Farbwerte gespeichert: R={self.r}, G={self.g}, B={self.b}")
            return True
        except Exception as e:
            log.error(f"Fehler beim Speichern: {e}")
            return False

    def _update_led(self, color=None):
        if self.on:
            if color is None:
                color = (self.r, self.g, self.b)
            else:
                color = (self._val_color(color[0]), 
                         self._val_color(color[1]), 
                         self._val_color(color[2]))
        else:
            color = (0, 0, 0)
        log.debug(f"LED Farbe gesetzt: {color}")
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
        min_distance = 255*3
        
        for pos in range(256):
            wr, wg, wb = self._wheel_to_rgb(pos)
            distance = abs(r - wr) + abs(g - wg) + abs(b - wb)
            if distance < min_distance:
                min_distance = distance
                best_pos = pos
        return best_pos
    
    async def _rainbow_task(self):
        """Rainbow Task - läuft im Hintergrund"""
        log.debug("Rainbow Task gestartet")
        try:
            rainbow_pos = self._rgb_to_wheel_pos(self.r, self.g, self.b)
            while self.rainbow:
                self._set_color(*self._wheel_to_rgb(rainbow_pos))
                rainbow_pos = (rainbow_pos + self.rainbow_step) % 256
                await asyncio.sleep(self.rainbow_wait_ms / 1000)
        finally:
            self.rainbow = None
            log.debug("Rainbow Task beendet")

class TimerManager:
    def __init__(self):
        self.remaining_time = 0
        self._task = None
        self._timeout_callbacks = []  # Liste für Timer-abgelaufen Callbacks
        self._tick_callbacks = []     # Liste für Tick Callbacks
    
    @property
    def active(self):
        return self._task is not None and not self._task.done()
    
    def register_timeout_callback(self, callback):
        """Callback registrieren der aufgerufen wird wenn Timer abläuft"""
        if callback and callback not in self._timeout_callbacks:
            self._timeout_callbacks.append(callback)
            log.debug(f"Timeout Callback registriert: {len(self._timeout_callbacks)} callbacks")
    
    def register_tick_callback(self, callback):
        """Callback registrieren der bei jedem Tick aufgerufen wird"""
        if callback and callback not in self._tick_callbacks:
            self._tick_callbacks.append(callback)
            log.debug(f"Tick Callback registriert: {len(self._tick_callbacks)} callbacks")
    
    def set_time(self, timer_type, value):
        log.debug(f"Timer konfigurieren: type={timer_type}, value={value}")
        try:
            if timer_type == 'delay':
                self.remaining_time = value * 60  # Minuten in Sekunden
                log.debug(f"Timer konfiguriert: {value} Minuten")
            elif timer_type == 'time':
                hour, minute = map(int, value.split(':'))
                now = time.localtime()
                target = time.mktime((now[0], now[1], now[2], hour, minute, 0, 0, 0))
                current_time = time.time()
                if target <= current_time:
                    target += 24 * 60 * 60  # Nächster Tag
                self.remaining_time = int(target - current_time)
                log.debug(f"Timer konfiguriert für: {value}")
            else:
                raise ValueError(f"Unbekannter Timer-Typ: {timer_type}")
        except Exception as e:
            log.debug(f"Timer Konfiguration Error: {e}")
    
    def start(self):
        """Timer Task starten"""
        if self.remaining_time <= 0:
            log.debug("Timer kann nicht gestartet werden: Keine Zeit konfiguriert")
            return
        
        if self.active:
            log.debug("Timer läuft bereits")
            return
        
        self._task = asyncio.create_task(self._timer_task())
        log.info(f"Timer gestartet: {self.remaining_time} Sekunden")
        return self._task
    
    def stop(self):
        """Timer Task stoppen"""
        if self._task and not self._task.done():
            self._task.cancel()
            self._task = None
            log.debug("Timer gestoppt")
        self.remaining_time = 0
    
    async def tick(self):
        """Timer um 1 Sekunde verringern - wird von timer_task aufgerufen"""
        if self.remaining_time > 0:
            self.remaining_time -= 1
            log.debug(f"Timer Tick: verbleibende Zeit {self.remaining_time} Sekunden")
            
            # Tick Callbacks aufrufen
            for callback in self._tick_callbacks:
                try:
                    await callback()
                except Exception as e:
                    log.error(f"Tick Callback Error: {e}")
            
            if self.remaining_time <= 0:
                log.debug("Timer abgelaufen")
                return True
        return False
    
    async def _timer_task(self):
        """Timer Task - läuft im Hintergrund"""
        log.debug("Timer Task gestartet")
        try:
            while self.remaining_time > 0:
                finished = await self.tick()
                if finished:
                    log.debug("Timer abgelaufen - Callbacks werden aufgerufen")
                    # Timeout Callbacks aufrufen
                    for callback in self._timeout_callbacks:
                        try:
                            callback()
                        except Exception as e:
                            log.error(f"Timeout Callback Error: {e}")
                    break
                await asyncio.sleep(1)
        except asyncio.CancelledError:
            log.debug("Timer Task abgebrochen")
        finally:
            self._task = None
            log.debug("Timer Task beendet")


class MQTTManager:
    """MQTT Management als AsyncIO Task"""
    def __init__(self, led_controller, server=None, port=1883):
        from mqtt_as import MQTTClient
        from mqtt_as import config as mqtt_config
        collect()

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
        log.debug("MQTT Setup gestartet")

        while self.client:
            try:
                if not self.client.isconnected():
                    log.debug(f"Connecting MQTT to {self.config['server']}:{self.config['port']}")
                    if await self.client.connect():
                        log.info("MQTT verbunden")
                        await self._publish_status()
                    else:
                        log.debug("MQTT Verbindung fehlgeschlagen, versuche erneut...")
                        await asyncio.sleep(_MQTT_RETRY_DELAY)
                else:
                    await asyncio.sleep(60)
            except Exception as e:
                log.error(f"MQTT Error: {e}")
                await asyncio.sleep(_MQTT_RETRY_DELAY)
    
    async def _conn_handler(self, client):
        """MQTT Connection Handler für Subscriptions"""
        log.debug("Subscribing to topics")
        if self.client:
            for topic in _SUBSCRIBE_TOPICS.values():
                log.debug(f"Subscribing to topic: {topic}")
                await self.client.subscribe(topic, _QOS)
    
    def _mqtt_callback(self, topic, msg, retained, properties=None):
        """MQTT Callback Handler"""
        topic_str = topic.decode()
        log.debug(f"MQTT: topic={topic_str}, msg={msg}")
        try:
            if topic_str == _SUBSCRIBE_TOPICS['on']:
                # Validierung hinzufügen
                if msg in (b"true", b"false"):
                    self.led_controller.on = (msg == b"true")
                else:
                    log.error(f"Invalid on value: {msg}")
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
                            log.debug(f"RGB values out of range: {r},{g},{b}")
                    else:
                        log.debug(f"Invalid RGB format: {msg}")
                except ValueError as e:
                    log.error(f"RGB parsing error: {e}")
        except Exception as e:
            log.error(f"MQTT Callback Error: {e}")
    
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
                log.debug("MQTT Status published")
            except Exception as e:
                log.error(f"MQTT Publish Error: {e}")


class FrontendManager:
    """Frontend Management als AsyncIO Task"""
    def __init__(self, led_controller, timer_manager):
        self.led_controller = led_controller
        self.timer_manager = timer_manager
        # Broadcast State als Tick Callback registrieren
        self.timer_manager.register_tick_callback(self.broadcast_state)
        self.websocket_clients = set()
        self.app = None
        self._setup_routes()
    
    def _setup_routes(self):
        try:
            from microdot import Microdot, Response
            from microdot.cors import CORS
            from microdot.websocket import with_websocket

            collect()  # Garbage Collection vor Microdot Import
            self.app = Microdot()
            CORS(self.app, allowed_origins=['*'])
            
            @self.app.route('/')
            async def index(request):
                log.debug("Route / aufgerufen")
                try:
                    collect()
                    with open('index.html', 'r', encoding='utf-8') as html_file:
                        html = html_file.read()
                    response = Response(html, headers={'Content-Type': 'text/html'})
                    del html
                    collect()  # Garbage Collection nach HTML-Übertragung
                    return response
                except Exception as e:
                    log.error(f"Fehler beim Laden von index.html: {e}")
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
                    if self.led_controller.save():
                        return {"status": "ok"}
                    else:
                        return {"status": "error", "message": "cannot save state"}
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
                    log.error(f"WebREPL Error: {e}")
                    return {"status": "error", "message": str(e)}
            
        except ImportError:
            log.debug("Microdot nicht verfügbar")
    
    async def _websocket_handler(self, ws):
        """WebSocket Handler"""
        self.websocket_clients.add(ws)
        log.debug(f"WebSocket verbunden. Aktive: {len(self.websocket_clients)}")
        await ws.send(dumps(self._get_state()))
        
        try:
            while True:
                message = await ws.receive()
                log.debug(f"WebSocket Nachricht empfangen: {message}")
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
                                self.timer_manager.set_time(timer_type, data.get("value"))
                                self.timer_manager.start()
                    elif message_type == 'rainbow':
                        if not data.get("on", False):
                            self.led_controller.stop_rainbow()
                        else:
                            self.led_controller.start_rainbow(
                                step=data.get("step", 1),
                                wait_ms=data.get("wait_ms", 250)
                            )

                    await self.broadcast_state()
                except Exception as e:
                    log.error(f"WebSocket Message Error: {e}")
        except Exception as e:
            log.error(f"WebSocket Handler Error: {e}")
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
                    log.error(f"WebSocket send failed: {e}")
                    disconnected.add(ws)
            self.websocket_clients.difference_update(disconnected)
            if disconnected:
                log.debug(f"Removed {len(disconnected)} disconnected clients")
    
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
            state["timer_remaining"] = self.timer_manager.remaining_time
        else:
            state["timer_active"] = False
            state["timer_type"] = None
            state["timer_remaining"] = 0
            state["default_timer"] = 15
        
        return state
    
    async def server_task(self):
        """Web Server starten"""
        if self.app:
            log.info("Web Server gestartet")
            await self.app.start_server(host='0.0.0.0', port=80, debug=log.level == logging.DEBUG)

def shutdown(led_controller):
    led_controller.save()
    led_controller.shutdown()

    sta = WLAN(STA_IF)
    sta.active(False)
    time.sleep(1)
    deepsleep()

async def main():
    log.debug("=== LED Controller gestartet ===")
    
    led_controller = LedController(NP, (config.red, config.green, config.blue))
    led_controller.on = True
    tasks = []

    timer_manager = TimerManager()
    if _DEFAULT_TIMER > 0:
        timer_manager.set_time('delay', _DEFAULT_TIMER)
        timer_manager.register_timeout_callback(lambda: shutdown(led_controller))
        tasks.append(timer_manager.start())
        log.debug(f"Default Timer gestartet: {_DEFAULT_TIMER} Minuten")

    local_ip = await setup_wifi(config.wifi_ssid, config.wifi_password, _HOSTNAME)
    
    log.info("=== System bereit ===")
    
    if local_ip:
        frontend_manager = FrontendManager(led_controller, timer_manager)
        mqtt_manager = MQTTManager(
            led_controller,
            _MQTT_SERVER,
            _MQTT_PORT,
            ) if _MQTT_SERVER else None
        
        tasks.append(asyncio.create_task(frontend_manager.server_task()))

        if mqtt_manager:
            tasks.append(asyncio.create_task(mqtt_manager.mqtt_task()))
    
    else:
        log.debug("Keine WLAN-Verbindung, starte LED Controller ohne Webserver und MQTT")

    try:
        await asyncio.gather(*tasks)
    except KeyboardInterrupt:
        log.debug("\nBeende Programm...")
    finally:
        led_controller.shutdown()

if __name__ == "__main__":
    try:
        if reset_cause() == DEEPSLEEP_RESET:
            log.debug("Weckung aus Deep Sleep")
        asyncio.run(main())
    except KeyboardInterrupt:
        log.debug("Programm beendet")
    except Exception as e:
        log.error(f"Kritischer Fehler: {e}")
    finally:
        collect()


