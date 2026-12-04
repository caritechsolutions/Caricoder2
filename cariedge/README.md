# cariedge

The edge of the CARI-IPTV delivery chain: it checks a viewer's token, then serves
playlists, chunks and keys over HTTPS from its cache. The middleware decides which
edge a viewer uses; apps never hold an edge address.

- **Tokens.** Every request carries a token signed by the middleware
  (`/t/TOKEN/NAME/live/master.m3u8`). The edge checks the signature itself. The token is
  left out of the cache key, so all viewers share one copy of each chunk.
- **Cache.** Chunks are kept on disk, up to `cache_gb` and `keep_hours`, oldest out first.
  Playlists and keys are kept in memory only; keys never touch the disk.
- **One fetch per chunk.** However many viewers ask for a new chunk at once, one request
  goes upstream.
- **Announcements.** The packager tells the edge beside it about each chunk as it is
  written (`announce http://EDGE:8844` in caripack.conf); the edge fetches it at once and
  passes the word to the edges it feeds. Only channels being watched are fetched ahead
  (`prefetch all` fetches everything).
- **Where it fetches from.** `origin` (the packager) for the edge beside it; otherwise the
  parent edge the middleware names.
- **Films and episodes.** A name like `vod1_movie-4` is folder `movie-4` on VOD server 1
  (the middleware names the VOD servers in its answer to each report). The edge with an
  `origin` fetches from the VOD server itself; the others from their parent. Segments
  (`.ts`) and subtitles stay on disk until room is needed, least recently watched first.
  A playlist's key address is rewritten to `k/ID.key`, so the key is fetched through the
  edge under the viewer's token; it is given only for a key the title's own playlist
  named, and never written to disk. Folder names cannot contain a dot.
- **Reports.** Every few seconds it tells the middleware its viewers (by channel and
  country), bandwidth and health, and receives signing keys, cancelled sessions, its
  parent and children, and the certificate.
- **Certificate.** Self-signed until the middleware sends the real one; replaced without
  dropping viewers.
- **Status page.** `http://EDGE:8844/` on a port of its own, refused through a proxy.

Install and upgrade: see the top of `install.sh`. Settings: see the top of `src/main.c`.
Tests: `make test` (needs ffmpeg and a built `../caripack`).

Limits of this version: one thread per connection (`max_connections`, 4000 by default);
no byte-range requests (the players do not use them with these playlists).
