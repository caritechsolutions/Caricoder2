#!/usr/bin/env python3
"""caripack tests. ffmpeg / ffprobe are the test instruments (never part of the product).

Each test sends a generated multi-rendition transport stream to a caripack
started for the purpose, then reads the playlists back and decodes them.
Run from the caripack directory:  python3 tests/run_tests.py [name ...]
"""
import json, os, shutil, signal, socket, subprocess, sys, tempfile, time, urllib.error, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BINARIES = [os.path.join(ROOT, 'caripack-asan'), os.path.join(ROOT, 'caripack')]
WORK = tempfile.mkdtemp(prefix='caripack-test-')
PORT = 18570
ADMIN = PORT + 1      # the status port (stream port + 1 unless set)
UDP = 15010
failures = []

def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)

def make_source(name, seconds=28, codec='libx264', extra=()):
    """Two video renditions with aligned key frames and one shared audio, as caricoder3 sends them."""
    path = os.path.join(WORK, name + '.ts')
    if os.path.exists(path):
        return path
    vopts = ['-c:v', codec, '-bf', '2', '-g', '50', '-keyint_min', '50', '-b:v:0', '900k', '-b:v:1', '300k', '-pix_fmt', 'yuv420p']
    if codec == 'libx264':
        vopts += ['-preset', 'veryfast', '-sc_threshold', '0']
    else:
        vopts += ['-preset', 'ultrafast', '-x265-params', 'keyint=50:min-keyint=50:scenecut=0:log-level=error']
    r = sh(['ffmpeg', '-v', 'error', '-y', '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=25',
            '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000', '-t', str(seconds),
            '-filter_complex', '[0:v]split=2[a][b];[b]scale=320:180[b2]', '-map', '[a]', '-map', '[b2]', '-map', '1:a',
            *vopts, '-c:a', 'aac', '-b:a', '64k', '-ac', '2', *extra,
            '-program', 'program_num=1:st=0:st=2', '-program', 'program_num=2:st=1:st=2', '-f', 'mpegts', path])
    assert r.returncode == 0, r.stderr
    return path

class Pack:
    def __init__(self, binary, settings='hours=1 chunk=4 encrypt=yes', keep=False):
        self.dir = os.path.join(WORK, 'rec')
        if not keep:
            shutil.rmtree(self.dir, ignore_errors=True)
        conf = os.path.join(WORK, 'test.conf')
        open(conf, 'w').write(f'dir {self.dir}\nport {PORT}\nbind 127.0.0.1\nchannel test udp://127.0.0.1:{UDP} {settings}\n')
        self.log = open(os.path.join(WORK, 'pack.log'), 'a')
        env = dict(os.environ, ASAN_OPTIONS='detect_leaks=0:abort_on_error=1')
        self.p = subprocess.Popen([binary, 'serve', '--config', conf], stdout=self.log, stderr=self.log, env=env)
        for _ in range(50):
            try:
                urllib.request.urlopen(f'http://127.0.0.1:{ADMIN}/status', timeout=1).read(); break
            except Exception:
                time.sleep(0.1)
    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        try:
            rc = self.p.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.p.kill(); rc = -9
        assert rc == 0, f'caripack exited with {rc}: see {self.log.name}'
    def rows(self):
        path = os.path.join(self.dir, 'test', 'index.txt')
        if not os.path.exists(path):
            return []
        return [[int(x) for x in l.split()] for l in open(path) if l.strip()]

def send_fast(path, speed):
    """The whole file at `speed` times real time: a burst the receiver must not lose any of."""
    data = open(path, 'rb').read()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rate = len(data) / 28.0 * speed
    t0 = time.time(); sent = 0
    for i in range(0, len(data) - 1315, 1316):
        s.sendto(data[i:i + 1316], ('127.0.0.1', UDP))
        sent += 1316
        ahead = sent / rate - (time.time() - t0)
        if ahead > 0.002:
            time.sleep(ahead)

