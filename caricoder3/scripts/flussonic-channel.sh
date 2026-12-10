#!/bin/bash
# One Flussonic stream at a time, recreated as a caricoder3 channel on the
# same server: its settings are read from Flussonic's own config file, the
# channel is created switched OFF with the same source, program, treatment
# and outputs, and it is given the identifiers Flussonic's output has
# (scripts/flussonic-pids.sh). Flussonic is only read, never changed (except by --move).
#
#   curl -fsSL .../scripts/flussonic-channel.sh | sudo bash -s -- --list
#       every stream in Flussonic's config: can it be moved by this
#       script, and if not, why
#   curl -fsSL .../scripts/flussonic-channel.sh | sudo bash -s -- NAME [NAME..]
#       create each channel, switched off, identifiers copied
#   (then switch the stream off in Flussonic)
#   curl -fsSL .../scripts/flussonic-channel.sh | sudo bash -s -- NAME --start
#       switch the channel on (refused while Flussonic still sends it)
#   ... | sudo DRY=1 bash -s -- NAME        show, change nothing
#   curl -fsSL .../scripts/flussonic-channel.sh | sudo bash -s -- NAME [NAME..] --move
#       the whole move, one channel at a time: the channel is created (or
#       is there already), then the stream is switched off in Flussonic's
#       config file ("disabled;", Flussonic told to reload), the channel
#       switched on, and what it sends is listened to: the program number,
#       PMT PID, every PID, kind and codec must be what Flussonic sent,
#       with data on every video and audio stream and no CC errors. Only
#       then the next channel. One that fails is put back (channel off,
#       stream on again in Flussonic) and the run stops there. The config
#       file is copied first (the copy's name is printed).
#   curl -fsSL .../scripts/flussonic-channel.sh | sudo bash -s -- NAME [NAME..] --udp-ids
#       for channels moved before --move read Flussonic's identifiers from
#       the output address: Flussonic sends every stream it builds to UDP as
#       program 1000 with its PMT on PID 1000 and TS id 1, whatever its HTTP
#       port shows (UDP_IDS=PROGRAM:PMT:TSID to say otherwise). Each channel
#       is given those, restarts, and what it sends is listened to; one that
#       then sends something wrong gets its previous settings back.
#
#   curl -fsSL .../scripts/flussonic-channel.sh | sudo bash -s -- --chains
#       every chain in Flussonic's config (a stream, the ladder of
#       renditions made from it, the hotel version made from the ladder):
#       can the three be moved together, and if not, why
#   curl -fsSL .../scripts/flussonic-channel.sh | sudo bash -s -- NAME [NAME..] --chain
#       (NAME is any of the three; DRY=1 shows what would be made.) The
#       ladder becomes a channel that reads the source itself and sends its
#       renditions, one program each, to an address of its own:
#       ABR_BLOCK.N (224.200.1.N, one N a channel, kept in
#       /var/lib/caricoder3/abr-addresses.json), port ABR_PORT (5000), out of
#       the interface the hotel address goes out of (or ABR_IFACE). It is
#       started and checked FIRST, beside Flussonic's. Then the hotel version
#       is made to read the ladder's first rendition from this server, the
#       three streams are switched off in Flussonic, the first stage and the
#       hotel version switched on, and each output listened to as --move
#       does. Anything wrong: the channels off, the three streams on again in
#       Flussonic, and the run stops.
#
# What it moves: a stream that takes its source from the network (udp://,
# mpts-udp://, rtp://, srt://, http:// TS, an HLS playlist), copies or re-encodes to at
# most one video rendition, and sends to udp:// addresses. Anything else
# A stream whose source is another Flussonic stream that only hands its own
# source on (no re-encoding, no push, nothing else reading it: dw and
# dw264_hotel) is one channel here, named after the stream that sends, and
# both are switched off in Flussonic.
# (an input from a Flussonic stream that does more than that, a playlist of files, DASH, a
# ladder of renditions, RTMP/SRT/HLS pushes, a stream another Flussonic
# stream reads) is refused with the reason and left for a later step.
#
# A channel that already exists in caricoder3 keeps its settings: only
# the identifiers are copied again (and --start applies).
set -u
CFG=${CC3_CONFIG:-/etc/caricoder3/caricoder3.json}
FCONF=${FLUSSONIC_CONF:-/etc/flussonic/flussonic.conf}
PIDS=${CC3_PIDS_SCRIPT:-/opt/caricoder3/scripts/flussonic-pids.sh}
DRY=${DRY:-0}
BIN=${CC3_BIN:-/usr/local/bin/caricoder3}
STATE=${CC3_STATE:-/var/lib/caricoder3}
RELOAD=${FLUSSONIC_RELOAD:-service flussonic reload}
[ -r "$CFG" ] || { echo "no caricoder3 config at $CFG" >&2; exit 1; }
[ -r "$FCONF" ] || { echo "no Flussonic config at $FCONF" >&2; exit 1; }
command -v python3 >/dev/null || { echo "python3 is needed" >&2; exit 1; }
exec python3 - "$CFG" "$FCONF" "$PIDS" "$DRY" "$BIN" "$STATE" "$RELOAD" "$@" <<'PY'
import base64, json, os, re, shutil, subprocess, sys, time, urllib.error, urllib.request

cfg_path, fconf, pids_script, dry, binary, state_dir, reload_cmd = sys.argv[1:8]
args = sys.argv[8:]
move = "--move" in args
udp_ids = "--udp-ids" in args
start = "--start" in args
listing = "--list" in args
chain_mode = "--chain" in args
chain_list = "--chains" in args
names = [a for a in args if not a.startswith("--")]
dry = dry not in ("", "0")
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

def chan(name):
    """the channel as the supervisor has it: state, enabled, config, ..."""
    j = api(f"/api/channels/{name}")
    return j.get("channel") or j

def api(path, method="GET", body=None):
    r = urllib.request.Request(base + path, method=method, headers=dict(auth, **{"Content-Type": "application/json"}),
                               data=json.dumps(body).encode() if body is not None else None)
    try:
        with urllib.request.urlopen(r, timeout=20) as f:
            return json.load(f)
    except urllib.error.HTTPError as e:
        raise SystemExit(f"ERROR: {method} {path}: {e.code} {e.read().decode(errors='replace')[:200]}")
    except OSError as e:
        raise SystemExit(f"ERROR: caricoder3 does not answer at {base} ({e}). Is it running? systemctl status caricoder3")

