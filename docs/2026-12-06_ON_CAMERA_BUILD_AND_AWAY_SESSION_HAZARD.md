# 2026-12-06 — Build 4932 readback and the away-to-home recording hazard

Two findings from reading the camera while preparing a local test recording. No pak was built or
flashed, and nothing on the camera was changed: everything here was read over the unlocked HTTP
path (`/downloadfile/...`) and the Reolink API (read-only calls), and from the v3 daemon's source.

## 1. The camera reported build 4932 before the 4933 update

Before the 4933 update, the build log still listed 4931 as installed. The camera's
`/downloadfile/soccercam/build.txt` reported 4932 when read on December 6, 2026.

```
variant=soccercam
base=v3.0.0.4867_2505072124
kbps=20480
reserve_gb=20
netstate=v3
rollover_secs=60
recover=yes
audio=yes
stitchcal=S98+lut2d_ioctl
rootshell=recovery(192.168.0.3:2323)
commit=00f028e
pak=IPC_NT15NA416MP.4932_2505072124.Reolink-Duo-3-PoE.16MP.REOLINK_soccercam.pak
roiqp=S37+kflow_videoenc_setroi_fix+multiwin
roiqp_default=enable=0
roiqp_commit=00f028e
fieldroi_hook=S38(auto=0)
bitrate=S39(mbps=35,min_qp=25)
```

Consequences, as seen on the camera:
- The root shell is not on the LAN: port 2323 on the camera's LAN address refuses connections, so
  `runtime/camsh.py` (and `hold_recording_override()`) cannot reach it from the home network. A
  reboot does not change that: the shell binds 192.168.0.3 only, by design.
- `GetDevInfo` still reports the stock `firmVer` (`v3.0.0.4867_2505072124`); only `build.txt`
  identifies the custom build.
- The flash time for 4932 was not recorded. This readback documents the build present before 4933.

## 2. Away → home without a power cycle deletes the whole away session

`runtime/netstate/S99_NetState_v3.template`:
- `clean_home_stubs` (:114-156) deletes every `.mp4` under `Mp4Record/` whose mtime is at or after
  this boot's `BOOT_EPOCH`. Only `/mnt/sda/netstate/no_stub_clean` turns it off (:115).
- It runs on every poll (`POLL_INTERVAL=30`) while the daemon is in the home state (:330, "also
  catch stragglers while we remain home"), not only once after boot.
- Away (no gateway MAC, or a gateway that is not a home router) sets recording on, TIMING all-on
  (:333-337).

So a camera that boots away, records a game, and is then connected to a home router **without
rebooting** has the whole game's footage at mtime ≥ `BOOT_EPOCH`. The next poll at home deletes all
of it, within about 30 s. The game-day sequence works only because moving the camera's PoE cable
power-cycles it: it boots home, `BOOT_EPOCH` is later than the footage, and only the new boot's stubs
are candidates. That is what the log shows for 2026-12-03: away at 14:21, a boot at home at 14:29,
two stubs from 17 s into that boot removed and nothing else.

Ways the same thing could happen without anyone meaning it: a PoE switch that keeps power while the
uplink is plugged in; a field network that gains an uplink to a router listed as home; or a router
whose MAC appears on a portable network.

A separate fix needs to preserve away recordings when the camera returns home without a reboot
and retain cleanup of boot stubs. A regression test should cover a camera that boots away, writes
recordings, then switches to home during the same boot. A second case should verify that a home
boot still cleans up its own recording stubs.