def send(path, seconds=None, drop=None):
    """Plays a .ts file to the packager in real time. drop=(start_packet, count) loses packets."""
    if drop is None:
        cmd = ['ffmpeg', '-v', 'error', '-re', '-i', path, '-map', '0', '-c', 'copy', '-f', 'mpegts', f'udp://127.0.0.1:{UDP}?pkt_size=1316']
        sh(cmd, timeout=(seconds or 120) + 30) if seconds is None else subprocess.run(cmd, timeout=None if seconds is None else seconds + 30)
        return
    data = open(path, 'rb').read()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rate = len(data) / 28.0            # bytes per second of the generated files
    t0 = time.time(); sent = 0; n = 0
    for i in range(0, len(data) - 1315, 1316):
        n += 7
        if not (drop[0] <= n < drop[0] + drop[1]):
            s.sendto(data[i:i + 1316], ('127.0.0.1', UDP))
        sent += 1316
        ahead = sent / rate - (time.time() - t0)
        if ahead > 0:
            time.sleep(ahead)

def url(p): return f'http://127.0.0.1:{PORT}/test/{p}'
def get(p): return urllib.request.urlopen(url(p), timeout=5).read()

def decode(playlist, vmap='0:v:0'):
    r = sh(['ffmpeg', '-v', 'error', '-i', url(playlist), '-map', vmap, '-map', '0:a:0', '-f', 'null', '-'], timeout=120)
    return r.stderr.strip()

def count(playlist, sel):
    r = sh(['ffprobe', '-v', 'error', '-count_packets', '-select_streams', sel, '-show_entries', 'stream=nb_read_packets', '-of', 'csv=p=0', url(playlist)], timeout=120)
    return int(r.stdout.split()[0])

def check(cond, msg):
    if not cond:
        raise AssertionError(msg)

# ---------------------------------------------------------------- tests
def t_record_and_play(binary):
    src = make_source('h264')
    pk = Pack(binary)
    try:
        send(src)
        time.sleep(1.5)
        rows = pk.rows()
        check(len(rows) >= 5, f'expected 5 or more chunks, got {len(rows)}')
        check(all(r[2] == 4000 for r in rows), f'chunk lengths: {[r[2] for r in rows]}')
        check([r[0] for r in rows] == list(range(rows[0][0], rows[0][0] + len(rows))), 'sequence numbers are not consecutive')
        master = get('live/master.m3u8').decode()
        check(master.count('#EXT-X-STREAM-INF') == 2 and 'TYPE=AUDIO' in master, master)
        check('RESOLUTION=640x360' in master and 'RESOLUTION=320x180' in master and 'avc1.' in master and 'mp4a.40.2' in master, master)
        # a range that names exactly three chunks: it starts inside the third and ends inside the fifth
        s = rows[2][1] // 1000 + 1; e = s + 11
        pl = get(f'{s}-{e}/v0.m3u8').decode()
        check('#EXT-X-ENDLIST' in pl and 'PLAYLIST-TYPE:VOD' in pl and pl.count('#EXTINF') == 3, pl)
        check('METHOD=AES-128' in pl and '#EXT-X-PROGRAM-DATE-TIME' in pl, pl)
        for v in ('0:v:0', '0:v:1'):
            err = decode(f'{s}-{e}/master.m3u8', v)
            check(err == '', f'decode errors on {v}: {err[:300]}')
        check(count(f'{s}-{e}/v0.m3u8', 'v:0') == 300, 'expected 300 pictures in 12 seconds')
        na = count(f'{s}-{e}/a0.m3u8', 'a:0')
        check(561 <= na <= 564, f'expected about 562 audio frames in 12 seconds, got {na}')
        grow = get(f'from-{s}/v1.m3u8').decode()
        check('PLAYLIST-TYPE:EVENT' in grow and '#EXT-X-ENDLIST' not in grow, grow)
        check('#EXT-X-START:TIME-OFFSET=0' in grow and '#EXT-X-START' in get(f'from-{s}/master.m3u8').decode(), 'start-over must begin at its start')
        check('#EXT-X-START' not in get('live/v0.m3u8').decode() and '#EXT-X-START' not in pl, 'only start-over carries a start tag')
        # stored chunks are encrypted: no box names in the clear
        seq = rows[2][0]; hour = rows[2][1] // 3600000
        raw = open(os.path.join(pk.dir, 'test', 'v0', str(hour), f'{seq}.m4s'), 'rb').read()
        check(b'moof' not in raw[:4096] and len(raw) % 16 == 0, 'chunk on disk is not encrypted')
        key = get(f'k/{rows[1][4]}.key')
        check(len(key) == 16, 'key is not 16 bytes')
        st = json.loads(urllib.request.urlopen(f'http://127.0.0.1:{ADMIN}/status').read())['channels'][0]
        check(st['chunks'] == len(rows) and st['tracks'] == 3 and st['lost_packets'] == 0, st)
        # sound and picture start together
        r = sh(['ffprobe', '-v', 'error', '-show_entries', 'stream=codec_type,start_time', '-of', 'csv=p=0', url(f'{s}-{e}/master.m3u8')])
        times = {l.split(',')[0]: float(l.split(',')[1]) for l in r.stdout.split() if ',' in l}
        check(abs(times['audio'] - times['video']) < 0.05, f'sound and picture start apart: {times}')
    finally:
        pk.stop()

