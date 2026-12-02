#!/usr/bin/env bash
#
# caripack installer (CMAF packager and timeshift recorder)
# Copyright (c) 2026 CariTech Solutions
#
#   curl -fsSL "https://raw.githubusercontent.com/caritechsolutions/Caricoder2/claude/caricoder3-stage2/caripack/install.sh?$(date +%s)" | sudo bash
#
# Options go after "bash -s --":
#   ... | sudo bash -s -- --branch NAME     install from another branch
#   ... | sudo bash -s -- --dir /data/tv    where recordings are kept (first install only)
#
# What it does, in this order:
#   1. installs gcc, make and the OpenSSL headers if they are missing (apt)
#   2. downloads the source (no git needed) and builds it in a scratch copy
#   3. only if the build succeeded: installs /usr/local/bin/caripack
#   4. first install only: creates the caripack user, the recordings folder,
#      /etc/caripack/caripack.conf (with no channels) and the service
#   5. starts the service, or restarts it on an upgrade, and checks it answers
#
# An upgrade never touches the configuration or the recordings. Restarting
# leaves a few seconds' break in each channel's recording, marked as such.
set -euo pipefail

REPO="caritechsolutions/Caricoder2"
BRANCH="${CARIPACK_BRANCH:-claude/caricoder3-stage2}"
PREFIX="${PREFIX:-/usr/local}"
ETC="${CARIPACK_ETC:-/etc/caripack}"
DATA="/var/lib/caripack"
UNIT_DIR="${CARIPACK_UNIT_DIR:-/etc/systemd/system}"
NO_SERVICE="${CARIPACK_NO_SERVICE:-0}"       # for testing the installer itself
SRC_TARBALL="${CARIPACK_TARBALL:-}"          # a local source tarball, for testing
WORK=""

say() { printf '\n== %s\n' "$*"; }
die() { printf '\nERROR: %s\n' "$*" >&2; exit 1; }
cleanup() { [ -n "$WORK" ] && rm -rf "$WORK"; }
trap cleanup EXIT

while [ $# -gt 0 ]; do
    case "$1" in
        --branch) [ $# -ge 2 ] || die "--branch needs a name"; BRANCH="$2"; shift ;;
        --dir)    [ $# -ge 2 ] || die "--dir needs a folder"; DATA="$2"; shift ;;
        *) die "unknown option: $1" ;;
    esac
    shift
done

[ "$(id -u)" = "0" ] || [ "$NO_SERVICE" = "1" ] || die "run this with sudo"
say "caripack installer (branch: $BRANCH)"

if [ "$NO_SERVICE" != "1" ]; then
    need=""
    command -v gcc >/dev/null 2>&1 || need="$need gcc"
    command -v make >/dev/null 2>&1 || need="$need make"
    command -v curl >/dev/null 2>&1 || need="$need curl"
    [ -e /usr/include/openssl/evp.h ] || need="$need libssl-dev"
    if [ -n "$need" ]; then
        say "Installing:$need"
        command -v apt-get >/dev/null 2>&1 || die "this installer uses apt; install these yourself:$need"
        apt-get update -q </dev/null
        DEBIAN_FRONTEND=noninteractive apt-get install -y -q $need </dev/null
    fi
fi

say "Downloading and building"
WORK=$(mktemp -d)
if [ -n "$SRC_TARBALL" ]; then
    cp "$SRC_TARBALL" "$WORK/src.tar.gz"
else
    curl -fsSL --retry 3 -o "$WORK/src.tar.gz" "https://codeload.github.com/$REPO/tar.gz/refs/heads/$BRANCH" </dev/null ||
        die "download failed (is the branch name '$BRANCH' right?)"
