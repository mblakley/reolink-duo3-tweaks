# Stock firmware against custom firmware

*2026-11-29. Reolink Duo 3 PoE, stock `v3.0.0.4867_2505072124`. "Custom" means a
pak built by `builds/build_soccercam.sh`, one command; the camera this was
written on runs build 4931, which is exactly that.*

Every row is something a camera owner would notice. The status column says how
far each has got:

- **Shipped**: in the recommended builder, running on the camera.
- **Proven**: shown to work on the camera, not in any build.
- **Experimental**: has its own builder; not in the recommended build.

Only what has been measured or run is claimed. Where a row has never met a real
game, it says so.

## What you get

| | Stock | Custom | Status | Evidence |
|---|---|---|---|---|
| Downloading a recording over HTTP | broken; about 1 Mbps where it works at all. Software falls back to the vendor's protocol at about 14 Mbps | about 86 Mbps, the limit of the camera's 100 Mbit port | Shipped | `docs/REOLINK_FIRMWARE_PATCH.md` (repo root), timing table |
| Highest main-stream bitrate you can select | 12288 kbps | 20480 kbps | Shipped | read back from the camera's own settings list on build 4928 (`…, 10240, 20480`) |
| Bitrate of the recording | at most 12288 kbps | **35 Mbps while it records**, set by the camera itself; its own rate the rest of the time. A file on the SD card changes it (21 to 45 Mbps) or switches it off | Shipped | `training/docs/EXPERIMENTS.md` EXP-ENC-14, EXP-ENC-15: recorded as asked up to 45 Mbps; 88 minutes with rollover. **Not shown on a game** |
| Recording when you are at a field, not at home | you switch recording on and off yourself | starts by itself on any network that is not your home router's, and stays off at home | Shipped | `runtime/netstate/S99_NetState_v3.template`; seen switching off at home after every flash in `builds/BUILD_LOG.md` |
| The junk clip recorded while the camera boots at home | kept | deleted | Shipped | `builds/BUILD_LOG.md`, build 4906; seen removing test clips on 2026-11-29 (EXP-ENC-14) |
| Last segment of a game when the card is full | lost: the camera keeps 500 MiB free, less than one 780 MB segment | the camera keeps 20 GiB free | Shipped | cause and patch in `docs/FIRMWARE_PATCH_NOTES.md`, "Patch v20". No full-card game after the fix is on record |
| A power cut during a game | the file being written when the power goes is at risk: the camera closes a finished file every 300 s on its own, so up to 5 minutes. Usually only seconds are lost (the camera itself leaves the cut file playable); once, the whole open file was lost | the camera closes a file every **60 s** on its own (a patch to its recorder), so at most a minute is at risk, with no repeated frames | **Built (4933, 2026-12-06), not yet on a camera.** 4931/4932 get the same bound by switching recording off and on every 60 s, which repeats 1.8–3.85 s of video per file | `docs/2026-12-06_NATIVE_60S_FILE_SPLIT.md`; `docs/2026-12-06_SEGMENT_OVERLAP_AT_ROLLOVER.md` |
| The clip that was being written when the power went | discarded | rebuilt at the next boot: video, and audio where it can be recovered | Shipped | `verify/test_recover_mp4.sh`; a real 790 MB orphan recovered on the camera (`BUILD_LOG.md`, build 4903); passed again on a recording from this camera on 2026-11-29 |
| The seam where the two lenses meet | fixed at the factory | a correction you measure once and drop on the SD card, re-applied at every boot | Shipped | `docs/STITCH_CALIBRATION.md`; a ±3 px correction applied and seen on the camera (`BUILD_LOG.md`, build 4919). This camera has no calibration on its card yet |
| Telling which firmware a camera runs | version string only | `http://<camera>/downloadfile/soccercam/build.txt` names the build and what is in it. The camera's own Info page still shows the stock version | Shipped | read on every flash in `builds/BUILD_LOG.md` |
| Spending more of the bitrate on part of the picture | not possible: the encoder's region command loses its settings | ten regions, each with its own quality offset; with the stream at a fixed rate, detail moves into them | Shipped | `docs/ENCODER_ROI_QP.md`; EXP-ENC-08, EXP-ENC-09 |
| Putting those regions on the pitch by itself | not applicable | the camera finds the field in its own snapshot and sets three bands over it, far side strongest; it keeps checking while it records | Shipped, **switched off** | EXP-ENC-10 to EXP-ENC-13. Accepts all 72 frames tried from 24 recorded games and refuses blank scenes; **has never run at a real pitch** |
| Frame rate at full resolution | 19.86 fps delivered | 21.18 fps | Experimental | `docs/FPS_CEILING.md`; `builds/build_fps_demo.sh` |

