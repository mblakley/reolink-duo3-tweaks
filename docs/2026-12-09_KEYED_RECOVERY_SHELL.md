# A key in front of the tcp/2323 recovery shell (2026-12-09)

Times are Eastern (UTC-5).

## The exposure

Every SoccerCam build since 2026-11-29 that asks for a shell (`SOCCERCAM_ROOTSHELL=recovery`
or `=lan`) installed `/etc/init.d/S36_RootShell`, which ran `tcpsvd ... 2323 /bin/sh`: a root
shell with no login. The shipped build (4934) uses `recovery`, which binds the listener to
192.168.0.3 only. That is the address `S25_Net` gives `eth0` at boot. On a healthy camera the
application replaces it within seconds and the listener cannot be reached.

It could still be reached:

- over a direct cable when the application fails to start (its purpose);
- by a host on 192.168.0.0/24 during the seconds of boot before the application changes the
  address;
- on any network whose DHCP gives the camera exactly 192.168.0.3, or where someone sets that
  address by hand. 192.168.0.0/24 is a common home-router default.

Whoever reached it got root. That includes the camera login that `S99_NetState` holds in plain
text.

## Stock firmware has no such shell

Stock 4867 has no network shell, so this exposure came from our build, not from Reolink's:

- The last line of stock `S25_Net` is a bare `telnetd`, but the stock busybox has no `telnetd`
  applet. Its 338 applets were listed by running it under `qemu-aarch64`. So the line fails
  silently, as `FIRMWARE_PATCH_NOTES.md` already noted.
- `inetd` is commented out in `S15_NvtAppInit`.
- A TCP connect scan of every port on the healthy 4934 camera from the LAN found only 80, 554
  and 9000 open. 23 and 2323 were refused.

## The change

- `runtime/rootshell/rootshell_gate.c` (static AArch64, a few KB) runs in front of the shell.
  1. It reads one line from the connection, byte by byte, so nothing after the line is
     consumed.
  2. If the SHA-256 of that line matches `/etc/soccercam_rootshell.sha256`, it executes
     `/bin/sh`. The shell sees the rest of the connection exactly as before.
  3. Anything else is refused. That covers a wrong, empty or over-long key, a client that
     sends a command first, and a missing or malformed digest file. The gate prints `denied`,
     discards what the client already sent (up to 8 MiB) so the close is clean, and the
     process ends after 2 s.
  4. A client that sends nothing is cut off after 15 s.
- `S36_RootShell` runs `tcpsvd -vE -c 4 <addr> 2323 /usr/bin/rootshell_gate
  /etc/soccercam_rootshell.sha256` in both `recovery` and `lan` modes.
- The builder refuses `recovery` or `lan` without `SOCCERCAM_ROOTSHELL_KEY_SHA256`, which is the
  digest, never the key. It compiles the gate and installs it with the digest. It checks that
  `S36` runs the gate and does not pass the socket straight to a shell. Before packing, it runs
  the gate under qemu and requires it to exit 2 with no argument and to refuse a wrong key, an
  empty line and a command sent without a key. The manifest records
  `rootshell=<mode>(<addr>:2323,key:<first 8 hex digits of the digest>)`.
- `runtime/camsh.py` sends the key from `CAMSH_KEY` or `CAMSH_KEY_FILE` as the first line. It
  raises `CameraKeyMissing` when no key is set and `CameraKeyRefused` on `denied`.
- The key is a 256-bit random value kept by the operator. Only its digest is in the package, so
  having the package does not give the key. The key crosses the wire in the clear. That is
  acceptable for the two places the listener is meant to be reachable: a direct recovery cable
  and a development LAN.

`SOCCERCAM_ROOTSHELL=none` (no shell at all) is unchanged and remains the builder default.

Other builders:

- `build_soccercam.sh` refuses any init script in the base that starts `tcpsvd` or `inetd`, in
  every mode, before it installs `S36`.
- `build_fps_demo.sh` used to write its own `tcpsvd 0.0.0.0 2323 /bin/sh`. It now removes
  `S36_RootShell` and refuses if any init script starts a listener. The keyed shell comes only from
  `build_soccercam.sh`.

Limits that remain: the key crosses the wire in clear text, and anyone who can reach the listener
can hold its 4 connection slots busy for 15 s at a time. Both are acceptable on a recovery cable.
`camsh.py` sends the key to any camera. An older, ungated build passes the key line to its shell
as a command name, which does not exist, so nothing runs; the commands after it run as before.

## Verification

Off camera, `verify/test_rootshell_gate.sh` passes 36 checks when run with the camera's busybox
(`CAMERA_ROOTFS=<unpacked rootfs>`). It fails, rather than skips, if no busybox `tcpsvd` is
available:

- a native build;
- the static AArch64 build under qemu;
- end to end through the camera's own busybox `tcpsvd`, run under qemu, driven by `camsh.py`,
  including a 2 MiB upload with a wrong key, which reads `denied`.

Each refusal case also checks that the command after the bad line did not run.

Two 4935 packages were built with the 4934 arguments:

- a test-only `lan` variant, from the first commit (751d84f);
- the release, `recovery`, from fbee5cd (the review follow-ups: builder scans, drain size).

For each, the boot chain and the `ai` and `app` partitions are byte-identical to 4934. The root
filesystem differs from 4934 in exactly four entries: `S36_RootShell`, the manifest, the gate
and the digest. The recovery binary, recorder and boot hooks are unchanged. The boot-chain, home
recording and CRC gates passed.

On the camera, with the `lan` variant flashed 2026-12-09 at 18:25–18:28 (its gate differs from
the release's only in the drain size):

- A client that sent nothing was disconnected after 15.0 s.
- A command sent without a key, a wrong key, an empty first line and a key with no newline all
  received `denied`. The `touch` each one carried did not run.
- The right key gave uid 0.
- `eth0` held only the LAN address; 192.168.0.3 is gone once the application is up.
- The only listener was `tcpsvd -vE -c 4 0.0.0.0 2323 /usr/bin/rootshell_gate ...`.
- The md5 of the installed gate and `S36` match the package.
- Recording was off at home, and the stitch scalars read back at the factory 8 m, X0, Y0.

The release was flashed 2026-12-09 at about 19:01. Read back over HTTP after the reboot:

- the manifest gives `rootshell=recovery(192.168.0.3:2323,key:30edd8a8)` and commit fbee5cd;
- recording is off at home;
- the stitch scalars are 8 m, X0, Y0;
- the SD card is mounted;
- tcp/23 and tcp/2323 are refused from the LAN.

The build record is the 4935 entry in `builds/BUILD_LOG.md`.
