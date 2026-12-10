#!/usr/bin/env bash
# Tests for runtime/rootshell/rootshell_gate.c, the key check in front of the
# tcp/2323 root shell (S36_RootShell).
#
#   bash verify/test_rootshell_gate.sh
#
# 1. Native build: every input that is not the exact key is refused with
#    "denied" and runs nothing; the key (LF or CR LF) opens /bin/sh and the
#    command bytes after it reach the shell intact; a missing or malformed digest
#    file refuses even the right key; a silent client is cut off by the timer.
# 2. The same cases against a static AArch64 build under qemu-user, when
#    aarch64-linux-gnu-gcc and qemu-aarch64(-static) are installed (the builder
#    refuses to build without them, so a build host always runs this part).
# 3. End to end: busybox tcpsvd on 127.0.0.1 with S36_RootShell's own command
#    line, driven by runtime/camsh.py with the right key, a wrong key and none.
#
# Needs gcc, python3; busybox (or CAMERA_ROOTFS + qemu) for part 3. Only touches a private temp dir.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/runtime/rootshell/rootshell_gate.c"
W="$(mktemp -d)"
trap 'kill "${SVD_PID:-}" 2>/dev/null || true; rm -rf "$W"' EXIT
PASS=0; FAIL=0
ok()  { PASS=$((PASS+1)); echo "  [ok]   $*"; }
bad() { FAIL=$((FAIL+1)); echo "  [FAIL] $*"; }

KEY="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
printf '%s\n' "$(printf %s "$KEY" | sha256sum | cut -d' ' -f1)" > "$W/key.sha256"
LONG="$(head -c 256 /dev/zero | tr '\0' k)"
printf '%s\n' "$(printf %s "$LONG" | sha256sum | cut -d' ' -f1)" > "$W/long.sha256"
printf '%s\n' "$(tr a-f A-F < "$W/key.sha256")" > "$W/upper.sha256"
head -c 63 "$W/key.sha256" > "$W/short.sha256"
{ head -c 64 "$W/key.sha256"; printf '\n\n'; } > "$W/trailing.sha256"

# run_case NAME GATE... -- INPUT_PRINTF_FORMAT EXPECT_RC EXPECT_OUT
# The command line in INPUT touches $W/ran so "ran nothing" is checkable.
run_case() {
  local name="$1"; shift
  local gate=()
  while [[ "$1" != -- ]]; do gate+=("$1"); shift; done; shift
  local input="$1" want_rc="$2" want_out="$3" out rc
  rm -f "$W/ran"
  set +e
  out=$(printf "$input" | "${gate[@]}" 2>&1); rc=$?
  set -e
  local ran=no; [[ -e "$W/ran" ]] && ran=yes
  local want_ran=no; [[ "$want_rc" == 0 ]] && want_ran=yes
  if [[ "$rc" == "$want_rc" && "$out" == "$want_out" && "$ran" == "$want_ran" ]]; then
    ok "$name"
  else
    bad "$name: rc=$rc (want $want_rc) out='$out' (want '$want_out') ran=$ran"
  fi
}

cases() {  # $@ = gate prefix, e.g. ./gate or qemu ./gate
  local G=("$@") R="touch $W/ran"
  set +e; "${G[@]}" </dev/null >/dev/null 2>&1; local rc=$?; set -e
  [[ "$rc" == 2 ]] && ok "no KEYFILE argument exits 2" || bad "no KEYFILE argument: rc=$rc"
  run_case "right key opens the shell"          "${G[@]}" "$W/key.sha256" -- "$KEY\n$R; echo OPENED\n" 0 OPENED
  run_case "right key with CR LF"               "${G[@]}" "$W/key.sha256" -- "$KEY\r\n$R; echo OPENED\n" 0 OPENED
  run_case "bytes after the key reach the shell" "${G[@]}" "$W/key.sha256" -- "$KEY\n$R\necho A\necho B\n" 0 $'A\nB'
  run_case "wrong key"                          "${G[@]}" "$W/key.sha256" -- "x$KEY\n$R; echo OPENED\n" 1 denied
  run_case "key with trailing space"            "${G[@]}" "$W/key.sha256" -- "$KEY \n$R; echo OPENED\n" 1 denied
  run_case "key-less client (command first)"    "${G[@]}" "$W/key.sha256" -- "$R; echo OPENED\n" 1 denied
  run_case "empty first line"                   "${G[@]}" "$W/key.sha256" -- "\n$R; echo OPENED\n" 1 denied
  run_case "key without a newline, then EOF"    "${G[@]}" "$W/key.sha256" -- "$KEY" 1 denied
  run_case "no input at all"                    "${G[@]}" "$W/key.sha256" -- "" 1 denied
  run_case "256-byte key accepted"              "${G[@]}" "$W/long.sha256" -- "$LONG\n$R; echo OPENED\n" 0 OPENED
  run_case "257-byte line refused"              "${G[@]}" "$W/long.sha256" -- "${LONG}k\n$R; echo OPENED\n" 1 denied
  run_case "missing digest file"                "${G[@]}" "$W/none.sha256" -- "$KEY\n$R; echo OPENED\n" 1 denied
  run_case "uppercase digest file"              "${G[@]}" "$W/upper.sha256" -- "$KEY\n$R; echo OPENED\n" 1 denied
  run_case "63-digit digest file"               "${G[@]}" "$W/short.sha256" -- "$KEY\n$R; echo OPENED\n" 1 denied
  run_case "digest file with trailing junk"     "${G[@]}" "$W/trailing.sha256" -- "$KEY\n$R; echo OPENED\n" 1 denied
  # A client that connects and says nothing must not hold the slot forever.
  local t0=$SECONDS
  set +e; "${G[@]}" "$W/key.sha256" < <(sleep 30) >/dev/null 2>&1; rc=$?; set -e
  local dt=$((SECONDS - t0))
  [[ "$rc" != 0 && "$dt" -ge 14 && "$dt" -le 20 ]] \
    && ok "silent client cut off after ${dt}s (rc=$rc)" || bad "silent client: rc=$rc after ${dt}s"
}