# ---- Flussonic's config: "stream NAME { key rest; ... }", and "http PORT;" at the top ----
def read_conf(path):
    streams, http_port, cur = {}, None, None
    for raw in open(path, errors="replace"):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if cur is None:
            m = re.match(r"(stream|ondemand|live|template)\s+(\S+)\s*\{$", line)
            if m:
                cur = {"type": m.group(1), "name": m.group(2), "lines": [], "depth": 1}
                continue
            m = re.match(r"http\s+(?:\S+:)?(\d+)\s*;", line)
            if m and http_port is None:
                http_port = int(m.group(1))
            continue
        # nested blocks (a transcoder or dvr written with braces) are kept as one line each
        cur["depth"] += line.count("{") - line.count("}")
        if cur["depth"] <= 0:
            if cur["type"] == "stream":
                streams[cur["name"]] = cur["lines"]
            cur = None
            continue
        cur["lines"].append(line.rstrip(";").strip())
    return streams, http_port

NET = ("udp://", "mpts-udp://", "rtp://", "srt://", "http://", "https://", "hls://", "hlss://", "hls2://", "hlss2://")
# an address on this server itself (Flussonic reading one of its own streams): by loopback or by any of its own addresses
try:
    OWN = subprocess.run(["hostname", "-I"], capture_output=True, text=True).stdout.split()
except OSError:
    OWN = []
LOCAL = re.compile(r"^(?:tshttp|http|https|m4f|m4s|hls|hlss|hls2|hlss2|rtmp|rtsp)://(?:" +
                   "|".join(["127\\.0\\.0\\.1", "localhost"] + [re.escape(a) for a in OWN if ":" not in a]) +
                   r")(?::\d+)?/([^/\s?]+)")
COLLAPSE = {}       # a stream whose source is a Flussonic stream that only passes its own source on: that stream's name

def enabled_readers(base, streams):
    return sorted(n for n, ls in streams.items() if n != base and
                  not any(l.split()[:1] == ["disabled"] and l.strip() != "disabled false" for l in ls) and
                  any(l.startswith(("input ", "url ")) and (m := LOCAL.match(l.split()[1])) and m.group(1) == base for l in ls))

def relay_inputs(base, name, streams):
    """The inputs of `base` when it does nothing but hand its source to `name` (so the two can be one
    channel), else (None, why)."""
    ins = []
    for ln in streams[base]:
        key, _, rest = ln.partition(" ")
        rest = rest.strip()
        if key == "disabled" and rest != "false":
            return None, f"its source, Flussonic's {base}, is switched off"
        if key == "push":
            return None, f"its source, Flussonic's {base}, also sends somewhere itself ({rest.split()[0].split('://')[0]}): the two are moved one after the other"
        if key == "transcoder" and any(t.partition("=")[0] in ("vb", "ab") and t.partition("=")[2] != "copy" for t in rest.split()):
            return None, f"its source, Flussonic's {base}, re-encodes too: the two are moved one after the other"
        if key in ("input", "url"):
            if LOCAL.match(rest.split()[0]):
                return None, f"its source, Flussonic's {base}, reads yet another Flussonic stream"
            ins.append(rest.split())
    others = [r for r in enabled_readers(base, streams) if r != name]
    if others:
        return None, f"its source, Flussonic's {base}, is also read by {', '.join(others)}"
    if not ins:
        return None, f"its source, Flussonic's {base}, has no input"
    return ins, None

def vid_spec(t, notes, why):
    """one of Flussonic's video tracks as ours: "[SIZE:]CODEC:RATE", or None with the reason in why"""
    codec = {"hevc": "hevc", "h265": "hevc", "h264": "h264", None: "h264"}.get(t.get("vcodec"))
    if not codec:
        why.append(f"a video codec this script does not know ({t.get('vcodec')})")
        return None
    # Flussonic's size: WxH[:fit|:scale|:crop][:#background]. With one side
    # -1 the picture keeps its shape anyway; a full box with "fit" is ours too.
    size = None
    if t.get("size"):
        parts = t["size"].split(":")
        size = parts[0]
        mode = [x for x in parts[1:] if not x.startswith("#")]
        if "fit" in mode and "-1" not in size.split("x"):
            size += ":fit"
        for x in mode:
            if x != "fit":
                notes.append(f"size option not carried over: {x}")
    for k, v in t.items():
        if k not in ("vb", "vcodec", "size"):
            n = f"video option not carried over: {k}={v}"
            if n not in notes:
                notes.append(n)
    return ":".join(x for x in (size, codec, t["vb"]) if x)

