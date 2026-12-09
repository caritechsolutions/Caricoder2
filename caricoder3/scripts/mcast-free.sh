#!/bin/bash
# Is a block of multicast addresses free on this network?
# (read only: joins each address for a while and listens)
#   curl -fsSL .../scripts/mcast-free.sh | sudo bash -s -- 224.200.1 [SECONDS]
# Joins A.B.C.1 to A.B.C.254 on every network interface of this server
# (so the switch sends whatever anyone transmits to them, IGMP snooping or
# not) and listens on every port for SECONDS (default 20). Says which
# addresses carried traffic: from whom, to which port, how many packets.
# What it cannot see: a sender that is switched off right now, or one on a
# network this server is not connected to.
# Exit status: 0 the block is quiet, 1 something uses it, 2 could not run.
set -u
BLOCK=${1:-}; SECS=${2:-20}
echo "$BLOCK" | grep -Eq '^2(2[4-9]|3[0-9])\.[0-9]{1,3}\.[0-9]{1,3}$' || { echo "usage: ... | sudo bash -s -- A.B.C [SECONDS]   (the first three numbers, 224 to 239)" >&2; exit 2; }
IFADDRS=${MF_IFADDRS:-$(ip -4 -o addr show 2>/dev/null | awk '$2 != "lo" {split($4, a, "/"); print $2 "=" a[1]}' | tr '\n' ' ')}
exec python3 - "$BLOCK" "$SECS" $IFADDRS <<'PY'
import select, socket, struct, sys, time

block, secs = sys.argv[1], float(sys.argv[2])
ifs = [a.split("=", 1) for a in sys.argv[3:]]
if not ifs:
    raise SystemExit("no network interface with an address found")
try:
    raw = socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_UDP)
except PermissionError:
    raise SystemExit("this needs root (sudo)")
raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16 << 20)
groups = [f"{block}.{i}" for i in range(1, 255)]
socks, joined, refused = [], 0, 0
for name, addr in ifs:
    for at in range(0, len(groups), 20):            # a socket may join 20 groups
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        for g in groups[at:at + 20]:
            try:
                s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(g) + socket.inet_aton(addr))
                joined += 1
            except OSError:
                refused += 1
        socks.append(s)
print(f"Joined {block}.1 to {block}.254 on {', '.join(n for n, _ in ifs)}; listening for {secs:.0f} s ...", flush=True)
if refused:
    print(f"  ({refused} joins were refused by the system: those addresses were not listened to)")
seen, want = {}, socket.inet_aton(block + ".0")[:3]
end = time.time() + secs
while time.time() < end:
    if not select.select([raw], [], [], 0.5)[0]:
        continue
    d = raw.recv(65535)
    ihl = (d[0] & 15) * 4
    if len(d) < ihl + 8 or d[16:19] != want:
        continue
    key = (socket.inet_ntoa(d[16:20]), struct.unpack("!H", d[ihl + 2:ihl + 4])[0], socket.inet_ntoa(d[12:16]))
    seen[key] = seen.get(key, 0) + 1
print()
if not seen:
    print(f"RESULT: {block}.1 to {block}.254 is quiet: nothing was sent to any of them in {secs:.0f} s.")
    sys.exit(0)
print("In use:")
for (g, port, src), n in sorted(seen.items(), key=lambda x: tuple(map(int, x[0][0].split("."))) + (x[0][1],)):
    print(f"    {g}:{port:<6} from {src:<16} {n} packets")
used = sorted({k[0] for k in seen}, key=lambda g: int(g.split(".")[3]))
print(f"\nRESULT: {len(used)} address(es) of {block}.x carry traffic: not free as a whole.")
sys.exit(1)
PY
