#!/usr/bin/env bash
#
# cariedge installer (the edge: token check, cache, HTTPS)
# Copyright (c) 2026 CariTech Solutions
#
# First install: copy the command from the middleware's Edges page (it carries the
# edge's number and secret). It has this shape:
#
#   curl -fsSL "https://raw.githubusercontent.com/caritechsolutions/Caricoder2/claude/caricoder3-stage2/cariedge/install.sh?$(date +%s)" | \
#     sudo bash -s -- --middleware https://tv.example.com --id 1 --secret SECRET --origin http://10.0.0.5:8560
#
# Upgrade (keeps the configuration and the cache): the same command with no options
#
#   curl -fsSL ".../cariedge/install.sh?$(date +%s)" | sudo bash
#
# Options (first install):
#   --middleware URL   the middleware this edge belongs to (required)
#   --id N --secret S  from the middleware's Edges page (required)
#   --origin URL       the packager, for the edge that sits beside it. Leave out for
#                      an edge elsewhere: the middleware tells it which edge to fetch from.
#   --port N           HTTPS port for viewers (default 8843); the status page is on N+1
#   --cache-gb N       the most the cache may hold (default: 70% of the free space)
#   --keep-hours N     nothing is kept longer (default 48)
#   --name NAME        shown on status pages (default: the host name)
#   --branch NAME      install from another branch
#
# What it does: installs gcc, make and the OpenSSL headers if missing; downloads and
# builds; only if that worked installs /usr/local/bin/cariedge; on a first install
# creates the cariedge user, /var/lib/cariedge, /etc/cariedge/cariedge.conf and the
# service; starts or restarts it and checks that it answers.
set -euo pipefail

REPO="caritechsolutions/Caricoder2"
BRANCH="${CARIEDGE_BRANCH:-claude/caricoder3-stage2}"
PREFIX="${PREFIX:-/usr/local}"
ETC="${CARIEDGE_ETC:-/etc/cariedge}"
DATA="${CARIEDGE_DATA:-/var/lib/cariedge}"
UNIT_DIR="${CARIEDGE_UNIT_DIR:-/etc/systemd/system}"
NO_SERVICE="${CARIEDGE_NO_SERVICE:-0}"       # for testing the installer itself
SRC_TARBALL="${CARIEDGE_TARBALL:-}"          # a local source tarball, for testing
MW=""; ID=""; SECRET=""; ORIGIN=""; PORT="8843"; CACHE_GB=""; KEEP="48"; NAME="$(hostname -s 2>/dev/null || echo edge)"
WORK=""

say() { printf '\n== %s\n' "$*"; }
die() { printf '\nERROR: %s\n' "$*" >&2; exit 1; }
cleanup() { [ -n "$WORK" ] && rm -rf "$WORK"; }
trap cleanup EXIT

while [ $# -gt 0 ]; do
    [ $# -ge 2 ] || die "$1 needs a value"
    case "$1" in
        --branch) BRANCH="$2" ;;
        --middleware) MW="${2%/}" ;;
        --id) ID="$2" ;;
        --secret) SECRET="$2" ;;
        --origin) ORIGIN="${2%/}" ;;
        --port) PORT="$2" ;;
        --cache-gb) CACHE_GB="$2" ;;
        --keep-hours) KEEP="$2" ;;
        --name) NAME="$2" ;;
        *) die "unknown option: $1" ;;
    esac
    shift 2
done

[ "$(id -u)" = "0" ] || [ "$NO_SERVICE" = "1" ] || die "run this with sudo"
FIRST=0
[ -f "$ETC/cariedge.conf" ] || FIRST=1
if [ "$FIRST" = "1" ]; then
    [ -n "$MW" ] && [ -n "$ID" ] && [ -n "$SECRET" ] ||
        die "first install: --middleware, --id and --secret are needed (copy the command from the middleware's Edges page)"
    case "$MW" in http://*|https://*) ;; *) die "--middleware must start with https:// (or http://)" ;; esac
    case "$PORT" in ''|*[!0-9]*) die "--port must be a number" ;; esac
fi
say "cariedge installer (branch: $BRANCH)"

if [ "$NO_SERVICE" != "1" ]; then
    need=""
    command -v gcc >/dev/null 2>&1 || need="$need gcc"
    command -v make >/dev/null 2>&1 || need="$need make"
    command -v curl >/dev/null 2>&1 || need="$need curl"
    [ -e /usr/include/openssl/ssl.h ] || need="$need libssl-dev"
    [ -e /etc/ssl/certs/ca-certificates.crt ] || need="$need ca-certificates"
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
[ -f "$WORK/src/cariedge/Makefile" ] || die "this branch has no cariedge in it"
make -C "$WORK/src/cariedge" -j"$(nproc)" >"$WORK/build.log" 2>&1 || { tail -30 "$WORK/build.log"; die "the build failed; nothing was changed"; }
NEW_VERSION=$("$WORK/src/cariedge/cariedge" --version)
OLD_VERSION=$("$PREFIX/bin/cariedge" --version 2>/dev/null || echo "none")
echo "built: $NEW_VERSION   (installed before: $OLD_VERSION)"