def plan(name, lines, streams, relax=()):
    """(channel config, outputs, notes) or (None, None, [why not]). relax: what a stage of a chain
    (--chain) may be that a stream moved alone may not: "readers" (another stream reads it), "nopush",
    "ladder" (several renditions), "local" (its input is a Flussonic stream: left for the caller to set)."""
    conf, outs, notes, why = {"enabled": False}, [], [], []
    inputs, tracks, glob, left = [], [], {}, []
    disabled = False
    for ln in lines:
        key, _, rest = ln.partition(" ")
        rest = rest.strip()
        if key == "disabled":
            disabled = rest != "false"
        elif key in ("input", "url"):
            inputs.append(rest.split())
        elif key == "push":
            outs.append(rest.split()[0])
        elif key == "transcoder":
            cur = None
            for tok in rest.split():
                k, _, v = tok.partition("=")
                if k == "vb":
                    cur = {"vb": v}
                    tracks.append(cur)
                elif cur is not None and k in ("vcodec", "size", "preset", "profile", "level", "fps", "bframes",
                                               "refs", "gop", "deinterlace", "sar", "logo", "crop", "rc_method",
                                               "interlace", "open_gop", "temporal_aq", "spatial_aq", "lookahead"):
                    cur[k] = v
                else:
                    glob[k] = v
        else:
            left.append(ln)
    if disabled:
        why.append("it is switched off in Flussonic")
    if not inputs:
        why.append("it has no input")
    # Its source is another Flussonic stream that only hands its own source on (no re-encoding, no push,
    # no other reader): the two are one channel here, reading that source directly.
    COLLAPSE.pop(name, None)
    m = LOCAL.match(inputs[0][0]) if len(inputs) == 1 and "local" not in relax else None
    if m and m.group(1) in streams:
        ins, no = relay_inputs(m.group(1), name, streams)
        if ins:
            COLLAPSE[name] = m.group(1)
            inputs = ins
            notes.append(f"its source in Flussonic is {m.group(1)}, which only hands its own source on: that source is read "
                         f"directly, and {m.group(1)} is switched off with it")
        else:
            why.append(no)
    # Flussonic takes the source with the lowest priority= number first (1 before 2); without the
    # option on every source, the order they are written in
    pri = [next((t.partition("=")[2] for t in toks[1:] if t.startswith("priority=")), "") for toks in inputs]
    if len(inputs) > 1 and all(x.isdigit() for x in pri):
        inputs = [toks for _, _, toks in sorted((int(x), i, toks) for i, (x, toks) in enumerate(zip(pri, inputs)))]
    urls, first_sel = [], None
    for toks in inputs:
        url, opts = toks[0], dict(t.partition("=")[::2] for t in toks[1:])
        m = LOCAL.match(url)
        if m and m.group(1) in streams:
            if "local" in relax:
                continue
            if not any(m.group(1) in w for w in why):
                why.append(f"its input is another Flussonic stream ({m.group(1)})")
            continue
        if not url.startswith(NET):
            why.append(f"an input of a kind this script does not move ({url.split('?')[0][:60]})")
            continue
        if url.split("?")[0].endswith(".mpd"):
            why.append(f"a DASH input ({url.split('?')[0][:60]})")
            continue
        url = url.replace("mpts-udp://", "udp://", 1)
        sel = (opts.get("programs") or "", opts.get("pids") or "")
        if urls and sel != first_sel:
            # a standby source here is read with the first one's program and PIDs: one that needs its
            # own would give nothing when it was needed
            notes.append(f"standby source not carried over: {url.split('?')[0]}" +
                         (f" program {sel[0]}" if sel[0] else "") + (f" PIDs {sel[1]}" if sel[1] else "") +
                         " (a standby with its own program or PIDs cannot be set here yet)")
            continue
        if not urls:
            first_sel = sel
            if opts.get("programs"):
                if "," in opts["programs"]:
                    why.append(f"several programs from one input ({opts['programs']})")
                else:
                    conf["program"] = int(opts["programs"])
            if opts.get("pids"):
                conf["pids"] = [int(p) for p in opts["pids"].split(",") if p.isdigit()]
            for k in opts:
                if k not in ("programs", "pids", "priority", "source_timeout"):
                    notes.append(f"input option not carried over: {k}={opts[k]}")
        urls.append(url)
    if urls:
        conf["input"] = urls[0]
        if urls[1:]:
            conf["backup_inputs"] = urls[1:]
    # who reads this stream inside Flussonic
    readers = enabled_readers(name, streams)
    if readers and "readers" not in relax:
        why.append(f"Flussonic's {', '.join(readers)} read{'s' if len(readers) == 1 else ''} it from Flussonic: "
                   "switching it off there would stop " + ("it" if len(readers) == 1 else "them"))
    # outputs
    bad = [o for o in outs if not o.startswith(("udp://", "rtp://"))]
    if bad:
        why.append("it pushes to something other than UDP (" + ", ".join(o.split("://")[0] for o in bad) + ")")
    if not outs and "nopush" not in relax:
        why.append("it pushes nowhere: whatever uses it pulls it from Flussonic" +
                   (f" (move {readers[0]}, which reads it: the two become one channel)" if len(readers) == 1 else ""))
    # video
    real = [t for t in tracks if t["vb"] != "copy"]
    if len(real) > 1 and "ladder" not in relax:
        why.append(f"it makes {len(real)} video renditions (a ladder)")
    elif real:
        specs = [vid_spec(t, notes, why) for t in real]
        if all(specs):
            conf["video"] = specs
        if glob.get("hw") == "nvenc":
            conf["gpu"] = int(glob.get("deviceid", "0")) if glob.get("deviceid", "0").isdigit() else 0
        elif glob.get("hw") in (None, "cpu"):
            conf["encoder"] = "cpu"
            conf["decoder"] = "cpu"
        else:
            why.append(f"a kind of encoder this script does not know (hw={glob.get('hw')})")
    # audio
    ab, ac = glob.get("ab"), glob.get("acodec")
    if ab and ab != "copy":
        a = {"mp2a": "mp2", "mp2": "mp2", "aac": "aac", "mp3": "mp3", None: "aac"}.get(ac)
        if not a:
            why.append(f"an audio codec this script does not know ({ac})")
        else:
            conf["audio"] = [f"{a}:{ab}"]
    for k, v in glob.items():
        if k not in ("ab", "acodec", "hw", "deviceid", "external"):
            notes.append(f"transcoder option not carried over: {k}={v}")
    for ln in left:
        notes.append(f"not carried over: {ln}")
    if why:
        return None, None, why
    return conf, [{"id": f"out{i + 1}", "url": u} for i, u in enumerate(outs)], notes

streams, http_port = read_conf(fconf)
if not streams:
    raise SystemExit(f"ERROR: no streams found in {fconf}")

if listing:
    ok = no = 0
    say(f"{len(streams)} stream(s) in {fconf}")
    for name in sorted(streams):
        conf, outs, notes = plan(name, streams[name], streams)
        if conf:
            ok += 1
            note(f"{name:24} can be moved: {conf['input']}" + (f" program {conf['program']}" if conf.get("program") else "") +
                 f" -> {', '.join(o['url'] for o in outs) or 'no output'}")
        else:
            no += 1
            note(f"{name:24} not by this script: {'; '.join(notes)}")
    say(f"{ok} can be moved by this script, {no} cannot (yet)")
    raise SystemExit(0)

# ---- chains: a stream, the ladder made from it, and the hotel version made from the ladder ----
ABR_BLOCK = os.environ.get("ABR_BLOCK", "224.200.1")
ABR_PORT = int(os.environ.get("ABR_PORT", "5000"))

def is_off(name):
    return any(l.split()[:1] == ["disabled"] and l.strip() != "disabled false" for l in streams[name])

def src_of(name):
    """the Flussonic stream this one reads, when that is its only input"""
    ins = [l.split()[1] for l in streams[name] if l.startswith(("input ", "url "))]
    m = LOCAL.match(ins[0]) if len(ins) == 1 else None
    return m.group(1) if m and m.group(1) in streams else None

