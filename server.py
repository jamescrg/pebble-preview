#!/usr/bin/env python3
"""Live browser preview for Pebble watchfaces.

Compiles a watchface's own C against a stand-in for the Pebble firmware (shim/shim.c), runs
it as an ordinary program, and streams what it draws to a web page. Saving a source file
rebuilds and restarts it, so a tweak shows up in about a second.

    python3 server.py            # then open http://localhost:8137
    python3 server.py --root ~/Dev --port 8137
"""
import argparse
import bz2
import glob
import importlib.util
import json
import os
import queue
import re
import struct
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
SHIM = os.path.join(HERE, 'shim')
CACHE = os.path.join(os.path.expanduser('~/.cache'), 'pebble-preview')
SDK = None   # .../sdk-core/pebble, set in main()
ROOT = None  # folder holding the watchface projects

# Commands whose latest value is replayed whenever a watchface is (re)started.
STATEFUL = ('battery', 'connected', 'quiet', '24h', 'steps', 'obstruct', 'offset')

# Where each system font sits in the firmware's resource pack (basalt emulator image).
SYSTEM_FONTS = {
    'GOTHIC_09': 32, 'GOTHIC_14': 33, 'GOTHIC_14_BOLD': 35, 'GOTHIC_18': 36, 'GOTHIC_18_BOLD': 7,
    'GOTHIC_24': 38, 'GOTHIC_24_BOLD': 39, 'GOTHIC_28': 41, 'GOTHIC_28_BOLD': 42,
    'GOTHIC_36': 44, 'GOTHIC_36_BOLD': 45, 'BITHAM_30_BLACK': 46, 'BITHAM_42_BOLD': 47,
    'BITHAM_42_LIGHT': 48, 'BITHAM_42_MEDIUM_NUMBERS': 49, 'BITHAM_34_MEDIUM_NUMBERS': 50,
    'BITHAM_34_LIGHT_SUBSET': 51, 'BITHAM_18_LIGHT_SUBSET': 52, 'ROBOTO_CONDENSED_21': 53,
    'ROBOTO_BOLD_SUBSET_49': 54, 'DROID_SERIF_28_BOLD': 55, 'LECO_20_BOLD_NUMBERS': 56,
    'LECO_26_BOLD_NUMBERS_AM_PM': 57, 'LECO_32_BOLD_NUMBERS': 58, 'LECO_36_BOLD_NUMBERS': 59,
    'LECO_38_BOLD_NUMBERS': 60, 'LECO_42_NUMBERS': 61, 'LECO_28_LIGHT_NUMBERS': 62,
}


# ------------------------------------------------------------------ the SDK --

def find_sdk():
    base = os.path.expanduser('~/.local/share/pebble-sdk/SDKs')
    for candidate in [os.path.join(base, 'current')] + sorted(glob.glob(os.path.join(base, '*')), reverse=True):
        path = os.path.join(candidate, 'sdk-core', 'pebble')
        if os.path.isdir(path):
            return os.path.realpath(path)
    sys.exit('No Pebble SDK found under ' + base)


_platforms = None


def platforms():
    """Platform name -> {defines, w, h, round, color}, read from the SDK's own table."""
    global _platforms
    if _platforms is None:
        spec = importlib.util.spec_from_file_location(
            'pebble_sdk_platform', os.path.join(SDK, 'common', 'tools', 'pebble_sdk_platform.py'))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        _platforms = {}
        for name, info in module.pebble_platforms.items():
            defines = info['DEFINES']
            size = {d.split('=')[0]: int(d.split('=')[1]) for d in defines if '=' in d}
            if not os.path.isdir(os.path.join(SDK, name, 'include')):
                continue
            _platforms[name] = {
                'defines': defines,
                'w': size.get('PBL_DISPLAY_WIDTH', 144),
                'h': size.get('PBL_DISPLAY_HEIGHT', 168),
                'round': 'PBL_ROUND' in defines,
                'color': 'PBL_COLOR' in defines,
            }
    return _platforms


# -------------------------------------------------------------------- fonts --

_system_pack = None
_system_pack_lock = threading.Lock()


