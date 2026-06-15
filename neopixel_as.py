import asyncio
import logging
from micropython import const
from neopixel import NeoPixel

from mqtt_as import MQTTClient
from mqtt_as import config as mqtt_config

_MQTT_RETRY_DELAY = const(5)
_QOS = const(0)
_PUBLISH_COALESCE_MS = const(200)  # schnelle Statusänderungen zu einem Publish zusammenfassen

log:logging.Logger = logging.getLogger(__name__)

class NPController:
    def __init__(self, np:NeoPixel):
        self.np = np
        self.r, self.g, self.b = np[0]
        self.on = False if np[0] == (0, 0, 0) else True
        self._set_cb = []
        self._lock = asyncio.Lock()
        self.rainbow = None
        self.rainbow_step = 1
        self.rainbow_wait_ms = 250
    
    @property 
    def rainbow_active(self):
        return self.rainbow is not None and not self.rainbow.done()
    
    async def set_on(self, value):
        self.on = bool(value)
        self._update_led()
        await self._run_cbs()
    
    async def set_color(self, r, g, b):
        await self.stop_rainbow()
        await self._set_color(r, g, b)
        await self._run_cbs()
    
    def register_callback(self, callback):
        """Callback registrieren der aufgerufen wird wenn die Farbe gesetzt wird"""
        if callable(callback):
            self._set_cb.append(callback)

    async def _run_cbs(self):
        """Alle registrierten Callbacks ausführen"""
        tasks = []
        for cb in self._set_cb:
            tasks.append(asyncio.create_task(cb(self)))
        return await asyncio.gather(*tasks) if tasks else None

    def _val_color(self, value):
        return max(0, min(255, value))

    async def _set_color(self, r, g, b):
        async with self._lock:
            self.r = self._val_color(r)
            self.g = self._val_color(g)
            self.b = self._val_color(b)
            self._update_led()

    async def start_rainbow(self, step=1, wait_ms=250):
        """Startet den Regenbogen-Effekt"""
        self.rainbow_step = max(1, min(30, step))
        self.rainbow_wait_ms = max(50, min(1000, wait_ms))
        if not self.rainbow_active:
            self.rainbow = asyncio.create_task(self._rainbow_task())
            log.debug("Regenbogen gestartet: Step=%d, Wait=%dms", self.rainbow_step, self.rainbow_wait_ms)
        await self._run_cbs()
        return self.rainbow

    async def stop_rainbow(self):
        """Stoppt den Regenbogen-Effekt"""
        if self.rainbow:
            self.rainbow.cancel()
            self.rainbow = None
            await self._run_cbs()

    async def shutdown(self):
        await self.stop_rainbow()
        M = max(self.r, self.g, self.b, 1)
        for i in reversed(range(M)):
            self._update_led((self.r*i//M, self.g*i//M, self.b*i//M))
            await asyncio.sleep_ms(12)
        self.on = False

    def save(self, path='config.py'):
        if self.rainbow_active:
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

            log.debug("Farbwerte gespeichert: R=%d, G=%d, B=%d", self.r, self.g, self.b)
            return True
        except Exception as e:
            log.error("Fehler beim Speichern: %s", e)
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
        self.np.fill(color)
        self.np.write()
        log.debug("LED Farbe gesetzt: %s", color)
    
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
                await self._set_color(*self._wheel_to_rgb(rainbow_pos))
                rainbow_pos = (rainbow_pos + self.rainbow_step) % 256
                await asyncio.sleep_ms(self.rainbow_wait_ms)
        finally:
            self.rainbow = None
            log.debug("Rainbow Task beendet")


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

class MQTTManager:
    """MQTT Management als AsyncIO Task"""
    def __init__(self, led_controller, ssid, wifi_pw, server=None, port=1883):
        self.led_controller = led_controller
        self.config = mqtt_config
        self.config.update({
            'ssid': ssid,
            'wifi_pw': wifi_pw,
            'server': server,
            'port': port,
            'will': (_PUBLISH_TOPICS['status'], 'offline', True, 1),
        })
        self.config['subs_cb'] = self._mqtt_callback
        self.config['connect_coro'] = self._conn_handler
        self.client = MQTTClient(self.config)
        self._pub_pending = False
    
    async def mqtt_task(self):
        log.debug("MQTT task gestartet")

        while True:
            try:
                if not self.client.isconnected():
                    log.debug("Connecting MQTT to %s:%d", self.config['server'], self.config['port'])
                    if await self.client.connect():
                        log.info("MQTT verbunden")
                        await self.publish_status()
                    else:
                        log.debug("MQTT Verbindung fehlgeschlagen, versuche erneut...")
                        await asyncio.sleep(_MQTT_RETRY_DELAY)
                else:
                    await asyncio.sleep(60)
            except Exception as e:
                log.error("MQTT Error: %s", e)
                await asyncio.sleep(_MQTT_RETRY_DELAY)
    
    async def _conn_handler(self, client):
        log.debug("Subscribing to topics")
        for topic in _SUBSCRIBE_TOPICS.values():
            log.debug("Subscribing to topic: %s", topic)
            await self.client.subscribe(topic, _QOS)
            await self.publish_status()
    
    def _mqtt_callback(self, topic, msg, retained, properties=None):
        topic_str = topic.decode()
        log.debug("MQTT: topic=%s, msg=%s", topic_str, msg)
        try:
            if topic_str == _SUBSCRIBE_TOPICS['on']:
                # Validierung hinzufügen
                if msg in (b"true", b"false"):
                    asyncio.create_task(self.led_controller.set_on(msg == b"true"))
                else:
                    log.error("Invalid on value: %s", msg)
                    return
            elif topic_str == _SUBSCRIBE_TOPICS['rgb']:
                # Bessere RGB Validierung
                try:
                    values = msg.decode().split(',')
                    if len(values) == 3:
                        r, g, b = map(int, values)
                        if all(0 <= val <= 255 for val in (r, g, b)):
                            asyncio.create_task(self.led_controller.set_color(r, g, b))
                        else:
                            log.debug("RGB values out of range: %d,%d,%d", r, g, b)
                    else:
                        log.debug("Invalid RGB format: %s", msg)
                except ValueError as e:
                    log.error("RGB parsing error: %s", e)
        except Exception as e:
            log.error("MQTT Callback Error: %s", e)
    
    async def publish_status(self, *args, **kwargs):
        """Status-Publish anstoßen - schnelle Aufrufe werden zusammengefasst.

        Wird als Callback bei jeder Statusänderung aufgerufen (z.B. beim Ziehen
        am Color-Picker). Statt jedes Mal zu senden, planen wir einen einzigen
        Publish nach kurzer Verzögerung; weitere Aufrufe in diesem Fenster werden
        ignoriert und der dann aktuelle Stand wird gesendet.
        """
        if self._pub_pending:
            return
        self._pub_pending = True
        asyncio.create_task(self._publish_after_delay())

    async def _publish_after_delay(self):
        try:
            await asyncio.sleep_ms(_PUBLISH_COALESCE_MS)
        finally:
            self._pub_pending = False
        await self._do_publish()

    async def _do_publish(self):
        """Aktuellen Status über MQTT publishen"""
        try:
            await self.client.publish(_PUBLISH_TOPICS['status'], 'online', retain=False, qos=_QOS)
            await self.client.publish(_PUBLISH_TOPICS['rgb'],
                f'{self.led_controller.r},{self.led_controller.g},{self.led_controller.b}',
                retain=False, qos=_QOS)
            await self.client.publish(_PUBLISH_TOPICS['on'],
                'true' if self.led_controller.on else 'false', retain=False, qos=_QOS)
            log.debug("MQTT Status published")
        except Exception as e:
            log.error("MQTT Publish Error: %s", e)