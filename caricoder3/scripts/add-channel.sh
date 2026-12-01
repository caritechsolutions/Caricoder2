#!/bin/bash
# Adds one channel to caricoder3 from the command line, starts it and checks
# what it sends. For a channel with several renditions (ABR), give video=
# more than once: each rendition becomes a program of its own in the output.
#   curl -fsSL .../scripts/add-channel.sh | sudo bash -s -- NAME INPUT OUTPUT [OUTPUT...] [OPTIONS]
# OPTIONS (in any order):
#   program=N        the service to take from a multi-program input
#   video=SPEC       h264:2500k, or with a size in front: -1x480:h264:1000k (repeat for renditions)
#   audio=SPEC       aac:128k, mp2:64k (default: copied)
#   gpu=N            the card that does the video (default 0)
#   --off            create it switched off, do not start or check
# Example (three renditions on card 1):
#   ... NAME udp://224.100.1.5:49500 udp://239.1.1.1:5000 program=1840 \
#       video=h264:2500k video=-1x480:h264:1000k video=-1x360:h264:700k audio=aac:128k gpu=1
# A name that exists is refused: nothing running is touched. When the new
# channel does not come up, or its output is not what was asked, it is
# switched off again and the reason is said (exit status 1).
set -u
CFG=${CC3_CONFIG:-/etc/caricoder3/caricoder3.json}
BIN=${CC3_BIN:-/usr/local/bin/caricoder3}
[ $# -ge 3 ] || { sed -n '2,17p' "$0" 2>/dev/null; echo "usage: ... | sudo bash -s -- NAME INPUT OUTPUT [OUTPUT...] [OPTIONS]" >&2; exit 2; }
[ -r "$CFG" ] || { echo "no caricoder3 config at $CFG" >&2; exit 2; }
exec python3 - "$CFG" "$BIN" "${WAIT_S:-60}" "$@" <<'PY'
import base64, json, os, re, subprocess, sys, time, urllib.error, urllib.request

cfg_path, binary, wait_s = sys.argv[1], sys.argv[2], int(sys.argv[3])
args = sys.argv[4:]
off = "--off" in args
args = [a for a in args if a != "--off"]
name, source = args[0], args[1]
outs = [a for a in args[2:] if "://" in a and not re.match(r"(video|audio|program|gpu)=", a)]
opts = [a for a in args[2:] if a not in outs]
conf = {"input": source, "enabled": False}
for o in opts:
    k, _, v = o.partition("=")
    if k == "video" and v:
        conf.setdefault("video", []).append(v)
    elif k == "audio" and v:
        conf["audio"] = [v]
    elif k in ("program", "gpu") and v.isdigit():
        conf[k] = int(v)
    else:
        raise SystemExit(f"ERROR: not understood: {o}")
if not re.fullmatch(r"[A-Za-z0-9_.-]{1,48}", name):
    raise SystemExit("ERROR: the name may hold letters, digits, _ . - only")
if "://" not in source or not outs:
    raise SystemExit("ERROR: an input and at least one output are needed, each as an address (udp://...)")

cfg = json.load(open(cfg_path))
chdir = cfg.get("channels_dir", "/etc/caricoder3/channels")
host = cfg.get("listen", "0.0.0.0")
host = "127.0.0.1" if host in ("0.0.0.0", "", "::") else host
base = f"http://{host}:{cfg.get('port', 8550)}"
auth = {"Authorization": "Basic " + base64.b64encode(f"admin:{cfg.get('password', '')}".encode()).decode()}

def say(m):
    print(f"\033[1m==>\033[0m {m}", flush=True)

def note(m):
    print(f"    {m}", flush=True)

def api(path, method="GET", body=None, missing_ok=False):
    r = urllib.request.Request(base + path, method=method, headers=dict(auth, **{"Content-Type": "application/json"}),
                               data=json.dumps(body).encode() if body is not None else None)
    try:
        with urllib.request.urlopen(r, timeout=20) as f:
            return json.load(f)
    except urllib.error.HTTPError as e:
        if missing_ok and e.code == 404:
            return None
        raise SystemExit(f"ERROR: {method} {path}: {e.code} {e.read().decode(errors='replace')[:200]}")
    except OSError as e:
        raise SystemExit(f"ERROR: caricoder3 does not answer at {base} ({e}). Is it running? systemctl status caricoder3")

def chan():
    j = api(f"/api/channels/{name}")
    return j.get("channel") or j

def probe(url, seconds=5):
    p = subprocess.run([binary, "probe", url, "--seconds", str(seconds)], capture_output=True, text=True, timeout=90)
    try:
        return json.loads(p.stdout)
    except ValueError:
        return {"ok": False, "error": (p.stderr or p.stdout).strip()[-160:] or "no answer"}

have = api("/api/channels")
names = [c.get("name") for c in (have.get("channels") if isinstance(have, dict) else have) or []]
if name in names:
    raise SystemExit(f"ERROR: there is already a channel named {name}: nothing changed")

say(f"Channel {name}")
note(f"source   {source}" + (f", program {conf['program']}" if "program" in conf else ""))
for i, v in enumerate(conf.get("video", [])):
    note(f"video {i + 1}  {v}" + (f" on card {conf.get('gpu', 0)}" if i == 0 else ""))
if not conf.get("video"):
    note("video    copied")
note(f"audio    {conf['audio'][0] if conf.get('audio') else 'copied'}")
note(f"outputs  {', '.join(outs)}")

with open(os.path.join(chdir, name + ".outputs.json"), "w") as f:
    json.dump({"outputs": [{"id": f"out{i + 1}", "url": u} for i, u in enumerate(outs)]}, f, indent=2)
api(f"/api/channels/{name}", "PUT", conf)
if off:
    note("created, switched off")
    sys.exit(0)

def fail(why):
    api(f"/api/channels/{name}", "PUT", dict(conf, enabled=False))
    say(f"NOT on air: {why}")
    note(f"{name} is switched off again; it is kept, so it can be looked at in the GUI or removed there")
    sys.exit(1)

api(f"/api/channels/{name}", "PUT", dict(conf, enabled=True))
say("Started; waiting for it to send")
want = max(1, len(conf.get("video", [])))
t0, last = time.time(), "nothing came out"
while time.time() - t0 < wait_s:
    time.sleep(4)
    st = chan()
    if st.get("state") != "running":
        last = f"the channel is {st.get('state')}" + (f" ({st['why']})" if st.get("why") else "")
        continue
    j = probe(outs[0])
    progs = [g for g in j.get("programs", []) if g.get("streams")]
    vids = [(g, x) for g in progs for x in g["streams"] if x.get("kind") == "video"]
    if not j.get("ok") or not progs:
        last = f"nothing readable on {outs[0]}" + (f": {j['error']}" if j.get("error") else "")
        continue
    if len(vids) < want:
        last = f"{len(vids)} video stream(s) on {outs[0]}, {want} asked for"
        continue
    silent = [x.get("pid") for g in progs for x in g["streams"] if x.get("kind") in ("video", "audio") and not x.get("bitrate")]
    if silent:
        last = f"no data on PID {silent[0]}"
        continue
    say(f"On air: {outs[0]} carries {len(progs)} program(s)")
    for g in progs:
        note(f"program {g.get('number')}" + (f"  \"{g['name']}\"" if g.get("name") else "") + f"  PMT {g.get('pmt_pid')}")
        for x in g["streams"]:
            size = f" {x['width']}x{x['height']}" if x.get("width") else ""
            rate = f" {x['bitrate'] / 1000:.0f} kb/s" if x.get("bitrate") else ""
            note(f"    PID {x.get('pid'):<5} {x.get('kind', '?'):<6} {x.get('codec', '')}{size}{rate}")
    sys.exit(0)
fail(last)
PY
