import logging
from gc import collect
from json import dumps, loads

from microdot import Microdot, Response
from microdot.websocket import with_websocket

from neopixel_as import NPController
from timer_as import TimerManager

log = logging.getLogger(__name__)

class FrontendManager:
    """Frontend Management als AsyncIO Task"""
    def __init__(self, led_controller:NPController, timer_manager=None):
        self.led_controller = led_controller
        self.led_controller.register_callback(self.broadcast_state)
        if timer_manager is None:
            timer_manager = TimerManager()
        self.timer_manager = timer_manager
        # Broadcast State als Tick Callback registrieren
        self.timer_manager.register_tick_callback(self.broadcast_state)
        self.websocket_clients = set()
        self.app = None
        self._setup_routes()

    def _setup_routes(self):
        try:
            self.app = Microdot()
            
            @self.app.route('/')
            async def index(request):
                log.debug("Index aufgerufen")
                try:
                    collect()
                    with open('index.html', 'r', encoding='utf-8') as html_file:
                        html = html_file.read()
                    response = Response(html, headers={'Content-Type': 'text/html'})
                    del html
                    return response
                except Exception as e:
                    log.error("Error loading page: %s", e)
                    return Response(f"Error loading page {e}", status_code=500)
                finally:
                    collect()
            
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
                    log.error("WebREPL Error: %s", e)
                    return {"status": "error", "message": str(e)}
                finally:
                    collect()
            
        except ImportError:
            log.error("Microdot nicht verfügbar")
    
    async def _websocket_handler(self, ws):
        """WebSocket Handler"""
        self.websocket_clients.add(ws)
        log.info("WebSocket verbunden. Aktive: %d", len(self.websocket_clients))
        await ws.send(dumps(self._get_state()))
        controller = self.led_controller
        try:
            while True:
                message = await ws.receive()
                log.debug("WebSocket msg: %s", message)
                try:
                    data = loads(message)
                    message_type = data.get('type')
                    
                    if message_type == 'toggle':
                        await controller.set_on(not controller.on)
                    elif message_type == 'rgb':
                        await controller.set_color(
                            data.get("r", controller.r),
                            data.get("g", controller.g),
                            data.get("b", controller.b)
                        )
                    elif message_type == 'timer':
                        timer_type = data.get("timer_type")
                        if timer_type == 'cancel':
                            self.timer_manager.stop()
                        else:
                            self.timer_manager.set_time(timer_type, data.get("value"))
                            self.timer_manager.start()
                        await self.broadcast_state()
                    elif message_type == 'rainbow':
                        if not data.get("on", False):
                            await controller.stop_rainbow()
                        else:
                            if not controller.rainbow_active:
                                await controller.start_rainbow(
                                    step=data.get("step", 1),
                                    wait_ms=data.get("wait_ms", 250)
                                    )
                            else:
                                controller.rainbow_step = data.get("step", controller.rainbow_step)
                                controller.rainbow_wait_ms = data.get("wait_ms", controller.rainbow_wait_ms)
                except Exception as e:
                    log.error("WebSocket msg error: %s", e)
        except Exception as e:
            log.error("WebSocket Handler Error: %s", e)
        finally:
            self.websocket_clients.discard(ws)
    
    async def broadcast_state(self, *args, **kwargs):
        if self.websocket_clients:
            message = dumps(self._get_state())
            disconnected = set()
            for ws in list(self.websocket_clients):  # Copy erstellen
                try:
                    await ws.send(message)
                except Exception as e:
                    log.error("WebSocket send failed: %s", e)
                    disconnected.add(ws)
            self.websocket_clients.difference_update(disconnected)
            if disconnected:
                log.debug("Removed %d clients", len(disconnected))
    
    def _get_state(self):
        """Aktueller State als Dict"""
        return {
            "on": self.led_controller.on,
            "r": self.led_controller.r,
            "g": self.led_controller.g,
            "b": self.led_controller.b,
            "rainbow": self.led_controller.rainbow_active,
            "rainbow_step": self.led_controller.rainbow_step,
            "rainbow_wait_ms": self.led_controller.rainbow_wait_ms,
            "timer_active" : self.timer_manager.active,
            "timer_remaining" : self.timer_manager.remaining_time,
        }
    
    async def server_task(self):
        """Web Server starten"""
        if self.app:
            log.info("Web Server gestartet")
            await self.app.start_server(port=80, debug = log.level==logging.DEBUG)