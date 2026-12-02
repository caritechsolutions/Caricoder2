# caripack

CMAF packager and timeshift recorder for the channels caricoder3 encodes.

```
caricoder3 ──MPEG-TS over UDP (all renditions, shared audio)──▶ caripack ──HLS──▶ edge caches ──▶ players
```

For each channel it:

- reads the channel's transport stream (every rendition is a program of the one stream, the audio PID shared);
- cuts CMAF chunks at key frames, each video rendition and the audio as tracks of their own;
- encrypts each chunk once (AES-128, the key fetched by URL) and stores it;
- keeps a time index and writes live, start-over and catch-up playlists from it;
- deletes what is older than the channel's `hours`.

No encoding happens here and no GPU is needed.

## Install / upgrade

```
curl -fsSL "https://raw.githubusercontent.com/caritechsolutions/Caricoder2/claude/caricoder3-stage2/caripack/install.sh?$(date +%s)" | sudo bash
```

Channels go in `/etc/caripack/caripack.conf`, one per line, then `systemctl restart caripack`:

```
channel hbo udp://239.10.10.1:5000 hours=24
```

`hours` how far back viewers can go (default 24) · `chunk` seconds per chunk, a multiple of the GOP (default 4) · `encrypt=no` to store in the clear.

## Addresses

| Address | What |
|---|---|
| `/NAME/live/master.m3u8` | live |
| `/NAME/from-START/master.m3u8` | start-over: from START (UTC seconds), still growing |
| `/NAME/START-END/master.m3u8` | catch-up: a closed playlist once END has passed (a seek bar) |
| `/NAME/c/v0/HOUR/SEQ.m4s` | a chunk: the same address whichever playlist named it, so caches share it |
| `/NAME/k/DAY.key` | the key of a day |
| `/health` | `ok` while the service is up |

## Edges

`announce http://EDGE:8844` (an edge's status port; the line may repeat) tells that edge about each chunk as it is written, so it is in the edge's cache before the first viewer asks. An edge that does not answer never holds up the recording. Once viewers come through edges, the packager's stream port should not be reachable from the internet at all.

## Status page

`http://SERVER:8561/` shows every channel: recording or not, input bit rate, how much video is held against what it keeps, size on disk, size per hour and at full keep, breaks and lost packets, renditions, and the disk. `http://SERVER:8561/status` is the same as JSON.

It has **a port of its own** (`admin_port`, the stream port + 1 unless set) so that it stays inside the network: point proxies and port forwards at the stream port only. As a second guard, a request that arrived through a proxy (it carries `X-Forwarded-…`, `Forwarded`, `X-Real-IP` or `Via`) is refused. `admin_bind` limits it to one of the server's addresses.

Times snap to chunk boundaries. Apps should ask for programme boundaries from the guide so every viewer of a programme uses one address.

## Things worth knowing

- **Formats in:** H.264 or HEVC video, AAC (ADTS) audio. A channel whose audio is MP2, AC-3 or LATM is recorded without sound and the status page says so. One audio track per channel for now. Radio (no video) is not handled yet.
- **Breaks are marked, never papered over.** Lost packets, an input that stops, a restart or a change of format end the run in progress; the next chunk carries a discontinuity. Sound and picture cannot drift apart across a hole.
- **Sequence numbers never repeat**, across restarts too.
- **Disk guard:** below 3% or 2 GB free the oldest hour is given up early and the status page shows `DISK NEARLY FULL`.
- **Keys:** one per channel per UTC day, in `DIR/NAME/keys/`. This version serves keys to anyone who asks: put it behind the edge (which will check tokens) before exposing it to the internet.
- **HTTP** is one short connection per request: fine as an origin behind caches, not meant to face thousands of players itself.

## Tests

`make test` builds the normal and the AddressSanitizer binaries and runs `tests/run_tests.py`, which uses ffmpeg/ffprobe as instruments: record and play back (both renditions, encryption, sound/picture alignment), restart continuity, packet loss, HEVC, clear storage and retention.
