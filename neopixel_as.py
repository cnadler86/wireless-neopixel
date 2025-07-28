import asyncio
import logging
from gc import collect

from neopixel import NeoPixel

log:logging.Logger = logging.getLogger(__name__)

class NPController:
    def __init__(self, np:NeoPixel):
        self.np = np
        self.r, self.g, self.b = np[0]
        self.on = False if np[0] == (0, 0, 0) else True
        self._set_cb = []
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
        self._set_color(r, g, b)
        await self._run_cbs()
    
    def register_callback(self, callback):
        """Callback registrieren der aufgerufen wird wenn die Farbe gesetzt wird"""
        if callable(callback):
            self._set_cb.append(callback)

    async def _run_cbs(self):
        """Alle registrierten Callbacks ausführen"""
        tasks = []
        for cb in self._set_cb:
            tasks.append(asyncio.create_task(cb(self.r, self.g, self.b)))
        return await asyncio.gather(*tasks) if tasks else None

    def _val_color(self, value):
        return max(0, min(255, value))

    def _set_color(self, r, g, b):
        self.r = self._val_color(r)
        self.g = self._val_color(g)
        self.b = self._val_color(b)
        self._update_led()

    async def start_rainbow(self, step=1, wait_ms=250):
        """Startet den Regenbogen-Effekt"""
        self.rainbow_step = max(1, min(36, step))
        self.rainbow_wait_ms = max(100, min(1000, wait_ms))
        self.rainbow_start_pos = self._rgb_to_wheel_pos(self.r, self.g, self.b)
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
            collect()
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
        for i in range(len(self.np)):
            self.np[i] = color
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
                self._set_color(*self._wheel_to_rgb(rainbow_pos))
                rainbow_pos = (rainbow_pos + self.rainbow_step) % 256
                collect()
                await asyncio.sleep_ms(self.rainbow_wait_ms)
        finally:
            self.rainbow = None
            log.debug("Rainbow Task beendet")