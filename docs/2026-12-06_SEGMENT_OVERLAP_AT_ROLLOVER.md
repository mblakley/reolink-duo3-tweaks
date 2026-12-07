# 2026-12-06 — Every rollover file repeats the last 2–4 s of the file before it

Consecutive main-stream files from the v3 rollover overlap at every boundary: the next file begins
1.8–3.85 s *before* the previous one ends, and the repeated frames are byte-identical. Stock
segmentation (no forced rollover) does not overlap. This note gives the cause, the measurements, and
the fix options.

Nothing was built, flashed or changed on the camera. The daemon log
(`/downloadfile/netstate/log`), `build.txt` and `bitrate.log` were read over the unlocked HTTP path,
and recordings already downloaded from the card or archived off it were analysed with
ffprobe/ffmpeg.

## Cause

`runtime/netstate/S99_NetState_v3.template` (identical to the source of the 4931/4932 builds, commit
`00f028e`):

- `do_rollover` (:260-286) closes a segment by switching recording **off**, `sync`, then back
  **on** (`set_record_state off` :266, `set_record_state on` :273). The main loop calls it every
  `rollover_secs` while away (:370-384).
- Every `set_record_state` sends `SetRecV20` with **`"preRec":1`** (:244).
- When recording comes back on, the camera's recorder starts the new file from its **pre-record
  buffer**, at an encoder IDR frame a few seconds before the ON. Those frames are already in the
  file that was just closed, so they get written twice.

The encoder is not restarted by the toggle. Its IDR grid (40 frames = 2.0 s at 20 fps) runs unbroken
across files, and the first packet of each new file is the same bytes as an IDR packet near the end
of the previous file. The overlap is therefore always a whole number of frames, and it starts on a
keyframe.

The v3 header (:23-30), `builds/build_soccercam.sh` (:62, :129) and the BUILD_LOG "Segment rollover
(v3)" section give the overlap as ~0.5 s. That was measured at build 4920 on a static indoor scene at
about 1.2 Mbps. It does not hold for 4931/4932 at field bitrates (below).

## Measurements

Method: `ffmpeg -map 0:v -c copy -f framemd5` on every file, then for each consecutive pair, find
the first packet of file B among file A's packets and count A's packets from there to its end. These
are exact frame counts, not estimates from file names.

| Recording | Build | Boundaries | Shared packets at the boundary | Video rate |
|---|---|---|---|---|
| 2026-12-06, 31 files | 4932 | 30 | **all 30**: 36–75 frames, **1.80–3.75 s, mean 2.84 s** | 10.6 Mbps |
| 2026-12-03, two sessions (21 + 8 files) | 4931/4932 | 27 | all 27: 0.50–3.85 s, means 2.52 s and 2.76 s | 7–8 Mbps |
| 2026-11-28, one daemon rollover | 4926 or 4928 (ROI/QP, no S39) | 1 | none (A ends 0.10 s before the next IDR slot) | 2.2 Mbps |
| 2026-08-22, two sessions (12 + 4 files) | 4921 (first v3) | 14 | 10 of 14: 0.10–1.45 s, mean ~0.8 s; **4 share none** | 1.2 Mbps |
| 2026-06-15, 19 files (stock segmentation) | pre-4897 (v1 netstate, no rollover) | 18 | **none** | ~20.8 Mbps |
| 2026-07-06, 20 files (stock segmentation) | v2 netstate (4906–4920 range, no rollover) | 19 | **none** | ~20.6 Mbps |

Cost on 2026-12-06: 85.1 s of duplicated video in a 31.4-minute session (4.5 %). The files are
62.8–64.8 s long against a rollover period of 60–61 s.

**The burned-in clock agrees.** File `RecM09_20261206_181019_181122` ends on a frame stamped
18:11:22. The next file, `RecM09_20261206_181120_181224`, opens on a frame stamped 18:11:19. By packet
match that boundary repeats 69 frames (3.45 s).

**Stock segmentation is seamless.** The recorder's own split, with no toggle, closes a file every
300 s:

- 2026-06-15 names run `182713_183212`, `183213_183712`, … and 2026-07-06 names run `175005_175505`,
  `175505_180004`, …
- Each 2026-07-06 file is exactly 6000 frames (300.0 s).
- Durations sum to 5517.68 s against a 5518 s wall-clock span on 2026-06-15, and to 5774.92 s against
  5775 s on 2026-07-06.
- None of the first 400 packets of B appear in A (checked at two boundaries in each session).
- The scene is continuous across the cut (players at the same positions in A's last frame and B's
  first). These sessions predate the clock overlay, so continuity was checked on the scene itself.

**4921 had sub-second gaps instead.** At the 4 boundaries of 2026-08-22 that share no packets, A's
last frame sits 0.05–0.5 s short of the next IDR slot, and B opens on an IDR-sized packet (~155 KB).
If B starts at that next IDR, those boundaries lost 0–0.45 s (0–9 frames). That is inferred, not
proven. The overlay bounds it: A's last frame and B's first frame show the same clock second. The
BUILD_LOG line "frames lost per rollover: zero" therefore held at 4920 under test, but not at every
4921 boundary.