echo "==> 1) native build"
gcc -O2 -Wall -Wextra -Werror -o "$W/gate" "$SRC"
cases "$W/gate"

echo "==> 2) static AArch64 build under qemu-user"
QEMU="$(command -v qemu-aarch64-static || command -v qemu-aarch64 || true)"
if command -v aarch64-linux-gnu-gcc >/dev/null && [[ -n "$QEMU" ]]; then
  aarch64-linux-gnu-gcc -O2 -Wall -Wextra -Werror -static -o "$W/gate-arm" "$SRC"
  cases "$QEMU" "$W/gate-arm"
elif [[ "${REQUIRE_AARCH64:-0}" == 1 ]]; then
  echo "  FAIL: no aarch64-linux-gnu-gcc or qemu-aarch64 (REQUIRE_AARCH64=1)"
  FAIL=$((FAIL + 1))
else
  echo "  (skipped: no aarch64-linux-gnu-gcc or qemu-aarch64; the builder runs its own qemu check)"
fi

echo "==> 3) end to end: busybox tcpsvd + camsh.py"
# CAMERA_ROOTFS=<unpacked camera rootfs> runs the camera's own busybox tcpsvd
# under qemu-user (it then starts the native gate); otherwise the host busybox.
BB=()
if [[ -n "${CAMERA_ROOTFS:-}" && -n "$QEMU" && -x "$CAMERA_ROOTFS/bin/busybox" ]]; then
  BB=("$QEMU" -L "$CAMERA_ROOTFS" "$CAMERA_ROOTFS/bin/busybox")
elif command -v busybox >/dev/null; then
  BB=(busybox)
fi
if [[ ${#BB[@]} -gt 0 ]] && "${BB[@]}" --list | grep -qx tcpsvd; then
  echo "  tcpsvd from: ${BB[*]}"
  PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
  # S36_RootShell's own line, with the camera paths swapped for the test ones.
  LINE=$(grep -E '^[^#]*tcpsvd ' "$ROOT/runtime/rootshell/S36_RootShell")
  [[ "$LINE" == 'tcpsvd -vE -c 4 "$BIND" 2323 /usr/bin/rootshell_gate /etc/soccercam_rootshell.sha256 >/dev/null 2>&1 &' ]] \
    && ok "S36_RootShell starts tcpsvd through the gate" || bad "S36_RootShell line changed: $LINE"
  "${BB[@]}" tcpsvd -vE -c 4 127.0.0.1 "$PORT" "$W/gate" "$W/key.sha256" >/dev/null 2>&1 &
  SVD_PID=$!
  for _ in $(seq 50); do python3 -c "import socket; socket.create_connection(('127.0.0.1',$PORT),1).close()" 2>/dev/null && break; sleep 0.1; done
  PYTHONPATH="$ROOT/runtime" python3 - "$PORT" "$KEY" "$W" <<'EOF' && ok "camsh: right key runs; wrong key (also a 2 MiB upload) and no key refused; nothing ran" || bad "camsh end to end"
import os, sys, camsh
port, key, w = int(sys.argv[1]), sys.argv[2], sys.argv[3]
os.environ.pop("CAMSH_KEY_FILE", None)
os.environ["CAMSH_KEY"] = key
assert camsh.sh("echo OPENED; id -u", host="127.0.0.1", port=port).split() == ["OPENED", str(os.getuid())]
kf = os.path.join(w, "keyfile"); open(kf, "w").write(key + "\n")
del os.environ["CAMSH_KEY"]; os.environ["CAMSH_KEY_FILE"] = kf
assert camsh.sh("echo FROMFILE", host="127.0.0.1", port=port).strip() == "FROMFILE"
del os.environ["CAMSH_KEY_FILE"]; os.environ["CAMSH_KEY"] = "0" * 64
try:
    camsh.sh(f"touch {w}/ran2", host="127.0.0.1", port=port); raise SystemExit("wrong key ran")
except camsh.CameraKeyRefused:
    pass
try:  # a wrong-key upload larger than a socket buffer still reads "denied"
    camsh.put_file("/tmp/x.txt", ("x" * 63 + "\n") * (2 << 14), host="127.0.0.1", port=port)
    raise SystemExit("wrong-key upload ran")
except camsh.CameraKeyRefused:
    pass
del os.environ["CAMSH_KEY"]
try:
    camsh.sh(f"touch {w}/ran2", host="127.0.0.1", port=port); raise SystemExit("no key ran")
except camsh.CameraKeyMissing:
    pass
assert not os.path.exists(os.path.join(w, "ran2"))
EOF
else
  # Not a skip: without part 3 nothing has shown camsh and tcpsvd working with
  # the gate, so a run that cannot do it must not report green.
  echo "  FAIL: no busybox for tcpsvd (install busybox, or set CAMERA_ROOTFS=<unpacked rootfs>)"
  FAIL=$((FAIL + 1))
fi

echo
echo "$PASS passed, $FAIL failed"
[[ "$FAIL" == 0 ]]