## What it costs

| | Stock | Custom |
|---|---|---|
| Who can download recordings | someone with the camera's login | **anyone on the camera's network, no login**, if they know or guess a file's path. This is how the faster download works |
| The camera's admin password | in the camera | **also inside the firmware file you built**, in plain text. Never share that file |
| Remote root shell | none | none by default. A build made for development can include one with no login (`SOCCERCAM_ROOTSHELL=lan`); builds 4921 to 4931 on the author's camera have it |
| Space on the card | 5.5 GB an hour at 12288 kbps | 15.8 GB an hour at 35 Mbps (9.4 at 20480 kbps). A 256 GB card, with the 20 GiB the camera keeps free, holds about 15 hours instead of 25 at 20480 kbps |
| Missing frames | not measured on stock firmware | a recording now and then lacks a single frame, at any rate: 4 in 15 minutes at the camera's own rate in one sample, 5 in 38 minutes at 35 Mbps, about three times as many at 40 and 45. No rate tested recorded for long with none missing |
| Watching live while it records at the higher rate | fine | the live view starts to lose frames above about 35 Mbps; the recording does not |
| What the file says it is | not measured on stock firmware | H.265 level 5.0, Main tier. That is too low for the picture: 5.0 allows 8.9 million pixels, 7680x2160 is 16.6 million, so 6.0 would be right. Above 25 Mbps the stream also exceeds the bitrate that 5.0 allows. It played correctly wherever it was tried, on a 21 Mbps recording and on a 35 Mbps clip made on a computer, both labelled 5.0: ffmpeg gives the same pictures as its software decoder on an Intel chip and an NVIDIA GTX 1060 (Direct3D 11, and CUDA on the NVIDIA) and on an Apple M1 Max (VideoToolbox). Windows' own decoder gives the same pictures as with the right label (three compared per clip) |
| Vendor support and updates | yes | no. You flash a file the vendor did not make; going back means flashing the stock file again |
| Risk when flashing | the vendor's | the boot chain is left byte-identical to stock and the build refuses to finish otherwise. One build that broke the camera's main application took it off the network for a time (`docs/BRICK_POSTMORTEM.md`); nothing in the recommended builder patches that application's code |

## What a stock camera needs by hand

Soccer Cam's setup configures a stock camera through its own API right after the
camera is picked (Soccer Cam `video_grouper/cameras/reolink_setup.py`): encoder
(highest listed bitrate and frame rate, 2 s keyframe interval, High profile),
recording (Enable Record, the timed schedule on for all 168 hours, overwrite the
oldest when full), clock (NTP, time zone, daylight saving), an outdoor picture
profile, and optionally a fixed address. That leaves these for the owner on
stock firmware:

| On stock firmware, by hand | On custom firmware |
|---|---|
| Recording at home: the always-on schedule records whenever the camera has power, home included. Pause it at home (the Soccer Cam tray's *Pause Recording* on Windows, or Enable Record off in the Reolink app) and switch it back on before every game, or let it record and be overwritten | Automatic: off on the home network, on anywhere else, overwrite on (`runtime/netstate/S99_NetState_v3.template`) |
| If setup's camera settings were skipped: Enable Record and the all-hours schedule, in the Reolink app or the camera's web page | Automatic, as above. The encoder, clock and picture are not set by the firmware on either build; Soccer Cam's setup sets them, or the owner does |
| Nothing to set, and nothing that helps: at a power cut stock can lose the file being written, up to 5 minutes (it closes a file every 300 s); when the card fills it loses the last segment being written (the 500 MiB reserve is smaller than one segment). Overwrite keeps it recording either way | Automatic: 60 s files (4933), the cut clip rebuilt at boot, a 20 GiB reserve |

On both firmwares the owner still sets the admin password (Reolink app, first
start) and puts in and formats the microSD card.

## Where each difference lives

The files that make each row above, and the last commit that changed the first
file or folder listed in the row, in this repository (the history before 2026-12 is in Soccer Cam's, under
`reolink-firmware-patching/`).

| Difference | Files | Commit |
|---|---|---|
| HTTP download unlock (`/downloadfile/`, no login) | `builds/build_http_unlock.sh` (step 3 of `builds/build_soccercam.sh`) | `615ddc7` |
| 20480 kbps selectable | `builds/build_bitrate_cap.sh` | `615ddc7` |
| 35 Mbps while recording, `soccercam/bitrate.conf` | `runtime/bitrate/S39_Bitrate`, `builds/build_roi_qp.sh` | `a1ad9ba` |
| Records away from home, not at home; home stub cleanup; forced rollover (off by default from 4933) | `runtime/netstate/S99_NetState_v3.template` | `a710195` |
| 60 s recording files (the recorder's own split, 300 s on stock) | `builds/build_soccercam.sh` step 4b (`recorder`) | `a710195` |
| 20 GiB free-space reserve | `builds/build_soccercam.sh` step 4 (`libStorageFileManager.so`) | `a1ad9ba` |
| Power-cut clip rebuilt at boot | `recover/recover_mp4.c`, `runtime/recover/S35_RecRecover` | `b02a44c` |
| Seam calibration re-applied at boot | `runtime/stitchcal/S98_StitchCal`, `vpe/lut2d_ioctl.c` | `08f51a9` |
| Picture regions and field bands (off by default) | `runtime/roiqp/`, `fieldroi/` | `615ddc7` |
| Build manifest `soccercam/build.txt` | `builds/build_soccercam.sh` | `a1ad9ba` |
| Root shell on tcp/2323 (opt-in only) | `runtime/rootshell/S36_RootShell`, `SOCCERCAM_ROOTSHELL` | `615ddc7` |

## Security notes

Plainly, for anyone deciding whether to flash:

- **Files on the SD card are served with no login.** Anyone who can reach the
  camera on its network can download a recording, log or the build manifest at
  `http://<camera>/downloadfile/<path>` if they know or guess the path. There
  is no directory listing; recording paths follow the date and time.
- **The admin login is set in the image.** The pak holds the camera's admin
  name and password in plain text, because the recording daemon logs in to the
  camera's own API. Never share a pak you built.
- **The root shell on port 2323 is opt-in.** A default build has none
  (`SOCCERCAM_ROOTSHELL=none`). `recovery` listens only on the camera's
  fallback address; `lan` opens a shell with no login on every interface, for
  development on a network you control. `build.txt` says which (`rootshell=`).
- **Keep the camera on a private network**: your home network, and at the field
  a travel router with a real Wi-Fi password. Never forward a port to it.

## Not yet shown on a real game

- **The field bands.** Their effect is measured on a stand-in encoder on one
  two-second clip, and on the camera's encoder filming a television. Not on a
  recording of a game.
- **The field detector on the camera's own snapshot of a pitch.** It has read
  frames from recorded games, never a snapshot taken at one.
- **More than 20480 kbps.** The scene was a still room made to demand bits,
  for 88 minutes with rollover every minute. What 35 Mbps does to the far side
  of a pitch is not measured, and neither is the rate the camera actually
  reaches on a pitch: the encoder stops spending once the picture is as good
  as its quality floor allows, so 35 is a ceiling, not a promise.
- **The 60 s native split on the camera.** Built into 4933, not yet run on hardware; the checklist
  is in `docs/2026-12-06_NATIVE_60S_FILE_SPLIT.md` §6.
- **A snapshot taken while the camera records.**

## Not firmware

These come up in the same conversations but are settings on either firmware:
exposure mode, shutter and gain (`runtime/set_exposure.sh`), and the keyframe
interval (1x or 2x through the normal settings).
