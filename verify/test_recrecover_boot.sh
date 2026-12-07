#!/bin/bash
# Test the pre-app recovery control flow on Linux with a synthetic block device.
# Run in an isolated test environment that permits mknod. Mount, umount and
# blkid are stubs. No real device is mounted or opened.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
script=${1:-"$here/../runtime/recover/S35_RecRecover"}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

export TEST_PID="$work/tool.pid"
export TEST_TRACE="$work/trace"
export RECOVER_PRE_MNT="$work/card"
export RECOVER_PRE_LOG="$work/pre.log"
export RECOVER_MOUNTS="$work/mounts"
export RECOVER_TOOL="$work/bin/recover_mp4"
export RECOVER_DEV_WAIT=0
export RECOVER_LIMIT=1
export RECOVER_DEVS="$work/card-device"

mkdir -p "$work/bin" "$RECOVER_PRE_MNT/Mp4Record/20261206" "$RECOVER_PRE_MNT/recover"
mknod "$RECOVER_DEVS" b 240 0
touch "$RECOVER_PRE_MNT/Mp4Record/20261206/RecM09_20261206_000000_000000.mp4"

cat >"$work/bin/blkid" <<'STUB'
#!/bin/sh
test "$1" = "$RECOVER_DEVS" || exit 1
printf '%s TYPE="%s"\n' "$1" "$TEST_FS"
STUB
cat >"$work/bin/mount" <<'STUB'
#!/bin/sh
test "$5" = "$RECOVER_DEVS" && test "$6" = "$RECOVER_PRE_MNT" || exit 1
printf 'mount\n' >> "$TEST_TRACE"
STUB
cat >"$work/bin/umount" <<'STUB'
#!/bin/sh
if [ -f "$TEST_PID" ]; then
    p=$(cat "$TEST_PID")
    if [ -r "/proc/$p/stat" ] && [ "$(awk '{print $3}' "/proc/$p/stat" 2>/dev/null)" != Z ]; then
        printf 'mount still held by recovery tool\n' >> "$TEST_TRACE"
        exit 1
    fi
fi
printf 'umount\n' >> "$TEST_TRACE"
STUB
printf '#!/bin/sh\nexit 0\n' > "$work/bin/sync"
cat >"$work/bin/recover_mp4" <<'STUB'
#!/bin/sh
kind=reference
test "$1" != --probe || kind=probe
if [ "$kind" = "$TEST_HANG" ]; then
    echo "$$" > "$TEST_PID"
    exec sleep 12
fi
test "$kind" != probe || { echo 'PROBE mock'; exit 4; }
exit 2
STUB
chmod +x "$work/bin/"*
export PATH="$work/bin:$PATH"

export TEST_FS=vfat TEST_HANG=none
: > "$RECOVER_MOUNTS"
RECOVER_DEVS="$work/absent" sh "$script" pre
grep -q 'no card device' "$RECOVER_PRE_LOG"
printf '%s %s vfat rw 0 0\n' "$RECOVER_DEVS" "$RECOVER_PRE_MNT" > "$RECOVER_MOUNTS"
sh "$script" pre
grep -q 'already mounted' "$RECOVER_PRE_LOG"
: > "$RECOVER_MOUNTS"
TEST_FS=ext4 sh "$script" pre
grep -q "filesystem 'ext4' not handled" "$RECOVER_PRE_LOG"
test ! -e "$TEST_TRACE"

sh "$script" pre
test "$(cat "$TEST_TRACE")" = $'mount\numount'

for hang in probe reference; do
    : > "$TEST_TRACE"
    rm -f "$TEST_PID"
    TEST_HANG="$hang" sh "$script" pre
    test -s "$TEST_PID"
    grep -q 'repair passed' "$RECOVER_PRE_LOG"
    if [ "$(cat "$TEST_TRACE")" != $'mount\numount' ]; then
        cat "$TEST_TRACE" >&2
        echo "watchdog left the $hang tool alive" >&2
        exit 1
    fi
done

echo 'PASS: pre-app recovery skips unsafe mounts and cleans up both stalled tool paths.'
