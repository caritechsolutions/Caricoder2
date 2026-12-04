#!/usr/bin/env python3
"""cariedge tests. A real caripack records a generated stream; a stand-in middleware
answers the edges' reports; one edge sits beside the packager and a second fetches
from the first. ffmpeg is the test instrument (never part of the product)."""
import base64, hashlib, hmac, http.client, http.server, json, os, shutil, signal, socket, ssl, subprocess, sys, tempfile, threading, time, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PACK = os.path.join(ROOT, '..', 'caripack', 'caripack')
BINARIES = [os.path.join(ROOT, 'cariedge-asan'), os.path.join(ROOT, 'cariedge')]
WORK = tempfile.mkdtemp(prefix='cariedge-test-')
P_PORT, P_ADMIN, UDP, MW, E1, E2, VOD, VODS = 18660, 18661, 15020, 18665, 18670, 18680, 18690, 18692
KEY = bytes(range(32))
failures = []
NOVERIFY = ssl.create_default_context(); NOVERIFY.check_hostname = False; NOVERIFY.verify_mode = ssl.CERT_NONE

def sh(cmd, **kw): return subprocess.run(cmd, capture_output=True, text=True, **kw)
def check(cond, msg):
    if not cond: raise AssertionError(msg if isinstance(msg, str) else repr(msg))

def b64(b): return base64.urlsafe_b64encode(b).rstrip(b'=').decode()
def token(scope='test', uid=7, cc='BB', life=600, key=KEY, kid='k1', iat=None):
    now = int(time.time()) if iat is None else iat
    msg = f'{kid}.{now}.{now + life}.{uid}.{cc}.{scope}.{b64(os.urandom(9))}'
    return msg + '.' + b64(hmac.new(key, msg.encode(), hashlib.sha256).digest())

def get(port, path, headers=None, method='GET', body=None):
    c = http.client.HTTPSConnection('127.0.0.1', port, context=NOVERIFY, timeout=15)
    c.request(method, path, body=body, headers=headers or {})
    r = c.getresponse(); d = r.read(); c.close()
    return r.status, d, dict(r.getheaders())
def plain(port, path, headers=None, method='GET', body=None):
    c = http.client.HTTPConnection('127.0.0.1', port, timeout=15)
    c.request(method, path, body=body, headers=headers or {})
    r = c.getresponse(); d = r.read(); c.close()
    return r.status, d

# ---------------------------------------------------------------- the stand-in middleware
class Middleware:
    def __init__(self):
        self.reports = {}; self.revoked = []; self.cert = None; self.bad_auth = 0
        mw = self
        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass
            def do_POST(self):
                body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
                auth = self.headers.get('Authorization', '')
                eid = auth[7:].split(':')[0] if auth.startswith('Bearer ') else ''
                if self.path != '/api/v1/edge/report' or auth != f'Bearer {eid}:secret-{eid}':
                    mw.bad_auth += 1
                    self.send_response(401); self.end_headers(); return
                rep = json.loads(body)
                mw.reports[eid] = rep
                out = {'ok': True, 'interval': 2, 'keys': [{'kid': 'k1', 'key': KEY.hex()}], 'revoked': mw.revoked,
                       'parent': f'https://127.0.0.1:{E1}' if eid == '2' else '', 'children': [f'https://127.0.0.1:{E2}'] if eid == '1' else [],
                       'vod': [{'id': 1, 'url': f'http://127.0.0.1:{VOD}/'}, {'id': 9, 'url': 'ftp://nonsense'},
                               {'id': 2, 'url': f'https://127.0.0.1:{VODS}'}, {'id': 3, 'url': f'https://localhost:{VODS}'}]}
                if mw.cert and rep.get('cert_sha') != mw.cert['sha']: out['cert'] = mw.cert
                data = json.dumps(out).encode()
                self.send_response(200); self.send_header('Content-Type', 'application/json')
                self.send_header('Transfer-Encoding', 'chunked'); self.end_headers()      # as PHP behind nginx answers
                self.wfile.write(b'%x\r\n' % len(data) + data + b'\r\n0\r\n\r\n')
        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', MW), H)
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
    def stop(self): self.srv.shutdown(); self.srv.server_close()

