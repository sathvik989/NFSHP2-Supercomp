#!/usr/bin/env python3
"""H110 (the lead 2026-11-22): the track map web UI - every location's roads with each route's start, finish, split
checkpoints, grid and route-closing barriers (scripts/track_maps.py reads them from the disc), our tracks 67+ (their opened
barriers, the editor's placed barriers and race markers), and our notes: pins on the maps, a test status per track, and new tracks drawn by hand (notes' "planned": name, circuit /
point to point, points snapped onto the existing tracks' lines). Route lines from each route's own in-race map
(track_hud_lines.py -> hud_lines.json).
Nothing here changes the game. A local page on this machine only (127.0.0.1); the maps are game data (track_editor/maps,
never in git); the notes go to track_editor/track_notes.json (Claude reads them from there).

    track_map_ui.py [--port 8765]      then open http://127.0.0.1:8765
(runs track_maps.py first when track_editor/maps/tracks.json is missing)
"""
import argparse
import http.server
import json
import os
import subprocess
import sys
import threading
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
MAPS = os.path.join(ROOT, 'track_editor', 'maps')
NOTES = os.path.join(ROOT, 'track_editor', 'track_notes.json')
PAGE = os.path.join(HERE, 'track_map_ui.html')
MODELS_PAGE = os.path.join(HERE, 'track_model_ui.html')  # (/models: the track select's 3D maps, cut and overlaid by hand)
_MINI_LOCK = threading.Lock()


_MINI_STAMP = [None]


def mini():
    """track_mini_model, loaded again when its file changed: a server left running built with the code of its start
    (2026-12-12: one from before the layers' own triangles dropped every fill, cut piece and tidy wall from the build)"""
    sys.path.insert(0, HERE) if HERE not in sys.path else None
    import importlib
    import track_mini_model
    stamp = os.path.getmtime(os.path.join(HERE, 'track_mini_model.py'))
    if _MINI_STAMP[0] not in (None, stamp):
        importlib.reload(track_mini_model)
    _MINI_STAMP[0] = stamp
    return track_mini_model


class Handler(http.server.BaseHTTPRequestHandler):
    def send(self, code, body, kind):
        self.send_response(code)
        self.send_header('Content-Type', kind)
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split('?')[0]
        if path in ('/', '/index.html'):
            return self.send(200, open(PAGE, 'rb').read(), 'text/html; charset=utf-8')
        if path == '/models':
            return self.send(200, open(MODELS_PAGE, 'rb').read(), 'text/html; charset=utf-8')
        if path.startswith('/api/mini/'):
            q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            try:
                with _MINI_LOCK:
                    m = mini()
                    if path == '/api/mini/list':
                        out = {'ea': m.ea_routes(), 'tracks': [{'num': n, 'name': v[0], 'base': v[1]} for n, v in sorted(m.TRACKS.items())]}
                    elif path == '/api/mini/source':
                        out = m.source(q['src'][0])
                    elif path == '/api/mini/lap':
                        lap, _total, roads = m.lap_of(int(q['track'][0]))
                        out = {'lap': lap, 'roads': roads}
                    elif path == '/api/mini/edit':
                        f = m.edit_file(int(q['track'][0]))
                        out = json.load(open(f)) if os.path.exists(f) else {'layers': []}
                    else:
                        return self.send(404, b'not found', 'text/plain')
                return self.send(200, json.dumps(out).encode(), 'application/json')
            except (Exception, SystemExit) as e:
                return self.send(500, str(e).encode(), 'text/plain')
        if path == '/api/notes':
            data = open(NOTES, 'rb').read() if os.path.exists(NOTES) else b'{"pins": [], "tracks": {}}'
            return self.send(200, data, 'application/json')
        if path.startswith('/maps/'):
            name = os.path.basename(path)
            f = os.path.join(MAPS, name)
            if os.path.isfile(f):
                kind = 'image/png' if name.endswith('.png') else 'application/json'
                return self.send(200, open(f, 'rb').read(), kind)
        self.send(404, b'not found', 'text/plain')

    def do_POST(self):
        if self.path.startswith('/api/mini/'):
            q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
            try:
                with _MINI_LOCK:
                    m = mini()
                    num = int(q['track'][0])
                    if num not in m.TRACKS:
                        raise ValueError('not one of our tracks')
                    if self.path.startswith('/api/mini/edit'):
                        data = json.loads(body)
                        assert isinstance(data.get('layers'), list)
                        f = m.edit_file(num)
                        with open(f + '.tmp', 'w') as o:
                            json.dump(data, o)
                        os.replace(f + '.tmp', f)
                        return self.send(200, b'saved', 'text/plain')
                    if self.path.startswith('/api/mini/tidy'):  # (walls for open road edges, kinks smoothed, doubled road cut)
                        return self.send(200, m.repair(num).encode(), 'text/plain')
                    if self.path.startswith('/api/mini/build'):
                        return self.send(200, m.build_edit(num).encode(), 'text/plain')
                return self.send(404, b'not found', 'text/plain')
            except (Exception, SystemExit) as e:
                return self.send(500, str(e).encode(), 'text/plain')
        if self.path != '/api/notes':
            return self.send(404, b'not found', 'text/plain')
        body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        try:
            data = json.loads(body)
            assert isinstance(data.get('pins'), list) and isinstance(data.get('tracks'), dict)
        except Exception:
            return self.send(400, b'bad notes', 'text/plain')
        tmp = NOTES + '.tmp'
        with open(tmp, 'w') as f:
            json.dump(data, f, indent=1)
        os.replace(tmp, NOTES)  # (one write at a time: the file is never half written)
        self.send(200, b'{"ok": true}', 'application/json')

    def log_message(self, *a):
        pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', type=int, default=8765)
    a = ap.parse_args()
    if not os.path.exists(os.path.join(MAPS, 'tracks.json')):
        subprocess.run([sys.executable, os.path.join(HERE, 'track_maps.py')], check=True)
    if not os.path.exists(os.path.join(MAPS, 'hud_lines.json')):  # (each route's line from its in-race map)
        subprocess.run([sys.executable, os.path.join(HERE, 'track_hud_lines.py')], check=False)
    srv = http.server.ThreadingHTTPServer(('127.0.0.1', a.port), Handler)
    print(f'the 3D map models (cut / overlay): http://127.0.0.1:{a.port}/models')
    print(f'track maps: http://127.0.0.1:{a.port}  (notes: {NOTES}; Ctrl+C to stop)')
    srv.serve_forever()


if __name__ == '__main__':
    main()
