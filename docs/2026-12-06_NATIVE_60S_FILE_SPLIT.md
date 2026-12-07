# 2026-12-06 — 60 s recording files from the camera's own split; the forced rollover goes off

**Decision (Mark, 2026-12-06):** "The firmware should just record like normal! This is what the
camera is meant to do!" and "If we can change the file-length setting, even with a firmware patch,
that's better than manually stopping and starting recordings".

So the camera's recorder now closes a file every **60 s by itself** (a 2-instruction patch to the
stock `recorder`). The S99_NetState v3 forced rollover, which turned recording off and on every
60 s, is **off by default** and stays only as a fallback that needs no reflash.

Everything in §1–§4 was read from the stock firmware, the camera's own HTTP-readable logs, and
recordings already on the PC or the archive. Build 4933 was flashed on 2026-12-06 19:51 EST (§5)
and tested on the camera the same evening (§6).

## 1. The premise behind the rollover was wrong

The v3 header said the camera "writes one MP4 per recording session and only finalises it when
recording STOPS", so a power cut loses the whole session. The evidence for it was 2026-08-22
(soccer-cam PR #140):

| 2026-08-22 | What happened | Length |
|---|---|---|
| Session 1 | survived as one file, `RecM09_20260822_091029_091236` (329,711,616 bytes, ~20.7 Mbps) | **127 s** |
| Session 2 | main stream absent from the card; ~435 MB by the PR's estimate | **~168 s** (435 MB at ~20.7 Mbps; the session length itself is not recorded) |

Both sessions were **shorter than 300 s**, so each was one file whatever the camera does. A session
longer than 300 s is split every 300 s by the stock recorder:

- 2026-06-15: 19 files (pre-4897 build, v1 netstate); 2026-07-06: 20 files (a v2-netstate build,
  4906–4920 range). Neither build toggles recording during a session: v1 and v2 call `SetRecV20`
  only on a home/away change.
- Every file starts exactly 300 s after the one before. Each 2026-07-06 file is exactly 6000
  frames (300.0 s at 20 fps).
- No packet is shared across a boundary. Durations sum to 5517.68 s against a 5518 s wall-clock
  span, and to 5774.92 s against 5775 s.
- The scene is continuous across each cut (players at the same positions).

So a power cut costs **the file still open, ≤300 s**, not the session. The ~435 MB loss was less
than one 300 s file (~780 MB at the 20 Mbps cap); a 300 s split would not have saved any of it.
The 4920 check "natural rollover: none, one file grew for 3+ min hands-off" watched less than 300 s.

## 2. What a power cut at the end of a game loses

At the field, recording ends by unplugging the camera. The file open at that moment:

| Session end | Open file | Outcome |
|---|---|---|
| 2026-12-06 (4932, rollover on) | `184047_184144`, 57 s | **survived**, playable |
| 2026-12-03 #2 (4931/4932, rollover on) | `092811_092858`, 47 s | **survived** |
| 2026-12-03 #1 | after `091139_091242` (last roll 09:12:43 EST, 14:12:43 UTC in the netstate log) | no file reached the PC: lost or skipped by the downloader, not determined |
| 2026-08-22 #1 (4920/4921) | the session's only file, 127 s | **survived** |
| 2026-08-22 #2 | the session's only file, ~168 s | **lost entirely** (cause unknown; `df` showed the space never used) |

Our boot-time `recover_mp4` (S35) has **never rebuilt a file**: its log on the card has zero
`RECOVERED` lines, and after each of these power cuts it reported every file "already has moov".
The camera's own recorder made the open files playable. The surviving files' sizes are whole multiples of
64 KiB (`0x5340000`, `0x26F0000`, `0x13A70000`). How much of the tail
a real unplug loses is not measured; a 2026-08 `sysrq-b` reset test lost 7–8 s.

So the loss is usually seconds, and at worst (the 08-22 case) the whole open file. A shorter file
bounds that worst case. With 60 s files it is ≤60 s, the same bound the rollover gave.

## 3. Where the 300 s comes from (stock firmware)

The `recorder`, `dvr.xml` and `cgiserver.cgi` in 4932 are byte-identical to stock 4867. Our builds
patch only `device`, `router` and `libStorageFileManager.so`.

**The split is time-based, and the 300 is a constant in `recorder`.** In the function at VA
`0x40ea14` (the binary maps at VA `0x400000`, so file offset = VA − `0x400000`):

```
40ea74  ldr  w0, [x22, #200]       ; a flag set by RPC message 9103 ("on_isp_notify")
40ea78  mov  w2, #0x12c            ; 300 s            52802582
40ea80  cmp  w0, #0x0
40ea88  mov  w0, #0x78             ; 120 s            52800f00
40ea8c  csel w2, w2, w0, eq        ; 300 unless the flag is set, then 120
...
40eab0  subs w1, w0, w24           ; |now - file start|
40eab8  cmp  w1, w2
40eabc  cset w25, ge               ; time to pack
```

The same function also splits on a clock jump of more than 20 s and around midnight. A separate
check (`0x40e950`) splits on size: 1 GiB when a device-type string contains `IPC`, else 2 GiB.
Which applies here was not checked. At 35 Mbps a 1 GiB cap would land at ~245 s, before 300 s,
which matters for stock-length files but not for 60 s ones (~260 MB). A safety stop (`0x427754`)
forces a split at more than 64 GOPs by 120 s, more than 160 GOPs, or more than ~361 s. These limits
bound the moov the recorder pre-allocates, and a 60 s file (30 GOPs) stays well inside them. Which
ISP state sets the 120 s flag is not determined; every stock sample we have split at 300 s.

**No normal setting goes shorter.** The API's `GetRec`/`SetRec` have `packTime`, but in
`cgiserver.cgi` it is an index into a table of `(5, 10, 15, 20, 30, 45, 60)` **minutes**
(`.rodata` `0x4d6064`). 5 minutes, the shortest, is what the camera does already. Nothing in
`recorder` was found to read it. The camera's web UI (42 scripts, fetched without login) has no
recording settings at all. `support_tiny_recpack` exists in `dvr.xml` (`"0"`), but where it is used
was not found.

## 4. The change (builds/build_soccercam.sh)

- **Step 4b** patches `app/recorder` at both sites to `mov #REC_SPLIT_SECS` (default **60**):
  `0xea78` `52802582` → `52800782` (`mov w2, #60`) and `0xea88` `52800f00` → `52800780`
  (`mov w0, #60`), so the length no longer depends on the ISP flag. Gates, each refusing the build:
  - the stock word must be at each site before it is changed;
  - against a fresh copy of the stock `recorder`, same size and **no byte differs outside the two
    4-byte sites**;
  - both sites must decode (`aarch64-linux-gnu-objdump`) as `mov w2, #0x3c` / `mov w0, #0x3c`.
- `REC_SPLIT_SECS` must be even (files start on a keyframe; 2 s GOP) and within 30–300.
- **`ROLLOVER_SECS` defaults to 0** (forced rollover off). The code and its gates are unchanged.
  The fallback without a reflash is a file `/mnt/sda/netstate/rollover_secs` holding a number of
  seconds ≥ 15. The daemon re-reads it every loop. With it at 0, S99 switches recording only on a
  home/away change, and no other script touches recording (S39, S38 and S35 never call
  `SetRecV20`).
- The manifest (`build.txt`) gains `rec_split_secs=60`; `rollover_secs=0`.
- The v3 header's premise is corrected (above).

`recorder` is not `device` (the process whose crash bricks the camera), and the patch changes two
immediates in a comparison, nothing structural. It is still a binary patch to a stock program whose
behavior at 60 s is unmeasured. Hence the checklist.

**Why 60 s, not shorter.** 60 s keeps today's power-cut bound. The card has handled 60 s files for
four months: the rollover produced them from 2026-08-22 to now, so file counts, the index and
overwrite are already known to cope. Nothing below 60 s has been seen on this camera.

## 5. Build 4933

`IPC_NT15NA416MP.4933_2505072124.Reolink-Duo-3-PoE.16MP.REOLINK_soccercam.pak`, CRC `0x4b53ea59`,
sha256 `287f7aa51c44a68e0708fcb414782ee9707e5273e0c2fa88dab6315771573c4a`. Built at `a710195` with
the same arguments as 4932 (20480 kbps, 20 GiB reserve, recovery-only root shell, the same login and
home routers, Helix at `0c7c67a`).
`ROLLOVER_SECS=0`, `REC_SPLIT_SECS=60`. Every builder gate passed (§4 above, the boot chain
byte-identical to stock, does-not-record-at-home, the netstate daemon tests). Read back from the
finished pak, independently of the builder: the manifest lines above, `ROLLOVER_SECS_DEFAULT="0"`,
and the `recorder` differs from stock in 3 bytes (`0xea79`, `0xea88`, `0xea89`), decoding as
`mov w2, #0x3c` and `mov w0, #0x3c`.

**Flashed 2026-12-06 19:51 EST (00:51 UTC in the netstate log)** with `flash/flash_pak.py` after a camera reboot (upgrade code 0; down at 8 s, back up at 88 s). The first attempt failed at UpgradePrepare with -6 "please login first" on every retry, although the same fresh token answered GetDevInfo and 4 admin sessions coexisted; the cause is unknown (the -6 comes from `cgiserver.cgi`'s per-session dispatch, not token expiry), and the reboot cleared it.

After the flash, read over HTTP: `build.txt` names 4933 with `rec_split_secs=60` and
`rollover_secs=0`; the netstate log shows `state -> home: recording DISABLED` and a stub clean that
found nothing to delete; the card has no `netstate/rollover_secs`, `override` or `no_stub_clean`,
so the built-in defaults apply; `bitrate.log` shows the daemon started with 35 Mbps for recording
(nothing to set while not recording).

## 6. Hardware verification checklist (after flashing 4933)

Before trusting it at a game:

1. **Identity.** `/downloadfile/soccercam/build.txt` names 4933 and reads `rec_split_secs=60`,
   `rollover_secs=0`, and the card has no `netstate/rollover_secs` file. (The daemon's start banner
   with `rollover_default=` never reaches the SD-card log, on any build, so it cannot be checked
   there.) **Passed 2026-12-06.**
2. **Away recording at 35 Mbps, ≥ 10 minutes, busy scene.** At home this needs the override flag (an
   operator action, bounded; remove it after and confirm the daemon resumed) or a field session.
   Check `bitrate.log` shows 35 Mbps set.
3. **No forced rolls.** The netstate log shows no `roll #` lines during the session.
4. **Length.** Every file but the first and last is ~60 s (≈1200 frames at 20 fps). Each name's start
   equals the previous name's end, with no backdating.
5. **Seamless.** Per-packet md5 (`ffmpeg -map 0:v -c copy -f framemd5`): **zero** packets shared
   across every boundary. Durations sum to the wall-clock span within ~1 s. The burned-in clock on
   A's last frame and B's first frame is the same second or adjacent seconds.
6. **Each file stands alone.** It starts on a keyframe and decodes cleanly.
7. **Power cut.** Unplug mid-file. After the next boot the open file is present and playable and the
   finished files are unchanged.
8. **Card housekeeping.** After a long session, overwrite still frees space (20 GiB reserve) and the
   camera's own playback lists the files.

If anything fails: drop `rollover_secs` = `60` onto the card (forced rollover, no reflash) and
reflash 4932 when convenient.

### Results, 2026-12-06 field-kit session on 4933

The camera ran on the field kit (camera, PoE, travel router) at home: away, no override. Recording
started 20:52:39 (`state -> away: recording ENABLED`, 01:52:39 UTC in the netstate log). Mark pulled
the power at a random moment shortly after 21:20:16 and reconnected the camera to the home network.
It booted at home at 21:21:41 (02:21:41 UTC). The soccer-cam service downloaded the 27 main-stream
files (`2026.12.06-20.52.37`, all `downloaded`, none partial). Every check below used the raw
`RecM09_*.mp4` files, read-only.

| # | Check | Result | Evidence |
|---|---|---|---|
| 1 | Identity | **Pass** | Above. |
| 2 | Away ≥ 10 min at 35 Mbps | **Pass** | 27 min away. `bitrate.log` 20:52:50: "recording at 35 Mbps … read back 70000000 bits per 40-frame interval". On this indoor scene the files averaged 7–13 Mbps (51–100 MB a minute); 35 Mbps is a ceiling, not a rate. |
| 3 | No forced rolls | **Pass** | No `roll #` line anywhere in the session. |
| 4 | Length, names | **Pass** | All 27 files: 1200 frames each, 59.96–60.31 s. Each name starts at or 1 s after the previous name's end; none starts before it. |
| 5 | Seamless | **Pass** | Zero video packets shared across all 26 boundaries (per-packet md5, last/first 400 packets). Durations sum to 1621.94 s; the names span 20:52:37–21:19:40 = 1623 s (−1.06 s, the names' whole-second rounding). Burned-in clock: at all 26 boundaries A's last frame and B's first frame show the same second, and A's frames in that second plus B's add up to exactly 20 (one second at 20 fps), so no frame is missing. |
| 6 | Each file stands alone | **Pass** | Every file starts on a keyframe; a full decode of all 27 gives zero errors. |
| 7 | Power cut | **Main stream: the open file was lost (~36 s). Accepted.** Sub stream: kept. | See below. |
| 8 | Card housekeeping | **Not tested** | Needs a session long enough to fill the card. |

**The five "1 s gaps" in the names are rounding, not gaps.** 205436→205437, 205637→205638,
210337→210338, 210638→210639 and 211439→211440. Each file is 1200 frames, and the point where a file
starts within its second moves about 2 frames later each minute, so every ~10 files the start crosses
into the next second and the name advances by one. The clock measurement in row 5 covers these five
boundaries too.

**One file carries different flags** (`211640_211740`: `9D28DB80` instead of `9D28C380`). Decoded with
the reolink_aio file-name table (third party, not checked against this firmware), both mark
schedule, motion and person detection; this one also marks vehicle and animal detection. It is
event metadata. The file is like the others: 1200 frames, seamless, no decode errors.

**Power cut (row 7).** The last complete main file is `211840_211940`. The main file open from
21:19:40 is not on the card: the camera's Search lists none, and the home-boot cleanup counted
218 files = 161 before + 55 from the session (27 main, 28 sub) + 2 boot stubs. The sub stream's open
file survived as `RecS09_20261206_211940_212016` (36.06 s, 720 frames, complete index), which dates
the cut to just after 21:20:16. So about 36 s of main stream was lost. The camera's own storage
library (stock `libStorageFileManager.so`, boot scan `Scan_recovery` → `Mp4rec_rename_file`) opens
each file at mount and deletes one it cannot read (`Sfmod_remove_file`, 0x3f07c–0x3f088), before our
`S35_RecRecover` can see it: `S35` listed 107 main files at that boot, 80 before the session + 27.
Why this file failed the check, when the sub file and 4932's cut main files passed, is not
established.

**Decision (Mark, 2026-12-06), on losing the open main file at a power cut:** "Yes, that's an
improvement - I'm ok losing a minute." With 60 s files the loss is at most about a minute; this is
accepted behaviour.

Times in this note are Eastern (EST, UTC-5). The camera's shell and its netstate and bitrate logs run
in UTC; where a time comes from those logs, the UTC value is given in brackets. Recording file names
and the burned-in clock are the camera's local time, which has been Eastern since 2026-11-29 (read
back with `GetTime` on 2026-12-06: UTC-5, daylight saving on, NTP on).

## Not verified

- §6 item 8 (card housekeeping) on the camera.
- Why the stock boot scan rejected the cut main file.
- What sets the 120 s flag, and what `support_tiny_recpack` does.
- How much tail a real unplug loses, and why 2026-08-22 session 2 was lost whole.
- Whether 2026-12-03 session 1's last open file was lost or only not downloaded.
