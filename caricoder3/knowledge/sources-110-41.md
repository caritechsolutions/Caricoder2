# Where the channels on 192.168.110.41 (headendtrans2) get their feeds

From 110.41's Flussonic configuration and the notes in network.md, 29 Nov
2026. One line per source address: who sends it, and what a fault on it
alone points at. A channel's own page shows its source address.

## From our dish, through the IRDs (multicast)

- 224.100.1.5:49500: 110.10's remux (Eutelsat 65W, 11304 MHz). On 110.41:
  wbtv, sonymovies. See ird-110-10.md.
- 224.100.1.6:49500: 110.11's remux (the same transponder as 110.10). On
  110.41: sony, cooking, geb. See ird-110-11.md.
- 224.2.2.2:2000: 110.15's output (its two tuners). On 110.41: hln, foode,
  space, twc, own. See ird-110-15.md.
- 224.2.2.3:2000: 110.11's CI-2, which decrypts what comes in from
  224.2.2.2:2000. The signal that matters for it is 110.15's.
- 224.2.2.2:2001: 110.16's MPTS output, which is off.
- 224.2.2.2, ports 3002 to 3030: 110.16's single-channel outputs (its
  Output page, 29 Nov 2026), one channel a port, about 3 Mb/s each, null
  packets removed: 3002 cnnus, 3004 animp, 3006 cartn, 3008 cartoonito,
  3010 discovsci, 3012 discovtur, 3014 foxs2, 3016 wplg-abc, 3018
  wfor-cbs, 3020 WSVN (Fox), 3022 wtvj-nbc, 3024 hgtv, 3026 foxsoc, 3028
  disney, 3030 nickjr. 3032 is off. On the wire nickjr's packets come
  from 192.168.1.14. See ird-110-16.md.
- One of these ports failing, the others fine: that channel on the
  satellite or its decryption in 110.16. All of 3002 to 3030 together:
  110.16 (its tuner, its signal, or the receiver itself).
- All channels of one of these addresses failing together, the others
  fine: that IRD or its tuner. 224.100.1.5 and 224.100.1.6 together: their
  shared transponder, the dish, the LNB or rain. Everything from the dish
  together: the dish, rain at either end, or the uplink.

## From 192.168.110.42 (transcoder2)

- 224.5.5.5 (ports 8002 to 8016): made by caricoder3 on 110.42 from the
  SRT feeds of United Teleports (104.143.4.161) and from the RIST
  receiver. Flussonic on 110.42 is shut down since November 2026; what
  network.md says its Flussonic does, caricoder3 on 110.42 now does.
- These failing together on 110.41: look at 110.42 first (its channels,
  then its own sources), not at the dish.

## From the RIST receiver

- 224.10.10.10: port 10005 tlc_belize, 10006 wpbt-pbs. A fault on these
  alone: the RIST path, not the dish.

## From the internet (not the dish, not the IRDs)

- dw264_hotel: a playlist (HLS) from Deutsche Welle's own servers.
- tv5264_hotel: a playlist (HLS) from TV5Monde's own servers; its audio
  comes as a separate playlist and is joined to the video here.
- rai264_hotel: a playlist (HLS) from rt-glb.rttv.com. That server is slow
  to answer (over a second a request): "no answer to the request: passed
  over" in its log is their server, and one such line now and then is
  expected.
- liveandlouder: SRT from 190.213.5.2, passed through without transcoding.
- newproxy.vidivu.tv: a Flussonic of ours in the cloud. CBCTV8, sm1 and
  travel264 are read from it by SRT, and some channels are pushed to it.
  A fault on what comes from it alone: that cloud server or the internet
  path, not the dish.
- A fault on one of these alone: that provider or the internet path. All
  of them together with the IRD channels fine: our internet connection.
- A playlist source is about three segments behind live by design, and
  its "CC errors" and the IRD readings do not apply to it.

## On 110.41 itself

- 110.41 runs close to full: CPU about 90% and both cards 60 to 80% busy
  (28 Nov 2026), most of it Flussonic, which still runs here beside
  caricoder3 (Flussonic on port 80, caricoder3 on 8550). Packets lost
  with "socket buffers full" on this server point at that load before
  they point at the network. scripts/packet-loss.sh says whether packets
  are being lost now and by which program.
- A channel that was moved from Flussonic keeps its name; in Flussonic's
  configuration it is marked "disabled".

## Not in use

- 224.2.2.2:35500 and :35501 (espncar_input, espn2_input) and
  224.9.9.9:30500 (france, french_test) are switched off in Flussonic and
  not needed: the ESPN channels read 110.15's output (224.2.2.2:2000).
- 192.168.110.50 as a source: to be left out of account.