def chain_of(name):
    """(base, ladder, hotel) for any of the three names, or (None, why)"""
    top = name
    while src_of(top):
        top = src_of(top)
    r1 = enabled_readers(top, streams)
    if len(r1) != 1:
        return None, (f"{top} is read by {', '.join(r1)}: not one ladder" if r1 else f"nothing in Flussonic reads {top}: not a chain")
    r2 = enabled_readers(r1[0], streams)
    if len(r2) != 1:
        return None, (f"{r1[0]} is read by {', '.join(r2)}: not one hotel version" if r2 else f"nothing reads {r1[0]}: a ladder without a hotel version")
    if enabled_readers(r2[0], streams):
        return None, f"{r2[0]} is read by yet another stream"
    if src_of(r1[0]) != top or src_of(r2[0]) != r1[0]:
        return None, "its stages have more than one input"
    return (top, r1[0], r2[0]), None

def chain_plan(name):
    """what the three become here, or (None, [why not])"""
    names3, no = chain_of(name)
    if not names3:
        return None, [no]
    b, l, h = names3
    why = [f"{n} is switched off in Flussonic" for n in names3 if is_off(n)]
    if why:
        return None, why
    cb, ob, nb = plan(b, streams[b], streams, relax=("readers", "nopush"))
    cl, ol, nl = plan(l, streams[l], streams, relax=("readers", "nopush", "local", "ladder"))
    ch, oh, nh = plan(h, streams[h], streams, relax=("local",))
    for n, c, notes in ((b, cb, nb), (l, cl, nl), (h, ch, nh)):
        if not c:
            why += [f"{n}: {w}" for w in notes]
    if why:
        return None, why
    if cb.get("video"):
        why.append(f"{b} re-encodes the picture itself, before the ladder (a later step)")
    if any(x.startswith("srt_play") for x in streams[b] + streams[l] + streams[h]):
        why.append("it serves SRT to callers itself (srt_play: a later step)")
    if ol:
        why.append(f"{l} pushes its ladder somewhere itself ({ol[0]['url'].split('://')[0]}: a later step)")
    if not cl.get("video"):
        why.append(f"{l} does not re-encode: not a ladder")
    if why:
        return None, why
    # the ladder reads the source itself, with what the first stage did to the sound
    for k in ("input", "backup_inputs", "program", "pids"):
        if k in cb:
            cl[k] = cb[k]
    if not cl.get("audio") and cb.get("audio"):
        cl["audio"] = cb["audio"]
    ch["input"] = f"http://127.0.0.1:{cfg.get('port', 8550)}/{l}/mpegts"
    ch.pop("pids", None)
    notes = [f"{n}: {x}" for n, ns in ((b, nb), (l, nl), (h, nh)) for x in ns
             if not x.startswith("not carried over: cluster_ingest") and not x.startswith("not carried over: epg")]
    return {"b": b, "l": l, "h": h, "cb": cb, "ob": ob, "cl": cl, "ch": ch, "oh": oh, "notes": notes}, None

if chain_list:
    seen, ok, no = set(), 0, 0
    say(f"chains in {fconf} (a stream, its ladder, the hotel version of the ladder)")
    for name in sorted(streams):
        if src_of(name) or not enabled_readers(name, streams) or is_off(name):
            continue
        c, why = chain_plan(name)
        if c:
            ok += 1
            note(f"{name:20} can be moved: {c['l']} {len(c['cl']['video'])} rendition(s)" +
                 (f" on card {c['cl']['gpu']}" if "gpu" in c["cl"] else " on the CPU") + f", {c['h']} -> {c['oh'][0]['url']}" +
                 ("" if c["ob"] else f"; {name} itself sends nowhere and is not needed here"))
        else:
            no += 1
            note(f"{name:20} not yet: {'; '.join(why)}")
    say(f"{ok} chain(s) can be moved with --chain, {no} cannot (yet)")
    raise SystemExit(0)

if not names:
    raise SystemExit("usage: flussonic-channel.sh --list | NAME [NAME..] [--start]")

have = {c["name"] for c in api("/api/channels")["channels"]}
done = []
for name in ([] if chain_mode else names):
    say(name)
    if name not in streams:
        note(f"Flussonic's config has no stream of that name ({fconf}). Nothing done.")
        continue
    if name in have:
        # switched off: brought up to what this script would make now (its identifiers
        # kept); running: left alone
        full = chan(name)
        old = full.get("config") or {}
        conf, outs, notes = plan(name, streams[name], streams)
        changed = []
        if conf and not old.get("enabled", True):
            new = dict(old)
            for k in ("input", "backup_inputs", "program", "pids", "video", "audio", "gpu", "encoder", "decoder"):
                if conf.get(k) != old.get(k):
                    changed.append(f"{k} {old.get(k)!r} -> {conf.get(k)!r}")
                    if k in conf:
                        new[k] = conf[k]
                    else:
                        new.pop(k, None)
            if changed and not dry:
                api(f"/api/channels/{name}", "PUT", new)
        note("caricoder3 already has this channel" + (": settings corrected: " + "; ".join(changed) if changed
             else ": its settings are left as they are"))
        done.append(name)
        continue
    conf, outs, notes = plan(name, streams[name], streams)
    if not conf:
        note("NOT moved: " + "; ".join(notes))
        continue
    note(f"source   {conf['input']}" + (f", program {conf['program']}" if conf.get("program") else "") +
         (f", PIDs {conf['pids']}" if conf.get("pids") else "") +
         (f", then {', '.join(conf['backup_inputs'])}" if conf.get("backup_inputs") else ""))
    note(f"video    {conf['video'][0] if conf.get('video') else 'copied'}" +
         (f" on card {conf['gpu']}" if "gpu" in conf else " on the CPU" if conf.get("encoder") == "cpu" else ""))
    note(f"audio    {conf['audio'][0] if conf.get('audio') else 'copied'}")
    note(f"outputs  {', '.join(o['url'] for o in outs) or 'none'}")
    for n in notes:
        note(f"note     {n}")
    if dry:
        note("DRY RUN: not created")
        continue
    if outs:
        with open(os.path.join(chdir, name + ".outputs.json"), "w") as f:
            json.dump({"outputs": outs}, f, indent=2)
    api(f"/api/channels/{name}", "PUT", conf)
    note("created, switched off")
    done.append(name)