fi
mkdir "$WORK/src"
tar -xzf "$WORK/src.tar.gz" -C "$WORK/src" --strip-components=1
[ -f "$WORK/src/caripack/Makefile" ] || die "this branch has no caripack in it"
make -C "$WORK/src/caripack" -j"$(nproc)" >"$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; die "the build failed; nothing was changed"; }
NEW_VERSION=$("$WORK/src/caripack/caripack" --version)
OLD_VERSION=$("$PREFIX/bin/caripack" --version 2>/dev/null || echo "none")
echo "built: $NEW_VERSION   (installed before: $OLD_VERSION)"

say "Installing"
install -D -m 0755 "$WORK/src/caripack/caripack" "$PREFIX/bin/caripack"

FIRST=0
if [ ! -f "$ETC/caripack.conf" ]; then
    FIRST=1
    mkdir -p "$ETC"
    cat > "$ETC/caripack.conf" <<CONF
# caripack: one setting per line. Restart the service after changing it:
#   systemctl restart caripack

dir $DATA
port 8560
bind 0.0.0.0
# The status page and its numbers have a port of their own (port + 1 unless set here).
# Keep it inside your network: never point a proxy or a port forward at it.
admin_port 8561

# One line per channel:
#   channel NAME INPUT [hours=24] [chunk=4] [encrypt=yes]
# NAME   letters, digits, - and _ ; it is part of the stream's address
# INPUT  the channel's stream from caricoder3 with all its renditions,
#        for example udp://239.10.10.1:5000 (add ?iface=eth1 to choose the interface)
# hours  how far back viewers can go
#
# channel example udp://239.10.10.1:5000 hours=24
CONF
    echo "wrote $ETC/caripack.conf (no channels yet)"
else
    echo "kept $ETC/caripack.conf"
    d=$(sed -n 's/^[[:space:]]*dir[[:space:]]\+//p' "$ETC/caripack.conf" | head -1)
    [ -n "$d" ] && DATA="$d"
fi

if [ "$NO_SERVICE" = "1" ]; then
    mkdir -p "$DATA"
    echo "(service steps skipped)"
    exit 0
fi

id caripack >/dev/null 2>&1 || useradd --system --home-dir "$DATA" --shell /usr/sbin/nologin caripack
mkdir -p "$DATA"
chown caripack:caripack "$DATA"
chown -R root:caripack "$ETC"; chmod 0750 "$ETC"; chmod 0640 "$ETC/caripack.conf"
install -D -m 0644 "$WORK/src/caripack/systemd/caripack.service" "$UNIT_DIR/caripack.service"
systemctl daemon-reload
systemctl enable caripack >/dev/null 2>&1 || true

say "Starting"
systemctl restart caripack
PORT=$(sed -n 's/^[[:space:]]*port[[:space:]]\+//p' "$ETC/caripack.conf" | head -1); PORT="${PORT:-8560}"
ADMIN=$(sed -n 's/^[[:space:]]*admin_port[[:space:]]\+//p' "$ETC/caripack.conf" | head -1); ADMIN="${ADMIN:-$((PORT + 1))}"
ok=0
for _ in $(seq 1 20); do
    if curl -fsS "http://127.0.0.1:$PORT/health" >/dev/null 2>&1 && curl -fsS "http://127.0.0.1:$ADMIN/status" >/dev/null 2>&1; then ok=1; break; fi
    sleep 0.5
done
if [ "$ok" != "1" ]; then
    journalctl -u caripack -n 20 --no-pager || true
    die "caripack did not answer on ports $PORT and $ADMIN; see the log lines above"
fi

say "Done: $NEW_VERSION is running"
ADDR=$(hostname -I 2>/dev/null | awk '{print $1}'); ADDR="${ADDR:-127.0.0.1}"
echo "  status page http://$ADDR:$ADMIN/   (your network only; numbers: curl -s http://127.0.0.1:$ADMIN/status)"
echo "  streams     port $PORT (the only port a proxy should be pointed at)"
echo "  channels    $ETC/caripack.conf   (then: systemctl restart caripack)"
echo "  recordings  $DATA"
echo "  log         journalctl -u caripack -f"
[ "$FIRST" = "1" ] && echo "No channels are set up yet: add a channel line to the configuration."
exit 0