## The file name vs the first frame (~1 s)

Two things combine, both in the camera's recorder rather than our code:

1. **The name's start is backdated to the pre-record window.** On 4932 the daemon logs
   `roll #N: segment closed and reopened` right after the ON returns (log times are UTC; the camera
   names files in local time, Eastern standard time, UTC-5). For 29 of the 31 rolls on 2026-12-06, the log line is 3 s
   after the new file's name start (the other two are 2 s and 4 s). The name's end matches A's last
   frame (18:11:22 above) and comes 0–2 s before the next roll's log line, which is the OFF.
2. **The data starts at the IDR at or before that backdated time.** The first frame precedes the
   name's start by up to one GOP (2 s). In this session it was 0–1.4 s, alternating with which IDR
   the recorder picked. Hence 18:11:19 on a file named 181120.

So the name is not "wrong": it records the nominal pre-record start, and the IDR snap adds the rest.
Neither the name nor a fixed offset gives the overlap: the overlap varies by a full GOP from one
boundary to the next. Packet matching does give it exactly.

On 4921 and the 11-28 build, B's name start was 1 s before to 2 s after A's name end, against 1–3 s
before it on 4931/4932. The backdating grew by about one GOP between those builds.

## Why the overlap grew after 4928: not isolated

Between 4928 and 4931 the root filesystem differs in four files (BUILD_LOG). The only one that touches
the encoder is the new `S39_Bitrate` (35 Mbps while recording). It does not act per rollover:
`bitrate.log` shows one rate set per session (2026-12-06 18:09:34 EST, 23:09:34 UTC in the log; "70000000 bits per 40-frame
interval") and nothing at the 31 rolls that followed. But every pre-4931 sample is a static home scene
at 1.2–2.2 Mbps, and every 4931/4932 sample is a real scene at 7–11 Mbps. So the data cannot separate
**S39** from **content bitrate**.

The BUILD_LOG caveat expected a size-bounded buffer to cover *less* at a higher rate. The opposite
happened.

To settle it, make one away recording of the same scene twice: once with `mbps=0` in
`/mnt/sda/soccercam/bitrate.conf` (S39 leaves the stream alone; no reflash) and once with the default
35. Then compare the packet-matched overlap.

## Fix options

1. **No firmware change: drop the overlap downstream (recommended).** For each pair, take B's first
   packet, which is always an IDR, and find it in A. Cut A just before that packet (a lossless
   stream-copy cut, since it is a keyframe) and trim A's audio at the same pts. Nothing is lost, and
   the result is exact.
   - Do not use the file names. Their start is backdated by ~3 s and has 1 s resolution.
   - Do not use a fixed offset: it varies 0.5–3.85 s.
   - Risk: none to the camera. On a 4921-style boundary with no shared packet, the tail of A is kept
     whole and the sub-second gap stays.
2. **`rollover_secs=0`** (a file on the SD card, no reflash). Recording is never toggled, and the
   recorder's own 300 s split applies, which is seamless (above). Risk: the power-cut bound grows from
   about one minute to the open file, ≤300 s.
   - The v3 premise needs correcting: "the camera writes one MP4 per recording session". The stock
     recorder already closes a finished file every 300 s (or ~780 MB: both stock sessions ran at the
     20 Mbps cap, so time and size cannot be told apart). The 4920 check, "one file grew for 3+ min
     hands-off", watched less than 300 s.
   - The 2026-08-22 loss (~435 MB) is smaller than one 300 s segment at that rate. That is consistent
     with losing the open segment, not the session.
   - Before relying on it at 35 Mbps, check that the split still happens and lands every 300 s.
3. **`rollover_secs=300`.** Five times fewer boundaries, same 300 s loss bound, overlap still
   present. Option 2 does better on every count.
4. **`"preRec":0` in the `SetRecV20` body (:244).** Needs a reflash. The new file would start at or
   after the ON and wait for an IDR, so the overlap becomes a gap: the toggle (~0.6–1 s) plus up to
   one GOP (2 s), up to ~3 s lost every minute. It would also change what the first home→away enable
   records. Unmeasured, and it trades duplicated frames for lost ones. Not recommended.
   - Forcing an IDR at the ON through `/proc/hdal/venc` could shrink the wait. That is speculative
     encoder work on the boot-critical path.

Recommended: option 1. Then decide between keeping the 60 s toggle and moving to option 2, by
weighing a one-minute against a five-minute power-cut bound now that the cost of the toggle is
measured (4.5 % duplicated at field bitrate).

## Docs left stale on purpose

The ~0.5 s figures in the v3 header, `build_soccercam.sh` and BUILD_LOG are left unchanged here. The
header and builder text are baked into the pak, so editing them changes pak bytes, and BUILD_LOG is
being edited in an open PR. Correct them the next time those files are rebuilt or edited, using the
measurements above.