if not done and not chain_mode:
    raise SystemExit(0 if dry else 1)

# ---- --move: one channel at a time, Flussonic's stream off, ours on, checked ----
def is_hls(url):
    return bool(re.match(r"hlss?2?://", url or "") or re.match(r"https?://[^?#]*\.m3u8?([?#]|$)", url or "", re.I))

def run_pids(which, extra=(), ref_url=None, slow=False):
    env = dict(os.environ, CC3_CONFIG=cfg_path, CC3_BIN=binary, CC3_STATE=state_dir, DRY="1" if dry else "0")
    if ref_url:
        env["FLUSSONIC_REF_URL"] = ref_url
    if slow:
        # a playlist source gives nothing until its first segment is in: listened to for longer
        env.setdefault("PROBE_S", "25")
    env.setdefault("FLUSSONIC_HTTP", f"http://127.0.0.1:{http_port or 80}")
    sys.stdout.flush()
    return subprocess.run(["bash", pids_script, *which, *extra], env=env).returncode

def set_disabled(name, line):
    """Writes the stream's "disabled" line in Flussonic's config (None: no such line).
    Returns the line that was there (None: there was none)."""
    text = open(fconf, errors="surrogateescape").read().split("\n")
    at = next((i for i, l in enumerate(text) if re.match(r"\s*stream\s+" + re.escape(name) + r"\s*\{\s*$", l)), None)
    if at is None:
        raise SystemExit(f"ERROR: stream {name} is not in {fconf} any more")
    end = next(i for i in range(at + 1, len(text)) if text[i].strip() == "}")
    was = next((i for i in range(at + 1, end) if re.match(r"\s*disabled(\s+\w+)?\s*;\s*$", text[i])), None)
    old = text[was].strip() if was is not None else None
    if was is not None and line is None:
        del text[was]
    elif was is not None:
        text[was] = "  " + line
    elif line is not None:
        text.insert(at + 1, "  " + line)
    tmp = fconf + ".cc3-new"
    with open(tmp, "w", errors="surrogateescape") as f:
        f.write("\n".join(text))
    st = os.stat(fconf)
    os.chmod(tmp, st.st_mode & 0o7777)
    try:
        os.chown(tmp, st.st_uid, st.st_gid)
    except OSError:
        pass
    os.replace(tmp, fconf)
    return old

def reload_flussonic():
    p = subprocess.run(reload_cmd, shell=True, capture_output=True, text=True)
    if p.returncode != 0:
        note(f"'{reload_cmd}' answered {p.returncode}: {(p.stderr or p.stdout).strip()[-200:]}")
    return p.returncode == 0

def flussonic_sends(name):
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{http_port or 80}/{name}/mpegts", timeout=3) as f:
            return len(f.read(188 * 7)) > 0
    except Exception:
        return False

def probe(url, seconds=4):
    p = subprocess.run([binary, "probe", url, "--seconds", str(seconds)], capture_output=True, text=True, timeout=60)
    try:
        return json.loads(p.stdout)
    except ValueError:
        return {"ok": False, "error": (p.stderr or p.stdout).strip()[-160:] or "no answer"}

def check(name, conf, out_url):
    """None when what the channel sends is right, else what is wrong."""
    st = chan(name)
    if st.get("state") != "running":
        return f"the channel is {st.get('state')}" + (f" ({st['why']})" if st.get("why") else "")
    j = probe(out_url)
    progs = [g for g in j.get("programs", []) if g.get("streams")]
    if not j.get("ok") or not progs:
        return f"nothing usable at {out_url} ({j.get('error') or 'no programme'})"
    want_n = conf.get("service_id") or conf.get("program")
    pg = next((g for g in progs if g.get("number") == want_n), None)
    if not pg:
        return f"program {want_n} is not there (found {[g.get('number') for g in progs]})"
    if conf.get("pmt_pid") and pg.get("pmt_pid") != conf["pmt_pid"]:
        return f"PMT on PID {pg.get('pmt_pid')}, Flussonic had {conf['pmt_pid']}"
    if conf.get("ts_id") and j.get("ts_id") != conf["ts_id"]:
        return f"TS id {j.get('ts_id')}, Flussonic had {conf['ts_id']}"
    try:
        ref = json.load(open(os.path.join(state_dir, "flussonic-outputs", name + ".http.json")))
        ref = [g for g in ref.get("programs", []) if g.get("streams")][0]["streams"]
    except (OSError, ValueError, IndexError):
        return "the copy of Flussonic's identifiers is missing"
    got = {x["pid"]: x for x in pg["streams"]}
    for r in ref:
        g = got.get(r["pid"])
        if not g:
            return f"PID {r['pid']} ({r.get('kind')}) is missing"
        if g.get("kind") != r.get("kind"):
            return f"PID {r['pid']} is {g.get('kind')}, Flussonic had {r.get('kind')}"
        if r.get("codec") and g.get("codec") and g["codec"] != r["codec"]:
            return f"PID {r['pid']} is {g['codec']}, Flussonic had {r['codec']}"
    extra = sorted(set(got) - {r["pid"] for r in ref})
    if extra:
        return f"PIDs Flussonic did not send: {extra}"
    for x in pg["streams"]:
        if x.get("kind") in ("video", "audio") and not x.get("bitrate"):
            return f"no data on PID {x['pid']} ({x['kind']})"
        if x.get("cc_errors"):
            return f"{x['cc_errors']} CC errors on PID {x['pid']} in {j.get('seconds')} s"
    check.last = "program %s, PMT %s, TS id %s: %s; %.2f Mb/s" % (
        pg.get("number"), pg.get("pmt_pid"), j.get("ts_id"),
        ", ".join(f"{x['pid']} {x.get('codec') or x.get('kind')} {x.get('bitrate', 0) / 1000:.0f} kb/s" for x in pg["streams"]),
        (pg.get("bitrate") or 0) / 1e6)
    return None