def t_restart_continues(binary):
    src = make_source('h264')
    pk = Pack(binary)
    send(src, seconds=14)
    time.sleep(1)
    pk.stop()
    before = pk.rows()
    time.sleep(1)
    pk = Pack(binary, keep=True)
    try:
        send(src, seconds=14)
        time.sleep(1.5)
        rows = pk.rows()
        check(len(rows) > len(before) + 1, 'nothing recorded after the restart')
        check(rows[:len(before)] == before, 'the old index was not kept')
        first_new = rows[len(before)]
        check(first_new[0] == before[-1][0] + 1, 'sequence numbers did not continue')
        check(first_new[6] == 1 and first_new[5] == before[-1][5] + 1, f'no discontinuity recorded at the restart: {first_new}')
        check(first_new[3] == before[-1][3], 'same stream after a restart should reuse the layout')
        pl = get('from-0/v0.m3u8').decode()
        check(pl.count('#EXT-X-DISCONTINUITY\n') == 1, pl)
        s, e = before[0][1] // 1000, rows[-1][1] // 1000 + 4
        err = decode(f'{s}-{e}/master.m3u8')
        check(err == '', f'decode errors across the restart: {err[:300]}')
    finally:
        pk.stop()

def t_packet_loss_cuts_cleanly(binary):
    src = make_source('h264')
    pk = Pack(binary)
    try:
        send(src, drop=(9000, 400))
        time.sleep(1.5)
        rows = pk.rows()
        check(sum(r[6] for r in rows[1:]) >= 1, f'lost packets did not start a new run: {rows}')
        s, e = rows[0][1] // 1000, rows[-1][1] // 1000 + 4
        err = decode(f'{s}-{e}/master.m3u8')
        check(err == '', f'decode errors after packet loss: {err[:300]}')
    finally:
        pk.stop()

def t_hevc(binary):
    if 'libx265' not in sh(['ffmpeg', '-hide_banner', '-encoders']).stdout:
        print('    (skipped: this ffmpeg has no libx265)'); return
    src = make_source('hevc', codec='libx265')
    pk = Pack(binary)
    try:
        send(src)
        time.sleep(1.5)
        rows = pk.rows()
        check(len(rows) >= 5, f'expected 5 or more chunks, got {len(rows)}')
        master = get('live/master.m3u8').decode()
        check('hvc1.1.6.L' in master, master)
        s = rows[2][1] // 1000 + 1; e = s + 11
        for v in ('0:v:0', '0:v:1'):
            err = decode(f'{s}-{e}/master.m3u8', v)
            check(err == '', f'decode errors on {v}: {err[:300]}')
        check(count(f'{s}-{e}/v0.m3u8', 'v:0') == 300, 'expected 300 pictures in 12 seconds')
    finally:
        pk.stop()

