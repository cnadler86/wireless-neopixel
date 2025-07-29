import asyncio
import logging
from time import localtime, mktime, time

log = logging.getLogger(__name__)

class TimerManager:
    def __init__(self):
        self.remaining_time = 0
        self._task = None
        self._timeout_cbs = []
        self._tick_cbs = []
    
    @property
    def active(self):
        return self._task is not None and not self._task.done()
    
    def register_timeout_callback(self, callback):
        """Callback registrieren der aufgerufen wird wenn Timer abläuft"""
        if callback and callback not in self._timeout_cbs:
            self._timeout_cbs.append(callback)
    
    def register_tick_callback(self, callback):
        """Callback registrieren der bei jedem Tick aufgerufen wird"""
        if callback and callback not in self._tick_cbs:
            self._tick_cbs.append(callback)
    
    def set_time(self, timer_type, value):
        log.debug("Timer konfigurieren: type=%s, value=%s", timer_type, value)
        try:
            if timer_type == 'delay':
                self.remaining_time = value * 60  # Minuten in Sekunden
            elif timer_type == 'time':
                hour, minute = map(int, value.split(':'))
                now = localtime()
                target = mktime((now[0], now[1], now[2], hour, minute, 0, 0, 0))
                current_time = time()
                if target <= current_time:
                    target += 24 * 60 * 60  # Nächster Tag
                self.remaining_time = int(target - current_time)
            else:
                raise ValueError(f"Unbekannter Timer-Typ: {timer_type}")
        except Exception as e:
            log.debug("Timer error: %s", e)
    
    def start(self) -> asyncio.Task:
        """Timer Task starten"""
        if self.remaining_time <= 0:
            log.debug("Timer: Keine Zeit konfiguriert")
            return
        
        if self.active:
            log.debug("Timer läuft bereits")
            return
        
        self._task = asyncio.create_task(self._timer_task())
        log.info("Timer gestartet: %d s", self.remaining_time)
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
            log.debug("Timer Tick: verbleibende Zeit %d s", self.remaining_time)
            
            # Tick Callbacks aufrufen
            for cb in self._tick_cbs:
                try:
                    await cb()
                except Exception as e:
                    log.error("Tick Callback Error: %s", e)
            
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
                    log.debug("Timer abgelaufen")
                    # Timeout Callbacks aufrufen
                    for cb in self._timeout_cbs:
                        try:
                            await cb()
                        except Exception as e:
                            log.error("Timeout Callback Error: %s", e)
                    break
                await asyncio.sleep(1)
        except asyncio.CancelledError:
            log.debug("Timer Task abgebrochen")
        finally:
            self._task = None
            log.debug("Timer Task beendet")