# ---- --chain: the three stages of a channel moved together ----
def out_dev(url):
    """the interface this server sends that address out of (None: cannot tell)"""
    m = re.match(r"\w+://@?([\d.]+)", url)
    if not m:
        return None
    try:
        p = subprocess.run(["ip", "-o", "route", "get", m.group(1)], capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return None
    m = re.search(r"\bdev\s+(\S+)", p.stdout)
    return m.group(1) if m else None

def abr_address(name, like):
    """the ladder's own multicast address: one a channel, the same port on all (kept in a file)"""
    path = os.path.join(state_dir, "abr-addresses.json")
    try:
        book = json.load(open(path))
    except (OSError, ValueError):
        book = {}
    book.update(abr_address.dry)
    used = set(book.values())
    for f in os.listdir(chdir):
        if f.endswith(".outputs.json"):
            try:
                used |= {int(x) for x in re.findall(re.escape(ABR_BLOCK) + r"\.(\d+)\b", open(os.path.join(chdir, f)).read())}
            except OSError:
                pass
    n = book.get(name) or next((i for i in range(1, 255) if i not in used), None)
    if n is None:
        raise SystemExit(f"ERROR: no address left in {ABR_BLOCK}.x")
    abr_address.dry[name] = n
    if book.get(name) != n and not dry:
        book[name] = n
        os.makedirs(state_dir, exist_ok=True)
        json.dump(book, open(path, "w"), indent=1, sort_keys=True)
    dev = os.environ.get("ABR_IFACE") or out_dev(like)
    return f"udp://{ABR_BLOCK}.{n}:{ABR_PORT}" + (f"?iface={dev}" if dev else "")

abr_address.dry = {}

def put_channel(name, conf, outs):
    if name in have:
        st = chan(name)
        if (st.get("config") or {}).get("enabled", True):
            raise SystemExit(f"ERROR: caricoder3 already has a channel {name} that is switched on: nothing changed")
    with open(os.path.join(chdir, name + ".outputs.json"), "w") as f:
        json.dump({"outputs": outs}, f, indent=2)
    api(f"/api/channels/{name}", "PUT", dict(conf, enabled=False))
    have.add(name)

def settled(fn, secs):
    """None when fn() finds nothing wrong twice running within secs, else what was wrong last"""
    bad, good, t0 = "not checked", 0, time.time()
    time.sleep(3)
    while time.time() - t0 < secs and good < 2:
        bad = fn()
        good = 0 if bad else good + 1
        if bad:
            time.sleep(2)
    return None if good >= 2 else bad

def check_ladder(name, conf, url):
    st = chan(name)
    if st.get("state") != "running":
        return f"the channel is {st.get('state')}" + (f" ({st['why']})" if st.get("why") else "")
    j = probe(url, 5)
    progs = [g for g in j.get("programs", []) if g.get("streams")]
    if not j.get("ok") or not progs:
        return f"nothing usable at {url} ({j.get('error') or 'no programme'})"
    vids = [x for g in progs for x in g["streams"] if x.get("kind") == "video"]
    if len(vids) != len(conf["video"]):
        return f"{len(vids)} rendition(s) at {url}, {len(conf['video'])} wanted"
    for g in progs:
        for x in g["streams"]:
            if x.get("kind") in ("video", "audio") and not x.get("bitrate"):
                return f"no data on PID {x['pid']} ({x['kind']}) of program {g.get('number')}"
            if x.get("cc_errors"):
                return f"{x['cc_errors']} CC errors on PID {x['pid']} in {j.get('seconds')} s"
    top = next((g for g in progs if g.get("number") == conf.get("program")), progs[0])
    check_ladder.top = top.get("number")
    check_ladder.last = "; ".join("program %s %s %.0f kb/s" % (
        g.get("number"), next((f"{x['width']}x{x['height']}" for x in g["streams"] if x.get("width")), "video"),
        sum(x.get("bitrate", 0) for x in g["streams"] if x.get("kind") == "video") / 1000) for g in progs)
    return None

if chain_mode:
    if not os.path.exists(pids_script):
        raise SystemExit(f"ERROR: {pids_script} is not there. Run the caricoder3 installer, then this again.")
    backup, moved, table = None, [], []
    for name in names:
        say(f"{name}: the chain")
        if name not in streams:
            raise SystemExit(f"ERROR: Flussonic's config has no stream {name} ({fconf}). Stopped here.")
        c, why = chain_plan(name)
        if not c:
            note("NOT moved: " + "; ".join(why))
            say(f"stopped at {name}. Moved and checked: {', '.join(moved) or 'none'}")
            raise SystemExit(1)
        b, l, h = c["b"], c["l"], c["h"]
        # Flussonic's ac=N (so many audio channels): nothing to do when the source has no more than N;
        # with more, this is not moved, since nothing here folds them down the way Flussonic did
        want_ch = next((int(m.group(1)) for x in c["notes"] if (m := re.search(r"not carried over: ac=(\d+)$", x))), None)
        if want_ch:
            j = probe(c["cl"]["input"], 4)
            progs = [g for g in j.get("programs", []) if g.get("streams")]
            pg = next((g for g in progs if g.get("number") == c["cl"].get("program")),
                      progs[0] if progs and not c["cl"].get("program") else None)
            if progs and not pg:
                j = {"error": f"program {c['cl']['program']} is not in {c['cl']['input']} right now"}
            chans_in = [x.get("channels") for x in (pg or {}).get("streams", []) if x.get("kind") == "audio"]
            if not chans_in or not all(chans_in):
                note(f"NOT moved: Flussonic makes its sound {want_ch} channel(s) (ac={want_ch}) and the source's sound could not be read to see "
                     f"whether that matters ({j.get('error') or 'no channel count'})")
                say(f"stopped at {name}. Moved and checked: {', '.join(moved) or 'none'}")
                raise SystemExit(1)
            if max(chans_in) > want_ch:
                note(f"NOT moved: Flussonic folds its sound down to {want_ch} channel(s) (ac={want_ch}); the source has {max(chans_in)}, "
                     "and that is not done here yet (a later step)")
                say(f"stopped at {name}. Moved and checked: {', '.join(moved) or 'none'}")
                raise SystemExit(1)
            c["notes"] = [x for x in c["notes"] if not re.search(r"not carried over: ac=\d+$", x)]
            c["notes"].append(f"{b}: ac={want_ch} needs nothing here: the source's sound has {max(chans_in)} channel(s) already")
        l_url = abr_address(l, c["oh"][0]["url"])
        note(f"{b:22} " + (f"audio {c['cb']['audio'][0] if c['cb'].get('audio') else 'copied'}, picture copied -> " +
                            ", ".join(o["url"] for o in c["ob"]) if c["ob"] else "sends nowhere itself: not needed here, switched off with the others"))
        note(f"{l:22} {', '.join(c['cl']['video'])}" + (f" on card {c['cl']['gpu']}" if "gpu" in c["cl"] else " on the CPU") +
             f", audio {c['cl']['audio'][0] if c['cl'].get('audio') else 'copied'} -> {l_url}")
        note(f"{'':22} source {c['cl']['input']}" + (f", program {c['cl']['program']}" if c["cl"].get("program") else ""))
        note(f"{h:22} the ladder's first rendition, audio {c['ch']['audio'][0] if c['ch'].get('audio') else 'copied'} -> " +
             ", ".join(o["url"] for o in c["oh"]))
        for n in c["notes"]:
            note(f"note     {n}")
        if dry:
            note("DRY RUN: nothing created, Flussonic left as it is")
            continue
        for n in ([b] if c["ob"] else []) + [h]:
            if not flussonic_sends(n):
                raise SystemExit(f"ERROR: Flussonic does not send {n} right now: its identifiers cannot be read. Nothing changed. Stopped here.")
        # 1. the channels, switched off; the first stage's identifiers from what Flussonic sends
        if c["ob"]:
            put_channel(b, c["cb"], c["ob"])
            run_pids([b], ref_url=c["ob"][0]["url"])
            if not (chan(b).get("config") or {}).get("pmt_pid"):
                raise SystemExit(f"ERROR: {b}: its identifiers could not be copied (the reason is above). Flussonic left as it is. Stopped here.")
        put_channel(l, c["cl"], [{"id": "out1", "url": l_url}])
        put_channel(h, c["ch"], c["oh"])

        def undo(flussonic=None):
            for n in (h, l, b):
                if n in have:
                    api(f"/api/channels/{n}", "PUT", dict(chan(n).get("config") or {}, enabled=False))
            if flussonic:
                for n, old in flussonic.items():
                    set_disabled(n, old)
                reload_flussonic()
                note("put back: the three streams are on again in Flussonic, the channels here are off")
            else:
                note("the channels here are switched off again; Flussonic was not touched")
            say(f"stopped at {name}. Moved and checked: {', '.join(moved) or 'none'}")
            raise SystemExit(1)

        # 2. the ladder, on its own address, while Flussonic still does everything
        api(f"/api/channels/{l}", "PUT", dict(c["cl"], enabled=True))
        note(f"{l}: started beside Flussonic's (its address is its own)")
        bad = settled(lambda: check_ladder(l, c["cl"], l_url), 60)
        if bad:
            note(f"WRONG: {l}: {bad}")
            undo()
        note(f"{l}: checked at {l_url}: {check_ladder.last}")
        # 3. the hotel version: reads the ladder's first rendition; its identifiers from what Flussonic sends
        api(f"/api/channels/{h}", "PUT", dict(c["ch"], program=check_ladder.top, enabled=False))
        run_pids([h], ref_url=c["oh"][0]["url"])
        conf_h = chan(h).get("config") or {}
        if not conf_h.get("pmt_pid"):
            note(f"WRONG: {h}: its identifiers could not be copied (the reason is above)")
            undo()
        conf_b = (chan(b).get("config") or {}) if c["ob"] else None
        # 4. Flussonic's three off, ours on
        if backup is None:
            backup = fconf + time.strftime(".cc3-%Y%m%d-%H%M%S")
            shutil.copy2(fconf, backup)
            note(f"Flussonic's config copied to {backup}")
        was = {n: set_disabled(n, "disabled;") for n in (b, l, h)}
        reload_flussonic()
        t0 = time.time()
        while (flussonic_sends(h) or flussonic_sends(b)) and time.time() - t0 < 20:
            time.sleep(1)
        if flussonic_sends(h) or flussonic_sends(b):
            note("WRONG: Flussonic still sends 20 s after its config was changed and reloaded")
            undo(was)
        note(f"Flussonic's {b}, {l} and {h} are off ({time.time() - t0:.0f} s)")
        if conf_b:
            api(f"/api/channels/{b}", "PUT", dict(conf_b, enabled=True))
        api(f"/api/channels/{h}", "PUT", dict(conf_h, enabled=True))
        note(f"switched on: {', '.join(([b] if conf_b else []) + [h])}")
        for n, cf, url in ([(b, conf_b, c["ob"][0]["url"])] if conf_b else []) + [(h, conf_h, c["oh"][0]["url"])]:
            bad = settled(lambda: check(n, cf, url), 45)
            if bad:
                note(f"WRONG: {n}: {bad}")
                undo(was)
            note(f"{n}: checked at {url}: {check.last}")
        bad = check_ladder(l, c["cl"], l_url)
        if bad:
            note(f"WRONG: {l}: {bad}")
            undo(was)
        moved.append(name)
        table.append((l, l_url.split("?")[0], len(c["cl"]["video"])))
    if dry:
        raise SystemExit(0)
    say(f"moved and checked: {', '.join(moved) or 'none'}")
    for l, url, n in table:
        note(f"ladder {l:22} {url}   {n} renditions, one program each")
    if backup:
        say(f"Flussonic's config before this: {backup}")
    raise SystemExit(0)

if udp_ids:
    try:
        u_prog, u_pmt, u_ts = (int(x) for x in os.environ.get("UDP_IDS", "1000:1000:1").split(":"))
    except ValueError:
        raise SystemExit("ERROR: UDP_IDS is PROGRAM:PMT:TSID, three numbers")
    fixed, failed = [], []
    for name in done:
        say(f"{name}: program {u_prog}, PMT PID {u_pmt}, TS id {u_ts}")
        full = chan(name)
        conf = full.get("config") or {}
        try:
            out_url = json.load(open(os.path.join(chdir, name + ".outputs.json")))["outputs"][0]["url"]
        except (OSError, ValueError, LookupError):
            note("the channel has no output: left as it is")
            failed.append(name)
            continue
        if not (conf.get("enabled", True) and full.get("state") == "running"):
            note("the channel is not running: left as it is (--move gives it the right ones when it is moved)")
            continue
        new = dict(conf, service_id=u_prog, pmt_pid=u_pmt, ts_id=u_ts)
        if new == conf:
            note("it has them already: only checked")
        elif dry:
            note(f"DRY RUN: would change program {conf.get('service_id')} -> {u_prog}, PMT PID {conf.get('pmt_pid')} -> {u_pmt}, "
                 f"TS id {conf.get('ts_id')} -> {u_ts}, and listen to {out_url}")
            continue
        else:
            note(f"was program {conf.get('service_id')}, PMT PID {conf.get('pmt_pid')}, TS id {conf.get('ts_id')}")
            api(f"/api/channels/{name}", "PUT", new)
        bad, good, t0 = "not checked", 0, time.time()
        time.sleep(3)
        while time.time() - t0 < 45 and good < 2:
            bad = check(name, new, out_url)
            good = 0 if bad else good + 1
            if bad:
                time.sleep(2)
        if good >= 2:
            note(f"checked at {out_url}: {check.last}")
            fixed.append(name)
            continue
        note(f"WRONG: {bad}")
        if new != conf:
            api(f"/api/channels/{name}", "PUT", conf)
            note("its previous settings are back")
        failed.append(name)
    say(f"right and checked: {', '.join(fixed) or 'none'}" + (f"; NOT right: {', '.join(failed)}" if failed else ""))
    raise SystemExit(1 if failed else 0)

if move:
    if not os.path.exists(pids_script):
        raise SystemExit(f"ERROR: {pids_script} is not there. Run the caricoder3 installer, then this again.")
    backup = None
    moved, skipped = [], []
    for name in done:
        say(f"{name}: moving")
        full = chan(name)
        conf = full.get("config") or {}
        try:
            out_url = json.load(open(os.path.join(chdir, name + ".outputs.json")))["outputs"][0]["url"]
        except (OSError, ValueError, LookupError):
            note("the channel has no output: NOT moved")
            skipped.append(name)
            continue
        # While Flussonic still sends it and the channel is off: its identifiers are
        # taken (again) from what Flussonic puts on the output address itself.
        if not dry and not (conf.get("enabled", True) and full.get("state") == "running") and flussonic_sends(name):
            run_pids([name], ref_url=out_url, slow=is_hls(conf.get("input")))
            full = chan(name)
            conf = full.get("config") or {}
        elif not conf.get("pmt_pid"):
            run_pids([name])
            full = chan(name)
            conf = full.get("config") or {}
        if not conf.get("pmt_pid"):
            note("its identifiers could not be copied (the reason is above): NOT moved, Flussonic left as it is")
            skipped.append(name)
            continue
        if dry:
            note(f"DRY RUN: would switch {name} off in Flussonic, switch the channel on and listen to {out_url}")
            continue
        already = conf.get("enabled", True) and full.get("state") == "running"
        old, old_base = "unchanged", None
        if already:
            note("the channel is running already: only checked")
        else:
            if flussonic_sends(name):
                if backup is None:
                    backup = fconf + time.strftime(".cc3-%Y%m%d-%H%M%S")
                    shutil.copy2(fconf, backup)
                    note(f"Flussonic's config copied to {backup}")
                old = set_disabled(name, "disabled;")
                if COLLAPSE.get(name):
                    old_base = set_disabled(COLLAPSE[name], "disabled;")
                    note(f"{COLLAPSE[name]} (its source in Flussonic) is switched off with it")
                reload_flussonic()
                t0 = time.time()
                while flussonic_sends(name) and time.time() - t0 < 20:
                    time.sleep(1)
                if flussonic_sends(name):
                    set_disabled(name, old)
                    if COLLAPSE.get(name):
                        set_disabled(COLLAPSE[name], old_base)
                    reload_flussonic()
                    raise SystemExit(f"ERROR: Flussonic still sends {name} 20 s after its config was changed and reloaded: "
                                     "the line is put back, nothing was switched. Stopped here.")
                note(f"Flussonic's stream is off ({time.time() - t0:.0f} s)")
            else:
                note("Flussonic does not send it (already off there)")
            api(f"/api/channels/{name}", "PUT", dict(conf, enabled=True))
            note("channel switched on")
        # what it sends: right within 45 s (a playlist source: 100 s, its first segment has to come), on two listens in a row
        bad, good, t0 = "not checked", 0, time.time()
        time.sleep(3)
        while time.time() - t0 < (100 if is_hls(conf.get("input")) else 45) and good < 2:
            bad = check(name, conf, out_url)
            good = 0 if bad else good + 1
            if bad:
                time.sleep(2)
        if good >= 2:
            note(f"checked at {out_url}: {check.last}")
            moved.append(name)
            continue
        note(f"WRONG: {bad}")
        if not already:
            api(f"/api/channels/{name}", "PUT", dict(conf, enabled=False))
            if old != "unchanged":
                set_disabled(name, old)
                if COLLAPSE.get(name):
                    set_disabled(COLLAPSE[name], old_base)
                reload_flussonic()
                note("put back: the channel is off, the stream is on again in Flussonic")
            else:
                note("the channel is switched off again (Flussonic's stream was off before this and still is)")
        say(f"stopped at {name}. Moved and checked: {', '.join(moved) or 'none'}" +
            (f"; not tried: {', '.join(done[done.index(name) + 1:])}" if done.index(name) + 1 < len(done) else ""))
        raise SystemExit(1)
    say(f"moved and checked: {', '.join(moved) or 'none'}" + (f"; NOT moved: {', '.join(skipped)}" if skipped else ""))
    if backup:
        say(f"Flussonic's config before this: {backup}")
    raise SystemExit(1 if skipped else 0)

if not os.path.exists(pids_script):
    raise SystemExit(f"ERROR: {pids_script} is not there: the identifiers were not copied. Run the caricoder3 installer, then this again.")
env = dict(os.environ, CC3_CONFIG=cfg_path, DRY="1" if dry else "0")
env.setdefault("FLUSSONIC_HTTP", f"http://127.0.0.1:{http_port or 80}")
sys.stdout.flush()
rc = subprocess.run(["bash", pids_script, *done, *(["--start"] if start else [])], env=env).returncode
if rc == 0 and not start and not dry:
    ready = []
    for n in done:
        full = api(f"/api/channels/{n}")
        if ((full.get("channel") or full).get("config") or {}).get("pmt_pid"):
            ready.append(n)
        else:
            say(f"{n}: its identifiers were NOT copied (the reason is above). Do not switch it over yet: run this for {n} again")
    if ready:
        say("next: switch " + ", ".join(ready) + " off in Flussonic, then run this again with: " + " ".join(ready) + " --start")
raise SystemExit(rc)
PY