def system_font(name):
    """Glyphs of a system font, lifted from the emulator's firmware image."""
    global _system_pack
    if name not in SYSTEM_FONTS:
        return None
    with _system_pack_lock:
        if _system_pack is None:
            data = bz2.open(os.path.join(SDK, 'basalt', 'qemu', 'qemu_spi_flash.bin.bz2')).read()
            base = next(o for o in range(0, len(data), 4096) if data[o:o + 4096].count(b'\xff') != 4096)
            count = struct.unpack_from('<I', data, base)[0]
            content = base + 12 + 512 * 16   # the table has room for 512 entries
            entries = {}
            for i in range(count):
                fid, off, length, _ = struct.unpack_from('<IIII', data, base + 12 + i * 16)
                entries[fid] = data[content + off:content + off + length]
            _system_pack = entries
    blob = _system_pack.get(SYSTEM_FONTS[name])
    if not blob:
        return None
    version, height, _, _, hash_size, cp_bytes = struct.unpack_from('<BBHHBB', blob, 0)
    if version != 3 or hash_size != 255:
        return None
    info_size, features = struct.unpack_from('<BB', blob, 8)
    if features & 2:   # compressed glyphs: not handled
        return None
    off_bytes = 2 if features & 1 else 4
    table = [struct.unpack_from('<BBH', blob, info_size + i * 4) for i in range(hash_size)]
    offsets = info_size + hash_size * 4
    entry = cp_bytes + off_bytes
    glyph_table = offsets + sum(count for _, count, _ in table) * entry
    glyphs = []
    for _, count, off in table:
        for i in range(count):
            p = offsets + off + i * entry
            cp = int.from_bytes(blob[p:p + cp_bytes], 'little')
            g = glyph_table + int.from_bytes(blob[p + cp_bytes:p + entry], 'little')
            w, h, left, top, adv = struct.unpack_from('<BBbbb', blob, g)
            if cp > 0x2FF:
                continue
            glyphs.append((cp, w, h, left, top, adv, blob[g + 5:g + 5 + (w * h + 7) // 8]))
    return {'height': height, 'glyphs': glyphs}


def ttf_font(path, size, regex, tracking, legacy):
    """Rasterises a TrueType font the way the SDK's fontgen does: FreeType at the given pixel
    height, one bit per pixel, baseline `size` pixels below the top of the line."""
    from PIL import ImageFont
    font = ImageFont.truetype(path, size, layout_engine=ImageFont.Layout.BASIC)
    mode = 'L' if legacy else '1'
    pattern = re.compile(regex) if regex else None
    glyphs = []
    for cp in range(32, 0x250):
        ch = chr(cp)
        if 127 <= cp < 160:
            continue
        if pattern and not pattern.fullmatch(ch):
            continue
        mask, (left, top) = font.getmask2(ch, mode=mode, anchor='ls')
        w, h = mask.size
        bits = bytearray((w * h + 7) // 8)
        for i in range(w * h):
            if mask[i] > 127:
                bits[i // 8] |= 1 << (i % 8)
        adv = int(font.getlength(ch, mode=mode)) + tracking
        glyphs.append((cp, w, h, left, size + top, adv, bytes(bits)))
    return {'height': size, 'glyphs': glyphs}


def font_c(index, font, key, res_id):
    out = []
    rows = []
    for n, (cp, w, h, left, top, adv, bits) in enumerate(font['glyphs']):
        name = 'f%d_%d' % (index, n)
        out.append('static const uint8_t %s[] = {%s};' % (name, ','.join(map(str, bits)) or '0'))
        clamp = lambda v: max(-128, min(127, v))
        rows.append('{%d,%d,%d,%d,%d,%d,%s}' % (cp, w, h, clamp(left), clamp(top), clamp(adv), name))
    out.append('static const ShimGlyph f%d[] = {%s};' % (index, ',\n'.join(rows) or '{0}'))
    entry = '{%s, %d, %d, %d, f%d}' % (json.dumps(key) if key else 'NULL', res_id, font['height'],
                                      len(font['glyphs']), index)
    return '\n'.join(out), entry


# ----------------------------------------------------------------- projects --

def load_package(project_dir):
    with open(os.path.join(project_dir, 'package.json')) as f:
        return json.load(f)


def sources(project_dir):
    return sorted(glob.glob(os.path.join(project_dir, 'src', 'c', '**', '*.c'), recursive=True))


def message_keys(package):
    keys, n = {}, 10000
    for key in package['pebble'].get('messageKeys', []):
        match = re.fullmatch(r'(\w+)\[(\d+)\]', key)
        if match:
            keys[match.group(1)] = n
            n += int(match.group(2))
        else:
            keys[key] = n
            n += 1
    return keys


def clay_config(project_dir):
    for name in ('config.js', 'config.json', 'clay-config.js'):
        path = os.path.join(project_dir, 'src', 'pkjs', name)
        if os.path.exists(path):
            try:
                out = subprocess.run(
                    ['node', '-e', 'console.log(JSON.stringify(require(process.argv[1])))', path],
                    capture_output=True, text=True, timeout=10)
                if out.returncode == 0:
                    return json.loads(out.stdout)
            except Exception:
                pass
    return []


def list_projects():
    found = []
    for path in sorted(glob.glob(os.path.join(ROOT, '*', 'package.json'))):
        project_dir = os.path.dirname(path)
        try:
            package = load_package(project_dir)
        except Exception:
            continue
        pebble = package.get('pebble')
        if not pebble or not sources(project_dir):
            continue
        known = platforms()
        found.append({
            'id': os.path.basename(project_dir),
            'name': pebble.get('displayName') or package.get('name'),
            'platforms': [{'name': p, **{k: known[p][k] for k in ('w', 'h', 'round', 'color')}}
                          for p in pebble.get('targetPlatforms', list(known)) if p in known],
            'keys': message_keys(package),
            'clay': clay_config(project_dir),
        })
    return found


def watched_stamp(project_dir):
    """Changes whenever a file that affects the build is saved."""
    stamp = []
    paths = [os.path.join(project_dir, 'package.json')]
    for sub in ('src/c', 'resources'):
        for base, _, files in os.walk(os.path.join(project_dir, sub)):
            paths += [os.path.join(base, f) for f in files if not f.endswith(('~', '.swp', '.swx'))]
    for path in paths:
        try:
            stamp.append((path, os.stat(path).st_mtime_ns))
        except OSError:
            pass
    return tuple(sorted(stamp))


def build(project_id, platform):
    """Compiles one watchface for one platform. Returns (binary or None, compiler output)."""
    project_dir = os.path.join(ROOT, project_id)
    out_dir = os.path.join(CACHE, project_id, platform)
    os.makedirs(os.path.join(out_dir, 'src'), exist_ok=True)
    try:
        package = load_package(project_dir)
    except Exception as e:
        return None, 'package.json: %s' % e
    pebble = package['pebble']
    log = []

    keys = message_keys(package)
    with open(os.path.join(out_dir, 'message_keys.auto.h'), 'w') as f:
        f.write('#pragma once\n#include <stdint.h>\n')
        f.writelines('extern uint32_t MESSAGE_KEY_%s;\n' % k for k in keys)

    gen = ['#include <stddef.h>', '#include "shim.h"']
    gen += ['uint32_t MESSAGE_KEY_%s = %d;' % (k, v) for k, v in keys.items()]

    # Resources are numbered in the order they are listed, skipping other platforms' ones.
    ids, entries, res_id = [], [], 0
    media = [m for m in pebble.get('resources', {}).get('media', [])
             if not m.get('targetPlatforms') or platform in m['targetPlatforms']]
    for m in media:
        res_id += 1
        ids.append('#define RESOURCE_ID_%s %d' % (m['name'], res_id))
        if m.get('type') != 'font':
            continue
        size = re.search(r'(\d+)(?!.*\d)', m['name'])
        if not size:
            log.append('font %s: no size in its name' % m['name'])
            continue
        try:
            font = ttf_font(os.path.join(project_dir, 'resources', m['file']), int(size.group(1)),
                            m.get('characterRegex'), int(m.get('trackingAdjust', 0)),
                            str(m.get('compatibility', '')) == '2.7')
        except Exception as e:
            log.append('font %s: %s' % (m['name'], e))
            continue
        code, entry = font_c(len(entries), font, None, res_id)
        gen.append(code)
        entries.append(entry)
    with open(os.path.join(out_dir, 'src', 'resource_ids.auto.h'), 'w') as f:
        f.write('#pragma once\n#define DEFAULT_MENU_ICON 0\n' + '\n'.join(ids) + '\n')

    srcs = sources(project_dir)
    used = set()
    for path in srcs:
        with open(path, errors='replace') as f:
            used |= set(re.findall(r'FONT_KEY_(\w+)', f.read()))
    for name in sorted(used):
        try:
            font = system_font(name)
        except Exception as e:
            font = None
            log.append('system font %s: %s' % (name, e))
        if not font:
            log.append('system font %s is not available in the preview' % name)
            continue
        code, entry = font_c(len(entries), font, 'RESOURCE_ID_' + name, 0)
        gen.append(code)
        entries.append(entry)
    gen.append('const ShimFont shim_fonts[] = {%s};' % (',\n'.join(entries) or '{0}'))
    gen.append('const int shim_font_count = %d;' % len(entries))
    gen_c = os.path.join(out_dir, 'gen.c')
    with open(gen_c, 'w') as f:
        f.write('\n'.join(gen) + '\n')

    binary = os.path.join(out_dir, 'app')
    cmd = ['gcc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wno-unused', '-Wno-return-type', '-fdiagnostics-color=never',
           '-Dmain=app_main']
    cmd += ['-D' + d for d in platforms()[platform]['defines']]
    cmd += ['-I', SHIM, '-I', os.path.join(SDK, platform, 'include'), '-I', out_dir,
            '-I', os.path.join(project_dir, 'src', 'c')]
    cmd += srcs + [os.path.join(SHIM, 'shim.c'), gen_c, '-lm', '-o', binary + '.new']
    result = subprocess.run(cmd, capture_output=True, text=True)
    output = (result.stdout + result.stderr).replace(project_dir + '/', '')
    # the stand-in's own warnings are not the watchface author's problem
    if result.returncode == 0:
        output = '\n'.join(l for l in output.splitlines() if 'shim' not in l and 'gen.c' not in l)
        os.replace(binary + '.new', binary)
    if 'undefined reference' in output:
        output += '\n\nThe preview does not implement the Pebble functions named above yet.'
    log.append(output.strip())
    return (binary if result.returncode == 0 else None), '\n'.join(l for l in log if l)


# ----------------------------------------------------------------- sessions --

state_lock = threading.Lock()
state = {}      # project -> {'cmds': {name: line}, 'msg': {key: value}}
sessions = {}   # project -> set of live Session


def project_state(project):
    return state.setdefault(project, {'cmds': {}, 'msg': {}})


def msg_line(msg):
    return 'msg ' + ' '.join('%s=%s' % (k, v) for k, v in msg.items())


class Session:
    """One open preview page: a running copy of the watchface for each platform shown."""

    def __init__(self, project, names):
        self.project = project
        self.names = names
        self.out = queue.Queue()
        self.procs = [None] * len(names)
        self.alive = True
        self.lock = threading.Lock()
        with state_lock:
            sessions.setdefault(project, set()).add(self)
        threading.Thread(target=self.watch, daemon=True).start()

    def status(self, index, **info):
        self.out.put((b'S', index, json.dumps(info).encode()))

    def start(self, index):
        name = self.names[index]
        self.status(index, state='building')
        binary, log = build(self.project, name)
        if not self.alive:
            return
        with self.lock:
            old = self.procs[index]
            self.procs[index] = None
        if old:
            old.kill()
        if not binary:
            self.status(index, state='error', log=log)
            return
        proc = subprocess.Popen([binary], stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        with state_lock:
            st = project_state(self.project)
            lines = list(st['cmds'].values()) + ['go']
            if st['msg']:
                lines.append(msg_line(st['msg']))
        try:
            proc.stdin.write(('\n'.join(lines) + '\n').encode())
        except OSError:
            pass
        with self.lock:
            self.procs[index] = proc
        self.status(index, state='running', log=log)
        threading.Thread(target=self.read, args=(index, proc), daemon=True).start()

    def read(self, index, proc):
        def exactly(n):
            buf = b''
            while len(buf) < n:
                chunk = proc.stdout.read(n - len(buf))
                if not chunk:
                    return None
                buf += chunk
            return buf
        while True:
            head = exactly(5)
            if not head:
                break
            body = exactly(int.from_bytes(head[1:], 'little'))
            if body is None:
                break
            self.out.put((head[:1], index, body))
        code = proc.wait()
        with self.lock:
            current = self.procs[index] is proc
        if current and self.alive and code not in (0, -9):
            self.status(index, state='error', log='The watchface crashed (exit code %d).' % code)

    def start_all(self):
        threads = [threading.Thread(target=self.start, args=(i,), daemon=True) for i in range(len(self.names))]
        for t in threads:
            t.start()
        for t in threads:
            t.join()

    def watch(self):
        project_dir = os.path.join(ROOT, self.project)
        stamp = watched_stamp(project_dir)
        self.start_all()
        while self.alive:
            time.sleep(0.3)
            new = watched_stamp(project_dir)
            if new != stamp:
                time.sleep(0.1)   # let the editor finish writing
                stamp = watched_stamp(project_dir)
                self.start_all()

    def send(self, line):
        with self.lock:
            procs = [p for p in self.procs if p]
        for proc in procs:
            try:
                proc.stdin.write((line + '\n').encode())
            except OSError:
                pass

    def close(self):
        self.alive = False
        with state_lock:
            sessions.get(self.project, set()).discard(self)
        with self.lock:
            procs, self.procs = self.procs, [None] * len(self.names)
        for proc in procs:
            if proc:
                proc.kill()


# --------------------------------------------------------------------- http --

class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def reply(self, body, kind='application/json', code=200):
        if not isinstance(body, bytes):
            body = json.dumps(body).encode()
        self.send_response(code)
        self.send_header('Content-Type', kind)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urlparse(self.path)
        query = parse_qs(url.query)
        if url.path == '/':
            with open(os.path.join(HERE, 'page.html'), 'rb') as f:
                self.reply(f.read(), 'text/html; charset=utf-8')
        elif url.path == '/api/projects':
            self.reply(list_projects())
        elif url.path == '/api/stream':
            self.stream(query.get('project', [''])[0], query.get('platforms', [''])[0].split(','))
        else:
            self.reply({'error': 'not found'}, code=404)

    def stream(self, project, names):
        names = [n for n in names if n in platforms()]
        if not re.fullmatch(r'[\w.\- ]+', project) or not os.path.isdir(os.path.join(ROOT, project)) or not names:
            return self.reply({'error': 'unknown project'}, code=404)
        self.send_response(200)
        self.send_header('Content-Type', 'application/octet-stream')
        self.send_header('Cache-Control', 'no-store')
        self.send_header('Connection', 'close')
        self.end_headers()
        self.close_connection = True
        session = Session(project, names)
        try:
            while True:
                try:
                    kind, index, body = session.out.get(timeout=5)
                except queue.Empty:
                    kind, index, body = b'P', 0, b''   # keep-alive, and notices a closed tab
                self.wfile.write(kind + bytes([index]) + len(body).to_bytes(4, 'little') + body)
                self.wfile.flush()
        except OSError:
            pass
        finally:
            session.close()

    def do_POST(self):
        url = urlparse(self.path)
        length = int(self.headers.get('Content-Length') or 0)
        try:
            body = json.loads(self.rfile.read(length) or b'{}')
        except ValueError:
            return self.reply({'error': 'bad json'}, code=400)
        project = body.get('project', '')
        with state_lock:
            live = list(sessions.get(project, ()))
        if url.path == '/api/cmd':
            lines = []
            with state_lock:
                st = project_state(project)
                for line in body.get('cmds', []):
                    line = str(line).replace('\n', ' ')
                    name = line.split(' ')[0]
                    if name in STATEFUL:
                        st['cmds'][name] = line
                    elif name != 'tick':
                        continue
                    lines.append(line)
                if isinstance(body.get('msg'), dict):
                    st['msg'] = {str(int(k)): int(v) for k, v in body['msg'].items()}
                    if st['msg']:
                        lines.append(msg_line(st['msg']))
            for session in live:
                for line in lines:
                    session.send(line)
            self.reply({'ok': True})
        elif url.path == '/api/relaunch':
            for session in live:
                threading.Thread(target=session.start_all, daemon=True).start()
            self.reply({'ok': True})
        else:
            self.reply({'error': 'not found'}, code=404)


def main():
    global SDK, ROOT
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--root', default=os.path.dirname(HERE), help='folder holding the watchface projects')
    parser.add_argument('--port', type=int, default=8137)
    args = parser.parse_args()
    SDK = find_sdk()
    ROOT = os.path.abspath(os.path.expanduser(args.root))
    server = ThreadingHTTPServer(('127.0.0.1', args.port), Handler)
    server.daemon_threads = True
    print('Pebble preview: http://localhost:%d  (watchfaces in %s)' % (args.port, ROOT))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