def t_clear_and_retention(binary):
    src = make_source('h264')
    pk = Pack(binary, settings='hours=1 chunk=2 encrypt=no')
    send(src, seconds=12)
    time.sleep(1)
    pk.stop()
    rows = pk.rows()
    check(all(r[2] == 2000 for r in rows) and all(r[4] == 0 for r in rows), f'2-second clear chunks expected: {rows[:3]}')
    hour = rows[0][1] // 3600000
    raw = open(os.path.join(pk.dir, 'test', 'v0', str(hour), f'{rows[0][0]}.m4s'), 'rb').read()
    check(raw[4:8] == b'styp', 'clear chunk should start with styp')
    # age the recording by three hours: a restart must throw it away
    idx = os.path.join(pk.dir, 'test', 'index.txt')
    aged = [' '.join(str(x) for x in ([r[0], r[1] - 3 * 3600000] + r[2:])) for r in rows]
    open(idx, 'w').write('\n'.join(aged) + '\n')
    for t in ('v0', 'v1', 'a0'):
        os.rename(os.path.join(pk.dir, 'test', t, str(hour)), os.path.join(pk.dir, 'test', t, str(hour - 3)))
    pk = Pack(binary, settings='hours=1 chunk=2 encrypt=no', keep=True)
    try:
        time.sleep(0.5)
        left = pk.rows()
        check(len(left) <= 1, f'old chunks were kept: {len(left)} rows')
        check(not os.path.exists(os.path.join(pk.dir, 'test', 'v0', str(hour - 3))) or len(left) == 1, 'old hour folder was kept')
        try:
            get('live/master.m3u8'); ok = len(left) == 1
        except Exception:
            ok = True
        check(ok, 'live playlist served with nothing recorded')
    finally:
        pk.stop()

def t_burst_is_not_lost(binary):
    src = make_source('h264')
    pk = Pack(binary)
    try:
        send_fast(src, 6)
        time.sleep(2)
        st = json.loads(urllib.request.urlopen(f'http://127.0.0.1:{ADMIN}/status').read())['channels'][0]
        check(st['lost_packets'] == 0 and st['queue_dropped'] == 0, f'packets lost in a burst: {st}')
        rows = pk.rows()
        check(len(rows) >= 5 and sum(r[6] for r in rows[1:]) == 0, f'a burst broke the recording: {rows}')
    finally:
        pk.stop()

def http(port, path, headers=None):
    """(status, body) of a GET, whatever the status."""
    req = urllib.request.Request(f'http://127.0.0.1:{port}{path}', headers=headers or {})
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()

