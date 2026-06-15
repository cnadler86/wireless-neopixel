import os
import asyncio
import logging
from gc import collect

from machine import reset as machine_reset
from microdot import Response

log = logging.getLogger(__name__)

# Upload chunk-weise schreiben, damit auch große Dateien nicht den RAM sprengen
_CHUNK = 1024


def _stat(name):
    """(size, is_dir) einer Datei/eines Ordners - oder None wenn nicht vorhanden."""
    try:
        st = os.stat(name)
        return st[6], bool(st[0] & 0x4000)
    except OSError:
        return None


def setup_file_routes(app):
    """Registriert die File-Manager-Routen auf einer bestehenden Microdot-App."""

    @app.route('/files')
    async def files_page(request):
        try:
            return Response.send_file('file_manager.html')
        except Exception as e:
            log.error("file_manager.html fehlt: %s", e)
            return Response("file_manager.html nicht gefunden", status_code=500)

    @app.route('/api/files')
    async def list_files(request):
        files = []
        for name in os.listdir():
            info = _stat(name)
            if info is None:
                continue
            size, is_dir = info
            files.append({'name': name, 'size': size, 'dir': is_dir})
        files.sort(key=lambda f: (not f['dir'], f['name']))
        return {'files': files}

    @app.route('/api/upload/<path:filename>', methods=['POST', 'PUT'])
    async def upload(request, filename):
        # Roher Datei-Body wird gestreamt (fetch(..., {body: file})), kein Multipart.
        try:
            remaining = request.content_length or 0
            written = 0
            with open(filename, 'wb') as f:
                while remaining > 0:
                    chunk = await request.stream.read(min(_CHUNK, remaining))
                    if not chunk:
                        break
                    f.write(chunk)
                    written += len(chunk)
                    remaining -= len(chunk)
            collect()
            log.info("Upload: %s (%d Bytes)", filename, written)
            return {'status': 'ok', 'name': filename, 'size': written}
        except Exception as e:
            log.error("Upload-Fehler (%s): %s", filename, e)
            return {'status': 'error', 'message': str(e)}, 500

    @app.route('/api/download/<path:filename>')
    async def download(request, filename):
        try:
            return Response.send_file(filename, content_type='application/octet-stream')
        except Exception as e:
            log.error("Download-Fehler (%s): %s", filename, e)
            return Response("Datei nicht gefunden", status_code=404)

    @app.route('/api/delete', methods=['POST'])
    async def delete(request):
        name = (request.json or {}).get('name')
        if not name:
            return {'status': 'error', 'message': 'kein Dateiname'}, 400
        try:
            os.remove(name)
            log.info("Gelöscht: %s", name)
            return {'status': 'ok'}
        except Exception as e:
            log.error("Lösch-Fehler (%s): %s", name, e)
            return {'status': 'error', 'message': str(e)}, 500

    @app.route('/api/reboot', methods=['POST'])
    async def reboot(request):
        log.info("Reboot angefordert")

        async def _do_reboot():
            await asyncio.sleep(1)  # Antwort noch ausliefern, dann neustarten
            machine_reset()

        asyncio.create_task(_do_reboot())
        return {'status': 'ok', 'message': 'rebooting'}
