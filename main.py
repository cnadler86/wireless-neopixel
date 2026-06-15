from micropython import const, opt_level, mem_info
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
import ntptime

from gc import collect, threshold, mem_alloc, mem_free
from machine import deepsleep
from network import STA_IF, WLAN, hostname
from front_end import FrontendManager
from neopixel_as import NPController, MQTTManager
from timer_as import TimerManager

LOG_LEVEL = logging.INFO  # DEBUG nur zur Fehlersuche - kostet in heißen Schleifen CPU/RAM
logging.basicConfig(level=LOG_LEVEL)
log = logging.getLogger(__name__)

# GC einmalig konfigurieren statt in heißen Schleifen manuell zu sammeln:
# automatischer GC, sobald nach dem letzten Sammeln ~3/4 des freien Speichers belegt wurde.
collect()
threshold(mem_free() // 4 + mem_alloc())

_HOSTNAME = getattr(config, 'hostname', 'wireless-neopixel')
_SSID = getattr(config, 'wifi_ssid', '')
_WIFI_PW = getattr(config, 'wifi_password', '')
_DEFAULT_TIMER = getattr(config, 'default_timer', const(15)) # Default Timer in Minuten

_MQTT_BROKER = getattr(config, 'mqtt_server', None)
_MQTT_PORT = getattr(config, 'mqtt_port', const(1883))

sta = WLAN(STA_IF)
sta.active(True)

async def setup_wifi(ssid, password, host_str=''):
    try:
        log.info("Starte WLAN Setup...")
        if host_str:
            log.debug("hostname: %s",host_str)
            hostname(host_str)
        log.info("Verbinde mit %s ...", ssid)
        sta.connect(ssid, password)
        while not sta.isconnected():
            log.debug("warte auf wifi")
            await asyncio.sleep(1)
        local_ip = sta.ifconfig()[0]
        sta.config(pm=sta.PM_POWERSAVE)
        ntptime.host = sta.ifconfig()[2]
        ntptime.settime()
        log.info("WLAN verbunden: http://%s", local_ip)
        return local_ip
    except Exception as e:
        log.error("WLAN Setup Fehler: %s", e)
        return None
    finally:
        collect()

FREQ_SET = False
async def rainbow_freq(npc: NPController):
    global FREQ_SET
    if npc.rainbow_active and not FREQ_SET:
        freq(BASE_FREQ)
        FREQ_SET = True
        log.debug("set frequency to %d", BASE_FREQ)
    elif not npc.rainbow_active and FREQ_SET:
        freq(BASE_FREQ // 2)
        FREQ_SET = False
        log.debug("set frequency to %d", BASE_FREQ // 2)

async def main():
    log.debug("=== LED Controller gestartet ===")
    
    led_controller = NPController(NP)
    led_controller.on = True
    led_controller.register_callback(rainbow_freq)

    async def shutdown():
        try:
            log.info("System Shutdown eingeleitet")
            sta = WLAN(STA_IF)
            sta.active(False)
            led_controller.save()
            await asyncio.wait_for(led_controller.shutdown(),5)
        finally:
            deepsleep()

    tasks = []
    try:
        timer_manager = TimerManager()
        if _DEFAULT_TIMER > 0:
            timer_manager.set_time('delay', _DEFAULT_TIMER)
            timer_manager.register_timeout_callback(shutdown)
            tasks.append(timer_manager.start())
            log.debug("Default Timer gestartet: %d s", _DEFAULT_TIMER)

        log.info("=== System bereit ===")
        print(mem_info())

        local_ip = await setup_wifi(_SSID, _WIFI_PW, _HOSTNAME)
        if local_ip:
            frontend_manager = FrontendManager(led_controller, timer_manager)
            tasks.append(asyncio.create_task(frontend_manager.server_task()))
            
            if _MQTT_BROKER:
                mqtt_manager = MQTTManager(led_controller, _SSID, _WIFI_PW, _MQTT_BROKER, _MQTT_PORT)
                led_controller.register_callback(mqtt_manager.publish_status)
                tasks.append(asyncio.create_task(mqtt_manager.mqtt_task()))

        await asyncio.gather(*tasks)
    finally:
        await led_controller.shutdown()
        collect()

if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        log.info("Programm beendet")
    except Exception as e:
        log.error("Kritischer Fehler: %s", e)