def t_status_page(binary):
    """The page and its numbers: on their own port only, never through a proxy, and right."""
    sys.path.insert(0, os.path.join(ROOT, 'tools'))
    import mkpage
    check(open(os.path.join(ROOT, 'src', 'page.inc'), encoding='utf-8').read() == mkpage.make(), 'src/page.inc is stale: run tools/mkpage.py')
    src = make_source('h264')
    pk = Pack(binary)
    try:
        box = {}
        def midway():
            time.sleep(14)
            box['st'] = json.loads(http(ADMIN, '/status')[1])
            # asked many times over, an input that is arriving never reads as absent
            box['low'] = min(json.loads(http(ADMIN, '/status')[1])['channels'][0]['input_kbps'] for _ in range(300))
        import threading
        th = threading.Thread(target=midway); th.start()
        send(src)
        th.join()
        time.sleep(1.5)
        mid = box['st']['channels'][0]
        check(box['low'] > 0, 'the input read as absent while it was arriving')
        check(mid['recording'] and 500 < mid['input_kbps'] < 3000, f"while sending: {mid['recording']} {mid['input_kbps']} kb/s")
        code, page = http(ADMIN, '/')
        check(code == 200 and b'<title>caripack</title>' in page and b"fetch('status'" in page, f'page: {code}')
        code, body = http(ADMIN, '/status')
        st = json.loads(body)
        ch = st['channels'][0]
        rows = pk.rows()
        # what is on disk, measured the slow way
        real = 0
        for track in ('v0', 'v1', 'a0'):
            for d, _, files in os.walk(os.path.join(pk.dir, 'test', track)):
                real += sum(os.path.getsize(os.path.join(d, f)) for f in files)
        check(real == ch['disk_bytes'], f"disk_bytes {ch['disk_bytes']} but the disk holds {real}")
        check(ch['held_seconds'] == sum(r[2] for r in rows) // 1000 and ch['first_ms'] == rows[0][1], f"held {ch['held_seconds']} s")
        rd = {r['name']: r for r in ch['renditions']}
        check(len(rd) == 3 and rd['v0']['width'] == 640 and rd['v1']['height'] == 180 and rd['a0']['kind'] == 'audio' and 700 < rd['v0']['kbps'] < 1100 and 40 < rd['a0']['kbps'] < 90, ch['renditions'])
        check(st['version'] and st['disk_total_bytes'] > st['disk_free_bytes'] > 0 and st['uptime_seconds'] >= 20, 'server numbers')
        # the stream port gives none of it away
        check(http(PORT, '/status')[0] == 404 and http(PORT, '/')[0] == 404, 'the stream port must not serve the status')
        check(http(PORT, '/health') == (200, b'ok\n'), 'health')
        check(http(PORT, '/test/live/master.m3u8')[0] == 200 and http(ADMIN, '/test/live/master.m3u8')[0] == 404, 'streams belong to the stream port only')
        # a request that came through a proxy is refused, page and numbers alike
        for h in ({'X-Forwarded-For': '1.2.3.4'}, {'X-Real-IP': '1.2.3.4'}, {'Forwarded': 'for=1.2.3.4'}, {'Via': '1.1 npm'}, {'x-forwarded-proto': 'https'}):
            check(http(ADMIN, '/', h)[0] == 403 and http(ADMIN, '/status', h)[0] == 403, f'not refused through a proxy: {h}')
        check(http(PORT, '/test/live/master.m3u8', {'X-Forwarded-For': '1.2.3.4'})[0] == 200, 'streams must still work through a proxy')
    finally:
        pk.stop()
    # after a restart the disk count is taken again from the disk
    pk = Pack(binary, keep=True)
    try:
        again = json.loads(http(ADMIN, '/status')[1])['channels'][0]
        check(again['disk_bytes'] == real, f"after restart disk_bytes {again['disk_bytes']}, on disk {real}")
    finally:
        pk.stop()

TESTS = [t_status_page, t_record_and_play, t_burst_is_not_lost, t_restart_continues, t_packet_loss_cuts_cleanly, t_hevc, t_clear_and_retention]

def main():
    want = sys.argv[1:]
    binaries = [b for b in BINARIES if os.path.exists(b)]
    if not binaries:
        print('build first: make && make debug'); return 2
    for t in TESTS:
        if want and t.__name__[2:] not in want:
            continue
        for b in binaries:
            label = f'{t.__name__[2:]} ({os.path.basename(b)})'
            try:
                t(b)
                print(f'PASS  {label}')
            except Exception as ex:
                print(f'FAIL  {label}: {ex}')
                failures.append(label)
    print(f'\n{len(failures)} failed' if failures else '\nall passed')
    if not failures:
        shutil.rmtree(WORK, ignore_errors=True)
    else:
        print('work kept in', WORK)
    return 1 if failures else 0

if __name__ == '__main__':
    sys.exit(main())
