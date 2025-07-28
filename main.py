from micropython import const, opt_level
opt_level(1)
from machine import Pin, freq
BASE_FREQ = freq()
freq(BASE_FREQ//2)

import config
from neopixel import NeoPixel

NP = NeoPixel(Pin(config.np_pin), config.np_count)
NP.fill((config.red, config.green, config.blue))
NP.write()

import asyncio
import logging
import time

from gc import collect
from machine import deepsleep
from network import STA_IF, WLAN, hostname
from front_end import FrontendManager
from neopixel_as import NPController
from timer_as import TimerManager

LOG_LEVEL = logging.INFO
logging.basicConfig(level=LOG_LEVEL)
log = logging.getLogger(__name__)

_HOSTNAME = getattr(config, 'hostname', "wireless-neopixel")
_DEFAULT_TIMER = getattr(config, 'default_timer', const(15)) # Default Timer in Minuten

_MQTT_SERVER = getattr(config, 'mqtt_server', None)
_MQTT_PORT = getattr(config, 'mqtt_port', const(1883))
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
    if host_str:
        hostname(host_str)
    sta = WLAN(STA_IF)
    sta.active(False)
    await asyncio.sleep(1)
    sta.active(True)
    log.info("Verbinde mit %s ...", ssid)
    sta.connect(ssid, password)
    while not sta.isconnected():
        await asyncio.sleep(1)
    local_ip = sta.ifconfig()[0]
    sta.config(pm=sta.PM_POWERSAVE)
    log.info("WLAN verbunden: http://%s", local_ip)
    return local_ip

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
                    log.debug("Connecting MQTT to %s:%d", self.config['server'], self.config['port'])
                    if await self.client.connect():
                        log.info("MQTT verbunden")
                        await self._publish_status()
                    else:
                        log.debug("MQTT Verbindung fehlgeschlagen, versuche erneut...")
                        await asyncio.sleep(_MQTT_RETRY_DELAY)
                else:
                    await asyncio.sleep(60)
            except Exception as e:
                log.error("MQTT Error: %s", e)
                await asyncio.sleep(_MQTT_RETRY_DELAY)
    
    async def _conn_handler(self, client):
        """MQTT Connection Handler für Subscriptions"""
        log.debug("Subscribing to topics")
        if self.client:
            for topic in _SUBSCRIBE_TOPICS.values():
                log.debug("Subscribing to topic: %s", topic)
                await self.client.subscribe(topic, _QOS)
    
    def _mqtt_callback(self, topic, msg, retained, properties=None):
        """MQTT Callback Handler"""
        topic_str = topic.decode()
        log.debug("MQTT: topic=%s, msg=%s", topic_str, msg)
        try:
            if topic_str == _SUBSCRIBE_TOPICS['on']:
                # Validierung hinzufügen
                if msg in (b"true", b"false"):
                    self.led_controller.on = (msg == b"true")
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
                log.error("MQTT Publish Error: %s", e)


async def shutdown(led_controller:NPController):
    log.info("System Shutdown eingeleitet")
    led_controller.save()
    await led_controller.shutdown()

    sta = WLAN(STA_IF)
    sta.active(False)
    time.sleep(1)
    deepsleep()

async def main():
    log.debug("=== LED Controller gestartet ===")
    
    led_controller = NPController(NP)
    led_controller.on = True
    tasks = []

    timer_manager = TimerManager()
    async def shutdown_callback():
        await shutdown(led_controller)

    if _DEFAULT_TIMER > 0:
        timer_manager.set_time('delay', _DEFAULT_TIMER)
        timer_manager.register_timeout_callback(shutdown_callback)
        tasks.append(timer_manager.start())
        log.debug("Default Timer gestartet: %d s", _DEFAULT_TIMER)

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
        await led_controller.shutdown()

if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        log.info("Programm beendet")
    except Exception as e:
        log.error("Kritischer Fehler: %s", e)
    finally:
        collect()