# ---------------------------------------------------------------- a stand-in VOD server
class VodServer:
    """Three titles laid out as the VOD server lays them out: one folder each, HLS with .ts
    segments. movie-4's key is named by an address on the VOD server, movie-5's by one on
    the middleware (and under another name), movie-6 has no key."""
    def __init__(self):
        self.hits = {}
        self.files = {}
        self.keys = {'movie-4': bytes(range(16)), 'feature-five': bytes(range(16, 32))}
        for title, keyline in (('movie-4', '#EXT-X-KEY:METHOD=AES-128,URI="/api/drm/key/movie-4",IV=0x000102030405060708090a0b0c0d0e0f\n'),
                               ('movie-5', '#EXT-X-KEY:METHOD=AES-128,URI="https://mw.example.com/api/v1/drm/key/feature-five?server_id=1",IV=0x0f0e0d0c0b0a09080706050403020100\n'),
                               ('movie-6', '')):
            self.files[f'/content/{title}/master.m3u8'] = (b'#EXTM3U\n#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="subs",NAME="eng",DEFAULT=YES,AUTOSELECT=YES,LANGUAGE="eng",URI="sub_0_eng.vtt"\n'
                                                            b'#EXT-X-STREAM-INF:BANDWIDTH=2800000,RESOLUTION=1280x720,SUBTITLES="subs"\nstream_720p.m3u8\n')
            self.files[f'/content/{title}/stream_720p.m3u8'] = ('#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:6\n#EXT-X-PLAYLIST-TYPE:VOD\n' + keyline +
                                                                 ''.join(f'#EXTINF:6.0,\nstream_720p_{i:04d}.ts\n' for i in range(3)) + '#EXT-X-ENDLIST\n').encode()
            for i in range(3): self.files[f'/content/{title}/stream_720p_{i:04d}.ts'] = hashlib.sha256(f'{title}{i}'.encode()).digest() * (3000 + i)
            self.files[f'/content/{title}/sub_0_eng.vtt'] = b'WEBVTT\n\n00:00.000 --> 00:02.000\nHello\n'
            self.files[f'/content/{title}/thumbnails/sprite.jpg'] = b'jpeg'
        vod = self
        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass
            def do_GET(self):
                vod.hits[self.path] = vod.hits.get(self.path, 0) + 1
                d = vod.files.get(self.path)
                if d is None and self.path.startswith('/api/drm/key/'): d = vod.keys.get(self.path[13:])
                if d is None: self.send_response(404); self.send_header('Content-Length', '0'); self.end_headers(); return
                self.send_response(200); self.send_header('Content-Length', str(len(d))); self.end_headers(); self.wfile.write(d)
        self.srv = http.server.ThreadingHTTPServer(('127.0.0.1', VOD), H)
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        # the same titles over HTTPS with a certificate nobody signed, as a VOD server on the local network has
        ck, cc = os.path.join(WORK, 'vod-key.pem'), os.path.join(WORK, 'vod-cert.pem')
        sh(['openssl', 'req', '-x509', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:P-256', '-nodes', '-keyout', ck, '-out', cc, '-days', '2', '-subj', '/CN=vod.test.example'])
        self.tls = http.server.ThreadingHTTPServer(('127.0.0.1', VODS), H)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(cc, ck)
        self.tls.socket = ctx.wrap_socket(self.tls.socket, server_side=True)
        threading.Thread(target=self.tls.serve_forever, daemon=True).start()
    def stop(self):
        for s in (self.srv, self.tls): s.shutdown(); s.server_close()

def t_vod(vod, d1, d2):
    """Films and episodes through the edges."""
    vod.hits.clear()
    t4 = token(scope='vod1_movie-4', uid=41, cc='TT')
    base = f'/t/{t4}/vod1_movie-4'
    st, got, hdr = get(E1, base + '/master.m3u8')
    check(st == 200 and got == vod.files['/content/movie-4/master.m3u8'], f'a film\'s master playlist through the edge: {st}')
    st, got, hdr = get(E1, base + '/stream_720p.m3u8')
    text = got.decode()
    check(st == 200 and '#EXT-X-KEY:METHOD=AES-128,URI="k/movie-4.key",IV=0x000102030405060708090a0b0c0d0e0f' in text, f'the key address was not rewritten: {text!r}')
    check('/api/drm/key' not in text and text.count('.ts') == 3 and text.endswith('#EXT-X-ENDLIST\n'), 'the rest of the playlist must be untouched')
    check('max-age=60' in hdr['Cache-Control'], f"a film's playlist is reusable for a minute: {hdr['Cache-Control']}")
    # segments: what the VOD server has, stored once, never fetched twice
    seg = vod.files['/content/movie-4/stream_720p_0001.ts']
    st, got, hdr = get(E1, base + '/stream_720p_0001.ts')
    check(st == 200 and got == seg and hdr['Content-Type'] == 'video/mp2t' and 'immutable' in hdr['Cache-Control'], f'a segment through the edge: {st}')
    check(os.path.getsize(os.path.join(d1, 'vod1_movie-4', 'stream_720p_0001.ts')) == len(seg), 'the segment was not stored')
    check(get(E1, f"/t/{token(scope='vod1_movie-4', uid=42)}/vod1_movie-4/stream_720p_0001.ts")[1] == seg and vod.hits['/content/movie-4/stream_720p_0001.ts'] == 1, 'a stored segment was fetched again')
    st, got, hdr = get(E1, base + '/sub_0_eng.vtt')
    check(st == 200 and got.startswith(b'WEBVTT') and hdr['Content-Type'].startswith('text/vtt'), 'subtitles through the edge')
    # the key: through the edge, under the token, never on disk
    st, got, hdr = get(E1, base + '/k/movie-4.key')
    check(st == 200 and got == vod.keys['movie-4'] and 'no-store' in hdr['Cache-Control'], f'the key through the edge: {st}')
    check(not os.path.exists(os.path.join(d1, 'vod1_movie-4', 'k')), 'a key was written to disk')
    # the second edge fetches from the first, not from the VOD server
    st, got, _ = get(E2, base + '/stream_720p_0001.ts')
    check(st == 200 and got == seg and vod.hits['/content/movie-4/stream_720p_0001.ts'] == 1, 'the second edge did not use the first edge\'s copy')
    check(os.path.exists(os.path.join(d2, 'vod1_movie-4', 'stream_720p_0001.ts')), 'the second edge did not store the segment')
    check('URI="k/movie-4.key"' in get(E2, base + '/stream_720p.m3u8')[1].decode() and get(E2, base + '/k/movie-4.key')[1] == vod.keys['movie-4'], 'playlist and key through the second edge')
    # a token is for one title, and only for what a title is made of
    for path, why in ((f'/t/{t4}/vod1_movie-5/master.m3u8', 'another title'), (f'/t/{t4}/test/live/master.m3u8', 'a channel'),
                      (f"/t/{token()}/vod1_movie-4/master.m3u8", 'a channel token on a film'), (f"/t/{token(scope='vod1_movie-4', life=-5)}/vod1_movie-4/master.m3u8", 'expired')):
        st = get(E1, path)[0]
        check(st == 403, f'{why}: expected 403, got {st}')
    for path in ('/thumbnails/sprite.jpg', '/k/feature-five.key', '/k/movie-5.key', '/stream_720p_0001.mp4', '/c/v0/1/2.m4s', '/live/master.m3u8', '/k/../x.key'):
        st = get(E1, base + path)[0]
        check(st == 404, f'{path}: expected 404, got {st}')
    check(get(E1, f"/t/{token(scope='vod7_movie-4')}/vod7_movie-4/master.m3u8")[0] in (502, 503), 'a VOD server the middleware has not named')
    # certificates (the first edge checks them): a VOD server named by a local address has none to check; one named by a host name must have a good one
    check(get(E1, f"/t/{token(scope='vod2_movie-6')}/vod2_movie-6/master.m3u8")[0] == 200, 'HTTPS to a VOD server named by its local address')
    check(get(E1, f"/t/{token(scope='vod3_movie-6')}/vod3_movie-6/master.m3u8")[0] == 502, 'HTTPS to a VOD server named by a host name with a certificate nobody signed must be refused')
    check(get(E1, f"/t/{token(scope='vod1_nothing')}/vod1_nothing/master.m3u8")[0] == 404, 'a title the VOD server does not have')
    # a key named by an address on the middleware, under another name than the folder
    t5 = token(scope='vod1_movie-5', uid=43)
    b5 = f'/t/{t5}/vod1_movie-5'
    check(get(E2, b5 + '/k/feature-five.key')[0] == 404, 'a key is given only once a playlist of the title has named it')
    text = get(E2, b5 + '/stream_720p.m3u8')[1].decode()
    check('URI="k/feature-five.key",IV=0x0f0e0d0c0b0a09080706050403020100' in text and 'mw.example.com' not in text, f'a middleware key address was not rewritten: {text!r}')
    check(get(E2, b5 + '/k/feature-five.key')[1] == vod.keys['feature-five'] and get(E1, b5 + '/k/feature-five.key')[1] == vod.keys['feature-five'], 'the key named by the playlist')
    # a title with no key is left as it is
    t6 = token(scope='vod1_movie-6', uid=44)
    check(get(E1, f'/t/{t6}/vod1_movie-6/stream_720p.m3u8')[1] == vod.files['/content/movie-6/stream_720p.m3u8'], 'a playlist with no key must pass unchanged')
    # viewers of films are counted like any others
    time.sleep(2.5)
    check(status(E1)['channels'].get('vod1_movie-4', 0) >= 1 and len(status(E1)['vod']) == 3, f"films in the status: {status(E1)['channels']} {status(E1)['vod']}")
    # films outlive the timeshift window (2 hours here); live chunks do not. Watching a film again counts as use.
    film = os.path.join(d1, 'vod1_movie-4', 'stream_720p_0001.ts')
    live = next(os.path.join(d, f) for d, _, fs in os.walk(os.path.join(d1, 'test')) for f in fs if f.endswith('.m4s'))
    long_ago = time.time() - 3 * 3600
    os.utime(film, (long_ago, long_ago)); os.utime(live, (long_ago, long_ago))
    time.sleep(3)
    check(os.path.exists(film) and not os.path.exists(live), 'after the timeshift window: the film stays, the live chunk goes')
    get(E1, base + '/stream_720p_0001.ts')
    check(time.time() - os.path.getmtime(film) < 60, 'watching a stored segment did not mark it as used')

class Proc:
    def __init__(self, cmd, log):
        self.log = open(os.path.join(WORK, log), 'a')
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:abort_on_error=1')
        self.p = subprocess.Popen(cmd, stdout=self.log, stderr=self.log, env=env)
    def stop(self, expect=0):
        self.p.send_signal(signal.SIGTERM)
        try: rc = self.p.wait(timeout=15)
        except subprocess.TimeoutExpired: self.p.kill(); rc = -9
        check(rc == expect, f'{self.log.name}: exited with {rc}')

def edge(binary, n, port, extra=''):
    d = os.path.join(WORK, f'cache{n}')
    conf = os.path.join(WORK, f'edge{n}.conf')
    open(conf, 'w').write(f'name edge{n}\nport {port}\nbind 127.0.0.1\ncache_dir {d}\ncache_gb 1\nkeep_hours 2\n'
                          f'middleware http://127.0.0.1:{MW}\nedge_id {n}\nedge_secret secret-{n}\nverify no\n'
                          f'cert {WORK}/e{n}-cert.pem\nkey {WORK}/e{n}-key.pem\n{extra}')
    p = Proc([binary, 'serve', '--config', conf], f'edge{n}.log')
    for _ in range(100):
        try:
            if json.loads(plain(port + 1, '/status')[1])['keys']: break
        except Exception: pass
        time.sleep(0.1)
    return p, d

def status(port): return json.loads(plain(port + 1, '/status')[1])

def make_source():
    path = os.path.join(WORK, 'src.ts')
    if os.path.exists(path): return path
    r = sh(['ffmpeg', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=25', '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000',
            '-t', '32', '-filter_complex', '[0:v]split=2[a][b];[b]scale=320:180[b2]', '-map', '[a]', '-map', '[b2]', '-map', '1:a',
            '-c:v', 'libx264', '-preset', 'veryfast', '-sc_threshold', '0', '-bf', '2', '-g', '50', '-keyint_min', '50', '-b:v:0', '900k', '-b:v:1', '300k',
            '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-b:a', '64k', '-ac', '2', '-program', 'program_num=1:st=0:st=2', '-program', 'program_num=2:st=1:st=2',
            '-f', 'mpegts', path])
    assert r.returncode == 0, r.stderr
    return path

def record():
    """A packager with about 28 seconds recorded; returns (process, index rows)."""
    shutil.rmtree(os.path.join(WORK, 'rec'), ignore_errors=True)
    conf = os.path.join(WORK, 'pack.conf')
    open(conf, 'w').write(f'dir {WORK}/rec\nport {P_PORT}\nbind 127.0.0.1\nchannel test udp://127.0.0.1:{UDP} hours=1\nchannel other udp://127.0.0.1:{UDP + 1} hours=1\nannounce http://127.0.0.1:{E1 + 1}\n')
    p = Proc([PACK, 'serve', '--config', conf], 'pack.log')
    time.sleep(0.5)
    sh(['ffmpeg', '-v', 'error', '-re', '-i', make_source(), '-map', '0', '-c', 'copy', '-f', 'mpegts', f'udp://127.0.0.1:{UDP}?pkt_size=1316'], timeout=90)
    time.sleep(1.5)
    rows = [[int(x) for x in l.split()] for l in open(os.path.join(WORK, 'rec', 'test', 'index.txt')) if l.strip()]
    assert len(rows) >= 6, rows
    return p, rows

def chunk_path(row, track='v0'): return f'c/{track}/{row[1] // 3600000}/{row[0]}.m4s'

# ---------------------------------------------------------------- the test
def t_all(binary, pack, rows, mw, vod):
    for n in (1, 2):
        shutil.rmtree(os.path.join(WORK, f'cache{n}'), ignore_errors=True)
        for f in (f'e{n}-cert.pem', f'e{n}-key.pem'):
            if os.path.exists(os.path.join(WORK, f)): os.remove(os.path.join(WORK, f))
    mw.reports.clear(); mw.revoked = []; mw.cert = None
    e1, d1 = edge(binary, 1, E1, f'origin http://127.0.0.1:{P_PORT}\nsweep_seconds 2\nverify yes\n')
    e2, d2 = edge(binary, 2, E2)
    try:
        s, e = rows[1][1] // 1000, (rows[4][1] + rows[4][2]) // 1000
        t = token()
        # --- tokens
        check(get(E1, f'/t/{t}/test/live/master.m3u8')[0] == 200, 'a valid token was refused')
        for bad, why in ((token(key=b'x' * 32), 'wrong key'), (token(life=-5), 'expired'), (token(scope='other'), 'another channel'),
                         (token(kid='zz'), 'unknown key'), (t[:-3] + 'AAA', 'tampered'), ('nonsense', 'nonsense'),
                         (token(iat=int(time.time()) + 4000), 'issued in the future')):
            st = get(E1, f'/t/{bad}/test/live/master.m3u8')[0]
            check(st == 403, f'{why}: expected 403, got {st}')
        check(get(E1, '/test/live/master.m3u8')[0] == 404 and get(E1, f'/t/{t}/test/../other/live/master.m3u8')[0] in (403, 404), 'no token, no stream')
        check(get(E1, '/health')[1] == b'ok\n' and get(E1, '/status')[0] == 404, 'the viewer port gives away nothing else')
        check(get(E1, f'/t/{t}/test/live/master.m3u8', method='OPTIONS')[0] == 204, 'CORS preflight')
        hd = get(E1, f'/t/{t}/test/live/master.m3u8')[2]
        check(hd.get('Access-Control-Allow-Origin') == '*', 'CORS header')

        # --- what is served is what the packager has
        orig = urllib.request.urlopen(f'http://127.0.0.1:{P_PORT}/test/{chunk_path(rows[2])}').read()
        before = status(E1)
        st, got, hdr = get(E1, f'/t/{t}/test/{chunk_path(rows[2])}')
        check(st == 200 and got == orig and 'immutable' in hdr['Cache-Control'], 'chunk through the edge differs')
        check(os.path.getsize(os.path.join(d1, 'test', chunk_path(rows[2]))) == len(orig), 'chunk not stored')
        get(E1, f'/t/{token(uid=8)}/test/{chunk_path(rows[2])}')
        after = status(E1)
        check(after['upstream_fetches'] == before['upstream_fetches'] + 1 and after['hits'] >= before['hits'] + 1, f'second viewer was not served from the cache: {before} {after}')
        key = get(E1, f'/t/{t}/test/k/{rows[1][4]}.key')
        check(key[0] == 200 and len(key[1]) == 16 and 'no-store' in key[2]['Cache-Control'], 'key')
        check(not any('key' in f for _, _, fs in os.walk(d1) for f in fs), 'a key was written to the cache on disk')
        check(get(E1, f'/t/{t}/test/c/v0/1/999999.m4s')[0] == 404, 'a chunk that does not exist')

        # --- many viewers, one fetch
        before = status(E1)['upstream_fetches']
        res = []
        ths = [threading.Thread(target=lambda: res.append(get(E1, f'/t/{token(uid=100 + i)}/test/{chunk_path(rows[3])}'))) for i in range(40)]
        [x.start() for x in ths]; [x.join() for x in ths]
        check(all(r[0] == 200 and len(r[1]) == len(res[0][1]) for r in res), 'not everyone got the chunk')
        check(status(E1)['upstream_fetches'] == before + 1, f"40 viewers caused {status(E1)['upstream_fetches'] - before} fetches")

        # --- several requests on one connection
        c = http.client.HTTPSConnection('127.0.0.1', E1, context=NOVERIFY, timeout=10)
        for i in range(5):
            c.request('GET', f'/t/{t}/test/live/v0.m3u8'); r = c.getresponse(); check(r.status == 200 and b'#EXTM3U' in r.read(), 'keep-alive')
        c.close()

        # --- a second edge fed by the first: a whole programme plays through it
        r = sh(['ffmpeg', '-v', 'error', '-i', f'https://127.0.0.1:{E2}/t/{token(uid=9, cc="TT")}/test/{s}-{e}/master.m3u8', '-map', '0:v:0', '-map', '0:a:0', '-f', 'null', '-'], timeout=120)
        check(r.returncode == 0 and not r.stderr.strip(), f'playback through the second edge: {r.stderr[:300]}')
        check(os.path.exists(os.path.join(d2, 'test', chunk_path(rows[2]))), 'the second edge did not keep what it served')
        time.sleep(2.5)
        rep = mw.reports.get('2')
        check(rep and rep['sessions'] >= 1 and rep['channels'].get('test', 0) >= 1 and rep['countries'].get('TT', 0) >= 1, f'report of the second edge: {rep}')
        check(mw.reports['1']['sessions'] >= 1 and 'XX' not in mw.reports['1']['countries'], f"edges are not counted as viewers: {mw.reports['1']}")
        check(mw.bad_auth == 0, 'an edge reported with the wrong credential')

        # --- announcements: fetched ahead of viewers, and passed down
        fresh = chunk_path(rows[5])
        check(not os.path.exists(os.path.join(d1, 'test', fresh)), 'test set-up: chunk already cached')
        get(E2, f'/t/{token(uid=9)}/test/live/v0.m3u8')            # the channel is being watched on both
        body = f'test {fresh}\ntest {chunk_path(rows[5], "a0")}\nother c/v0/1/1.m4s\nbad ../../etc/passwd\n'
        check(plain(E1 + 1, '/announce', method='POST', body=body)[0] == 200, 'announce')
        for _ in range(50):
            if os.path.exists(os.path.join(d2, 'test', fresh)): break
            time.sleep(0.1)
        check(os.path.exists(os.path.join(d1, 'test', fresh)) and os.path.exists(os.path.join(d2, 'test', fresh)), 'an announced chunk was not fetched ahead')
        check(not os.path.exists(os.path.join(d1, 'other')), 'a channel nobody watches was fetched ahead')
        check(status(E1)['prefetched'] >= 2 and status(E2)['prefetched'] >= 1, 'prefetch counters')
        before = status(E2)['upstream_fetches']
        check(get(E2, f'/t/{token(uid=9)}/test/{fresh}')[0] == 200 and status(E2)['upstream_fetches'] == before, 'the first viewer of an announced chunk still waited for upstream')
        check(get(E2, f'/t/{token()}/_announce', method='POST', body=body)[0] == 403, 'a viewer token must not announce')

        # --- films and episodes
        t_vod(vod, d1, d2)

        # --- one viewer moving between live and replay is still one viewer
        ta, tb, tc = token(uid=77, cc='JM'), token(uid=77, cc='JM'), token(uid=77, cc='JM')
        ua = {'User-Agent': 'player-a'}
        for t3 in (ta, tb, tc): check(get(E1, f'/t/{t3}/test/live/v0.m3u8', ua)[0] == 200, 'three addresses for one viewer')
        get(E1, f'/t/{ta}/test/live/v0.m3u8', ua)                   # a request that was already on its way
        time.sleep(2.5)
        check(mw.reports['1']['countries'].get('JM') == 1, f"one viewer with three addresses was counted as {mw.reports['1']['countries'].get('JM')}")
        for _ in range(9):                                          # two devices of the same kind really are two
            get(E1, f'/t/{tb}/test/live/v0.m3u8', ua); get(E1, f'/t/{tc}/test/live/v0.m3u8', ua); time.sleep(1)
        time.sleep(2.5)
        check(mw.reports['1']['countries'].get('JM') == 2, f"two devices on one account were counted as {mw.reports['1']['countries'].get('JM')}")
        get(E1, f'/t/{token(uid=77, cc="JM")}/test/live/v0.m3u8', {'User-Agent': 'player-b'})
        time.sleep(2.5)
        check(mw.reports['1']['countries'].get('JM') == 3, f"a different player on the account was not counted: {mw.reports['1']['countries'].get('JM')}")

        # --- the status port
        check(plain(E1 + 1, '/')[0] == 200 and b'<title>cariedge</title>' in plain(E1 + 1, '/')[1], 'status page')
        for h in ({'X-Forwarded-For': '1.2.3.4'}, {'Via': '1.1 x'}):
            check(plain(E1 + 1, '/status', h)[0] == 403 and plain(E1 + 1, '/announce', h, 'POST', body)[0] == 403, 'the status port answered through a proxy')

        # --- a viewer is cut off
        t2 = token(uid=55)
        check(get(E1, f'/t/{t2}/test/live/master.m3u8')[0] == 200, 'before cutting off')
        mw.revoked = [{'uid': 55, 'before': int(time.time()) + 1}]
        time.sleep(3)
        check(get(E1, f'/t/{t2}/test/live/master.m3u8')[0] == 403, 'a cancelled session still plays')
        check(get(E1, f'/t/{token(uid=56)}/test/live/master.m3u8')[0] == 200, 'cutting off one viewer cut off another')

        # --- a certificate arrives from the middleware
        check(status(E1)['cert_sha'] == 'self-signed', 'starts self-signed')
        ck, cc = os.path.join(WORK, 'mw-key.pem'), os.path.join(WORK, 'mw-cert.pem')
        sh(['openssl', 'req', '-x509', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:P-256', '-nodes', '-keyout', ck, '-out', cc, '-days', '2', '-subj', '/CN=edge.test.example'])
        chain = open(cc).read()
        mw.cert = {'sha': hashlib.sha256(chain.encode()).hexdigest(), 'fullchain': chain, 'privkey': open(ck).read()}
        time.sleep(3.5)
        check(status(E1)['cert_sha'] == mw.cert['sha'], 'the certificate was not installed')
        der = ssl.get_server_certificate(('127.0.0.1', E1))
        check(der.strip() == chain.strip(), 'the edge is not presenting the new certificate')
        check(oct(os.stat(os.path.join(WORK, 'e1-key.pem')).st_mode & 0o777) == '0o600', 'the key file is readable by others')
        check(get(E1, f'/t/{token()}/test/live/master.m3u8')[0] == 200, 'serving after the certificate change')

        # --- the real packager announces while it records: the edge has each chunk before anyone asks
        get(E1, f'/t/{token()}/test/live/v0.m3u8')
        pre = status(E1)['prefetched']
        sender = subprocess.Popen(['ffmpeg', '-v', 'error', '-re', '-t', '14', '-i', make_source(), '-map', '0', '-c', 'copy', '-f', 'mpegts', f'udp://127.0.0.1:{UDP}?pkt_size=1316'])
        sender.wait(timeout=60)
        time.sleep(1.5)
        newest = [[int(x) for x in l.split()] for l in open(os.path.join(WORK, 'rec', 'test', 'index.txt')) if l.strip()][-1]
        ps = json.loads(urllib.request.urlopen(f'http://127.0.0.1:{P_ADMIN}/status').read())
        check(ps['announce_targets'] == 1 and ps['announced'] >= 2, f"the packager announced {ps['announced']} time(s)")
        check(status(E1)['prefetched'] >= pre + 6 and os.path.exists(os.path.join(d1, 'test', chunk_path(newest))), 'chunks announced by the packager were not fetched ahead')
        before = status(E1)['upstream_fetches']
        check(get(E1, f'/t/{token()}/test/{chunk_path(newest)}')[0] == 200 and status(E1)['upstream_fetches'] == before, 'the newest chunk was not already in the cache')
    finally:
        e1.stop(); e2.stop()

    # --- the cache keeps to its size, oldest out first; and comes back after a restart
    held = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(d1) for f in fs)
    e1, d1 = edge(binary, 1, E1, f'origin http://127.0.0.1:{P_PORT}\nsweep_seconds 1\ncache_gb {held / 2e9:.9f}\n')
    try:
        time.sleep(2.5)
        left = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(d1) for f in fs)
        check(0 < left <= held / 2, f'cache of {held} bytes limited to {held // 2} holds {left}')
        check(abs(status(E1)['cache_bytes'] - left) < 1000, 'cache size reported wrongly')
        check(get(E1, f'/t/{token()}/test/{chunk_path(rows[2])}')[0] == 200, 'a chunk that was dropped can be fetched again')
    finally:
        e1.stop()

def main():
    binaries = [b for b in BINARIES if os.path.exists(b)]
    if not binaries or not os.path.exists(PACK):
        print('build first: make && make debug (and make in ../caripack)'); return 2
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import mkpage
    if open(os.path.join(ROOT, 'src', 'page.inc'), encoding='utf-8').read() != mkpage.make():
        print('FAIL  src/page.inc is stale: run tools/mkpage.py'); return 1
    mw = Middleware()
    vod = VodServer()
    pack, rows = record()
    try:
        for b in binaries:
            label = f'edge ({os.path.basename(b)})'
            try:
                t_all(b, pack, rows, mw, vod); print(f'PASS  {label}')
            except Exception as ex:
                print(f'FAIL  {label}: {ex}'); failures.append(label)
    finally:
        pack.stop(); mw.stop(); vod.stop()
    print(f'\n{len(failures)} failed' if failures else '\nall passed')
    if not failures: shutil.rmtree(WORK, ignore_errors=True)
    else: print('work kept in', WORK)
    return 1 if failures else 0

if __name__ == '__main__':
    sys.exit(main())