say "Installing"
install -D -m 0755 "$WORK/src/cariedge/cariedge" "$PREFIX/bin/cariedge"
if [ "$NO_SERVICE" != "1" ]; then
    id cariedge >/dev/null 2>&1 || useradd --system --no-create-home --shell /usr/sbin/nologin cariedge
fi
if [ "$FIRST" = "1" ]; then
    mkdir -p "$ETC" "$DATA"
    if [ -z "$CACHE_GB" ]; then
        free_kb=$(df -Pk "$DATA" | awk 'NR==2 {print $4}')
        CACHE_GB=$(( free_kb * 7 / 10 / 1048576 ))
        [ "$CACHE_GB" -ge 1 ] || CACHE_GB=1
    fi
    {
        echo "# cariedge: one setting per line. Restart the service after changing it:"
        echo "#   systemctl restart cariedge"
        echo
        echo "name $NAME"
        echo "port $PORT"
        echo "# The status page has a port of its own (port + 1). Keep it inside your network."
        echo "admin_port $((PORT + 1))"
        echo "bind 0.0.0.0"
        echo "cache_dir $DATA"
        echo "cache_gb $CACHE_GB"
        echo "keep_hours $KEEP"
        echo "middleware $MW"
        echo "edge_id $ID"
        echo "edge_secret $SECRET"
        if [ -n "$ORIGIN" ]; then
            echo "# this edge sits beside the packager and fetches from it"
            echo "origin $ORIGIN"
        else
            echo "# no origin: the middleware names the edge this one fetches from"
        fi
        echo "# kept up to date by the middleware once it has a certificate for the edges"
        echo "cert $ETC/cert.pem"
        echo "key $ETC/key.pem"
    } > "$ETC/cariedge.conf"
    echo "wrote $ETC/cariedge.conf"
else
    echo "kept $ETC/cariedge.conf"
fi
if [ "$NO_SERVICE" = "1" ]; then
    echo "installed (no service: test mode)"
    exit 0
fi
d=$(sed -n 's/^[[:space:]]*cache_dir[[:space:]]\+//p' "$ETC/cariedge.conf" | head -1); DATA="${d:-$DATA}"
mkdir -p "$DATA"
chown -R cariedge:cariedge "$DATA"
# the edge writes the certificate it is sent into this folder
chown -R cariedge:cariedge "$ETC"; chmod 0750 "$ETC"; chmod 0600 "$ETC/cariedge.conf"
install -D -m 0644 "$WORK/src/cariedge/systemd/cariedge.service" "$UNIT_DIR/cariedge.service"
systemctl daemon-reload
systemctl enable cariedge >/dev/null 2>&1 || true

say "Starting"
systemctl restart cariedge
PORT=$(sed -n 's/^[[:space:]]*port[[:space:]]\+//p' "$ETC/cariedge.conf" | head -1); PORT="${PORT:-8843}"
ADMIN=$(sed -n 's/^[[:space:]]*admin_port[[:space:]]\+//p' "$ETC/cariedge.conf" | head -1); ADMIN="${ADMIN:-$((PORT + 1))}"
ok=0
for _ in $(seq 1 20); do
    if curl -fsS "http://127.0.0.1:$ADMIN/status" >"$WORK/status.json" 2>/dev/null; then ok=1; break; fi
    sleep 0.5
done
if [ "$ok" != "1" ]; then
    journalctl -u cariedge -n 20 --no-pager || true
    die "cariedge did not answer on port $ADMIN; see the log lines above"
fi
# has the middleware answered? (it hands over the signing keys)
keys=0
for _ in $(seq 1 16); do
    curl -fsS "http://127.0.0.1:$ADMIN/status" >"$WORK/status.json" 2>/dev/null || true
    keys=$(sed -n 's/.*"keys":\([0-9]*\).*/\1/p' "$WORK/status.json"); keys="${keys:-0}"
    [ "$keys" -gt 0 ] && break
    sleep 1
done

say "Done: $NEW_VERSION is running"
ADDR=$(hostname -I 2>/dev/null | awk '{print $1}'); ADDR="${ADDR:-127.0.0.1}"
echo "  viewers     https on port $PORT  (open this port to the internet)"
echo "  status page http://$ADDR:$ADMIN/   (your network only)"
echo "  settings    $ETC/cariedge.conf   (then: systemctl restart cariedge)"
echo "  cache       $DATA"
echo "  log         journalctl -u cariedge -f"
if [ "$keys" -gt 0 ]; then
    echo "  middleware  connected ($keys signing key(s) received)"
else
    note=$(sed -n 's/.*"note":"\([^"]*\)".*/\1/p' "$WORK/status.json")
    echo
    echo "NOT CONNECTED TO THE MIDDLEWARE YET: ${note:-no answer so far}"
    echo "Viewers are refused until it connects. Check the middleware address, that this edge"
    echo "is on its Edges page with this id and secret, and: journalctl -u cariedge -n 30"
fi
exit 0
