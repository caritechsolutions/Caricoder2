#!/bin/bash
# Is this server losing incoming packets right now, and on which streams?
# (read only: reads the kernel's counters twice and compares them)
#   curl -fsSL .../scripts/packet-loss.sh | sudo bash -s -- [SECONDS]
# The counters on the Server page run since the server started: a large
# number may be old. This takes them at the start and the end of SECONDS
# (default 60) and reports what was lost in between:
#   - by each network card, for want of room on the card
#   - by the server as a whole, because a program did not read its UDP
#     socket fast enough (socket buffer full)
#   - and by which sockets: address and port, the program, and the channel
#     when it is one of caricoder3's
# Exit status: 0 nothing lost, 1 something lost, 2 could not run.
set -u
SECS=${1:-60}
case "$SECS" in ''|*[!0-9]*) echo "usage: ... | sudo bash -s -- [SECONDS]" >&2; exit 2;; esac
[ "$SECS" -ge 1 ] || { echo "SECONDS must be 1 or more" >&2; exit 2; }
exec python3 - "$SECS" <<'PY'
import glob, os, socket, struct, sys, time

secs = int(sys.argv[1])
PROC = os.environ.get("PL_PROC", "/proc")          # for the test
SYS = os.environ.get("PL_SYS", "/sys")

def cards():
    out = {}
    for d in glob.glob(SYS + "/class/net/*"):
        name = os.path.basename(d)
        if name == "lo":
            continue
        n = 0
        for k in ("rx_missed_errors", "rx_fifo_errors"):
            try:
                n += int(open(f"{d}/statistics/{k}").read())
            except (OSError, ValueError):
                pass
        out[name] = n
    return out

def udp_total():
    try:
        rows = [l.split() for l in open(PROC + "/net/snmp") if l.startswith("Udp:")]
    except OSError:
        return None
    if len(rows) < 2:
        return None
    row = dict(zip(rows[0][1:], rows[1][1:]))
    return {k: int(row.get(k, 0)) for k in ("InDatagrams", "RcvbufErrors", "InErrors")}

def v4(hexaddr):
    if len(hexaddr) == 8:
        return socket.inet_ntoa(struct.pack("<I", int(hexaddr, 16)))
    words = [hexaddr[i:i + 8] for i in range(0, 32, 8)]
    if words[:2] == ["00000000", "00000000"] and words[2] in ("FFFF0000", "00000000"):
        a = socket.inet_ntoa(struct.pack("<I", int(words[3], 16)))
        return "any address" if a == "0.0.0.0" else a
    return "an IPv6 address"

def sockets():
    out = {}
    for f in ("udp", "udp6"):
        try:
            lines = open(f"{PROC}/net/{f}").read().splitlines()[1:]
        except OSError:
            continue
        for l in lines:
            p = l.split()
            if len(p) < 13:
                continue
            addr, port = p[1].rsplit(":", 1)
            a = v4(addr)
            out[int(p[9])] = ("any address" if a == "0.0.0.0" else a, int(port, 16), int(p[-1]))
    return out                                       # inode: (address, port, drops)

def owners(inodes):
    want = {f"socket:[{i}]" for i in inodes}
    out = {}
    if not want:
        return out
    for d in glob.glob(PROC + "/[0-9]*"):
        try:
            fds = os.listdir(d + "/fd")
        except OSError:
            continue
        for fd in fds:
            try:
                t = os.readlink(f"{d}/fd/{fd}")
            except OSError:
                continue
            if t in want and t not in out:
                try:
                    comm = open(d + "/comm").read().strip()
                    args = open(d + "/cmdline", "rb").read().split(b"\0")
                except OSError:
                    comm, args = "?", []
                args = [a.decode("utf-8", "replace") for a in args]
                chan = args[args.index("--name") + 1] if "--name" in args[:-1] else ""
                out[t] = (comm, os.path.basename(d), chan)
    return out

c0, u0, s0, t0 = cards(), udp_total(), sockets(), time.time()
if u0 is None:
    raise SystemExit("cannot read the kernel's UDP counters (/proc/net/snmp)")
print(f"Watching for {secs} s ...", flush=True)
time.sleep(secs)
c1, u1, s1 = cards(), udp_total(), sockets()
took = time.time() - t0
lost = False

print(f"\nIn the last {took:.0f} s:")
print("  Network cards (no room on the card):")
for name in sorted(c1):
    d = c1[name] - c0.get(name, c1[name])
    lost |= d > 0
    print(f"    {name:<12} {d:>10} lost      ({c1[name]} since the server started)")
got = u1["InDatagrams"] - u0["InDatagrams"]
d = u1["RcvbufErrors"] - u0["RcvbufErrors"]
lost |= d > 0
share = f", {100.0 * d / (got + d):.3f}% of what arrived" if d > 0 and got + d > 0 else ""
print("  UDP, socket buffers full (a program did not read fast enough):")
print(f"    {d:>10} lost of {got + d} packets{share}      ({u1['RcvbufErrors']} since the server started)")

rows = []
for ino, (addr, port, drops) in s1.items():
    d = drops - s0[ino][2] if ino in s0 else drops
    if d > 0:
        rows.append((d, addr, port, ino, drops))
rows.sort(reverse=True)
who = owners([r[3] for r in rows])
print("  Sockets that lost packets:")
if not rows:
    print("    none")
for d, addr, port, ino, drops in rows[:40]:
    comm, pid, chan = who.get(f"socket:[{ino}]", ("?", "?", ""))
    name = f"{comm} (pid {pid})" + (f", channel {chan}" if chan else "")
    print(f"    {d:>10} lost   {addr}:{port:<6} {name}   ({drops} since the socket opened)")
if len(rows) > 40:
    print(f"    ... and {len(rows) - 40} more sockets")

print()
if lost or rows:
    print("RESULT: packets are being lost now.")
    sys.exit(1)
print("RESULT: nothing lost while watching. The numbers on the Server page are from earlier.")
PY
