#!/usr/bin/env python3
"""Exercise the native GLES routes against a disposable loopback Ether fixture."""
import argparse
import json
import os
import struct
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from tv_assert_shell import start_headless, http, wait_for

FIXTURES = Path('tests/fixtures/ether')
TITLES = ['The Last Crossing', 'Orbit', 'Night Watch', 'Afterlight', 'The Archive',
          'Still Water', 'First Snow', 'Downriver', 'The Explorer', 'The Long Road']
ART = ['adventure', 'science_fiction', 'thriller', 'drama', 'history',
       'mystery', 'war', 'fantasy', 'action', 'western']
SYNOPSIS = 'A young cartographer sets out to find the last pass through the mountains before winter closes in.'


def fixture(name):
    return json.loads((FIXTURES / (name + '.json')).read_text())


def card(index):
    ident = f'{index+1:032x}'
    return dict(content_id=ident, play_content_id=ident, title=TITLES[index],
                type='movie', year=2025-index, runtime=116+index,
                overview=SYNOPSIS,
                poster_url='/api/v2/images/' + ART[index], backdrop_url='/api/v2/images/' + ART[index])


def document(path):
    if '/home/sections' in path:
        return {'sections': [dict(id='new', section_type='recently_added', title='New in Movies',
                                  customized=False, featured=False, is_custom=False,
                                  item_limit=10, total_count=10, items=[card(i) for i in range(10)])]}
    if '/home/capabilities' in path:
        return dict(state='available', allowed=True, section_item_limit_max=100)
    if '/playback/capabilities' in path:
        caps = fixture('playback-capabilities')
        caps['features'] += ['ether_direct_delivery_only_v1', 'ether_direct_play_grants_v1']
        caps['direct_play_grants'] = {'revision': 1}
        return caps
    if '/catalog/items/' in path:
        detail = fixture('item-detail')
        detail.update(card(int(path.split('/')[-1].split('?')[0], 16)-1))
        detail['versions'] = [dict(detail['versions'][0], file_id=str(9000+i),
                                   file_name=f'Edition {i+1}.mkv') for i in range(12)]
        return detail
    return {}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        if '/images/' in self.path:
            slug = self.path.split('/')[-1].split('?')[0]
            filename = args.art / ('tmdb_discover_popular_' + slug + '.jpg')
            if slug not in ART or not filename.is_file():
                self.send_error(404)
                return
            body, kind = filename.read_bytes(), 'image/jpeg'
        else:
            body, kind = json.dumps(document(self.path)).encode(), 'application/json'
        self.send_response(200)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def live(base):
    """Serve only native screenshots and the six remote keys on the preview port."""
    page = b"""<!doctype html><meta name="viewport" content="width=device-width">
<title>Silo native preview</title>
<style>body{margin:0;background:#121216;color:#ccc;font:16px system-ui;text-align:center}
img{display:block;width:100%;height:calc(100vh - 60px);object-fit:contain}
button{color:white;background:#36363b;border:0;border-radius:20px;margin:6px;padding:10px 20px}</style>
<img alt="Native webOS frame" src="/screen">
<script>
const keys = {ArrowLeft:'left', ArrowUp:'up', ArrowDown:'down', ArrowRight:'right',
              Enter:'enter', Escape:'back', Backspace:'back'};
const image = document.querySelector('img');
let timer;
function refresh() { image.src='/screen?'+Date.now(); }
function schedule(ms) { clearTimeout(timer); timer=setTimeout(refresh,ms); }
image.onerror=()=>schedule(500);
async function send(key) {
  await fetch('/'+key,{method:'POST',headers:{'X-Silo-Preview':'1'}});
  schedule(190);
}
onkeydown=e=>{if(keys[e.key]){e.preventDefault(); if(!e.repeat) send(keys[e.key]);}};
for (const key of new Set(Object.values(keys))) {
  const b=document.createElement('button'); b.textContent=key; b.onclick=()=>send(key);
  document.body.append(b);
}
const reload=document.createElement('button'); reload.textContent='Refresh'; reload.onclick=refresh;
document.body.append(reload);
</script>"""

    class Remote(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == '/':
                code, mime, body = 200, 'text/html', page
            elif self.path.partition('?')[0] == '/screen':
                code, body = http(base, '/screenshot')
                mime = 'image/png'
            else:
                self.send_error(404)
                return
            self.send_response(code)
            self.send_header('Content-Type', mime)
            self.send_header('Cache-Control', 'no-store')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            key = self.path[1:]
            if (self.headers.get('X-Silo-Preview') != '1' or
                    key not in ('left', 'up', 'right', 'down', 'enter', 'back')):
                self.send_error(403)
                return
            code, _ = http(base, '/input', method='POST', body={'key': key})
            self.send_response(code)
            self.end_headers()

    with ThreadingHTTPServer((os.getenv('SILO_PREVIEW_BIND', '127.0.0.1'), 8098), Remote) as remote:
        print('Native preview at http://127.0.0.1:8098/  Arrow keys, Enter and Escape', flush=True)
        remote.serve_forever()


def run(directory):
    os.environ.update(SILO_STATE_DIR=str(directory), SILO_NATIVE_PREVIEW='1',
                      LIBGL_ALWAYS_SOFTWARE='1', EGL_PLATFORM='surfaceless')
    if args.appearance == 'couch':
        (directory/'display.json').write_text(json.dumps(dict(
            version=1, text_size='large', contrast='high', reduce_motion=True)))
    if not args.empty:
        settings = dict(base_url=f'http://127.0.0.1:{server.server_port}', token='preview-only',
                        server_id='demo', account_id='guest', profile_id='preview')
        (directory/'ether.json').write_text(json.dumps(settings))
        entries, pins = [], []
        for i in range(4):
            key = 'ether-direct|ether|demo|guest|preview|' + card(i)['content_id'] + '|ed|rep'
            pins.append(dict(scopeKey='ether|demo|guest|preview', itemId=card(i)['content_id'],
                             selection='explicit', fileId='9000', editionId='ed', representationId='rep',
                             byteLength=19044761600, strongEtag='"demo"', contentEncoding='identity',
                             title=TITLES[i], versionLabel='Edition 1', updatedAtMs=100-i))
            entries.append(dict(id=key, sourceId=key, title=TITLES[i], sourceUri='ether:preview',
                                identityStrength='verified', positionNs=(37+i*22)*60_000_000_000,
                                durationNs=(116+i)*60_000_000_000, watched=False, updatedAtMs=100-i))
        (directory/'direct_play_pins.json').write_text(json.dumps(dict(version=1, pins=pins)))
        (directory/'library.json').write_text(json.dumps(dict(version=1, entries=entries)))
    proc, base = start_headless(args.binary, directory)
    try:
        def state():
            return json.loads(http(base, '/state')[1])

        results = []

        def capture(name, route=None, focus=None):
            target = state()['frames'] + (14 if name == 'home' else 3)
            wait_for(lambda: state()['frames'] >= target, timeout=40, what='native frames')
            time.sleep(.25)
            for _ in range(5):
                code, png = http(base, '/screenshot')
                if code != 503:
                    break
                time.sleep(.25)
            if (code != 200 or not png.startswith(b'\x89PNG\r\n\x1a\n') or
                    len(png) < 24 or struct.unpack('>II', png[16:24]) != (1920, 1080)):
                raise RuntimeError(f'{name}: no 1920×1080 GLES capture (HTTP {code})')
            st = state()
            if route is not None and st['route'] != route:
                raise RuntimeError(f"{name}: expected {route}, got {st['route']}")
            if focus is not None and st['focusedElement'] != focus:
                raise RuntimeError(f"{name}: expected focus {focus}, got {st['focusedElement']}")
            (args.out/(name+'.png')).write_bytes(png)
            results.append(dict(name=name, route=st['route'], focus=st['focusedElement'],
                                frame=st['frames']))
            print(name, st['route'], st['focusedElement'])
            return st, png

        def press(key):
            code, body = http(base, '/input', method='POST', body={'key': key})
            if code != 200:
                raise RuntimeError(f'{key} was not queued (HTTP {code})')
            command = json.loads(body)['id']

            def completed():
                status, reply = http(base, f'/commands/{command}')
                if status != 200:
                    return None
                result = json.loads(reply)
                if result['state'] in ('pending', 'idle'):
                    return None
                return result

            result = wait_for(completed, timeout=5, what=f'completion of {key}')
            if result['state'] not in ('applied', 'no-effect'):
                raise RuntimeError(f"{key} was not applied: {result['state']}")

        if not args.empty:
            wait_for(lambda: state()['focusedElement'] == 'home-cw-0', timeout=30)
        initial, home = capture('empty' if args.empty else 'home',
                                route='home' if args.smoke else None)
        if args.smoke:
            press('right')
            moved, _ = capture('focused-card', route='home')
            if not moved['focusedElement'] or moved['focusedElement'] == initial['focusedElement']:
                raise RuntimeError('Right did not change the focused Home card')
            def element_text(snapshot, element_id):
                return next((e['text'] for e in snapshot['elements']
                             if e['id'] == element_id and e['visible']), None)

            title = element_text(moved, moved['focusedElement'])
            press('enter')
            opened, detail = capture('detail', route='detail')
            if not title or element_text(opened, 'detail-title') != title:
                raise RuntimeError('Detail did not open the title shown on the focused card')
            if home == detail:
                raise RuntimeError('Home and Detail returned the same image')
            if args.appearance == 'couch':
                title_rect = next((e['rect'] for e in opened['elements']
                                   if e['id'] == 'detail-title' and e['visible']), {})
                if title_rect.get('h', 0) <= 154:
                    raise RuntimeError('Large Text did not reach the painted Detail layout')
            if any(e['id'].startswith('version-row-') for e in opened['elements']):
                raise RuntimeError('Edition rows are visible before opening Versions')
            if opened['focusedElement'] != 'detail-versions':
                press('down')
                wait_for(lambda: state()['focusedElement'] == 'detail-versions',
                         timeout=5, what='published Versions action focus')
            press('enter')
            picker, _ = capture('versions', route='detail')
            if picker['ui'].get('topLayer') != 'detail-versions':
                raise RuntimeError('Versions did not take visible input ownership')
            press('back')
            returned, _ = capture('restored-detail', route='detail', focus='detail-versions')
            if returned['ui'].get('topLayer') == 'detail-versions':
                raise RuntimeError('Back did not dismiss Versions')
            press('back')
            capture('restored-home', route='home', focus=moved['focusedElement'])
        for i, key in enumerate(args.keys):
            press(key)
            capture(str(i+1)+'-'+key)
        (args.out / 'routes.json').write_text(json.dumps(results, indent=2) + '\n')
        if args.live:
            live(base)
    finally:
        proc.terminate()
        proc.wait(timeout=5)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', default='build-qa/silo')
    parser.add_argument('--out', type=Path, default=Path('build-qa/preview'))
    parser.add_argument('--art', type=Path, default=Path('build-qa/demo-art'))
    parser.add_argument('--live', action='store_true', help='browse native frames on localhost:8098')
    parser.add_argument('--appearance', choices=('standard', 'couch'), default='standard',
                        help='couch loads Large Text, High Contrast and Reduce Motion on launch')
    parser.add_argument('--stress-text', action='store_true',
                        help='use long editorial titles and synopsis in the test catalogue')
    parser.add_argument('--empty', action='store_true')
    parser.add_argument('--smoke', action='store_true',
                        help='assert Home → focused card → Detail → Versions → same focused card')
    parser.add_argument('keys', nargs='*')
    args = parser.parse_args()
    if args.stress_text:
        TITLES[:2] = [
            'The Extraordinary Journey Through the Forgotten Valleys of the Northern Mountains',
            'Orbit: A Long Voyage Across the Last Uncharted Regions of the Outer Solar System',
        ]
        SYNOPSIS += ' Her crew must decide which warnings to trust as their old charts fail. The journey becomes harder when no familiar landmark remains in sight.'
    if args.smoke and args.empty:
        parser.error('--smoke needs the populated catalogue fixture')
    args.out.mkdir(exist_ok=True, parents=True)
    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server, tempfile.TemporaryDirectory() as work:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            run(Path(work))
        except KeyboardInterrupt:
            pass
