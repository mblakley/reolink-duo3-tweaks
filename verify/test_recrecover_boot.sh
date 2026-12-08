#!/bin/bash
# Test the pre-app recovery control flow on Linux with a synthetic block device.
# Run in an isolated test environment that permits mknod. Mount, umount and
# blkid are stubs. No real device is mounted or opened.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
script=${1:-"$here/../runtime/recover/S35_RecRecover"}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

if [[ $# -ge 2 ]]; then
    export RECOVER_WATCHDOG=$2
else
    "${CC:-cc}" -DNO_AUDIO -O2 "$here/../recover/recover_mp4.c" -o "$work/recover_watchdog"
    export RECOVER_WATCHDOG="$work/recover_watchdog"
fi

export TEST_PID="$work/tool.pid"
export TEST_TRACE="$work/trace"
export RECOVER_PRE_MNT="$work/card"
export RECOVER_PRE_LOG="$work/pre.log"
export RECOVER_MOUNTS="$work/mounts"
export RECOVER_TOOL="$work/bin/recover_mp4"
export RECOVER_DEV_WAIT=0
export RECOVER_LIMIT=1
export RECOVER_DEVS="$work/card-device"
export TEST_FAIL_UMOUNT=0 TEST_RECOVER=0

mkdir -p "$work/bin" "$RECOVER_PRE_MNT/Mp4Record/20261206" "$RECOVER_PRE_MNT/recover"
mknod "$RECOVER_DEVS" b 240 0
touch "$RECOVER_PRE_MNT/Mp4Record/20261206/RecM09_20261206_000000_000000_offline.mp4"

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
if [ "$TEST_FAIL_UMOUNT" = 1 ]; then
    echo "umount failed ($*)" >> "$TEST_TRACE"
    exit 1
fi
if [ -f "$TEST_PID" ]; then
    while read -r p; do
        if [ -r "/proc/$p/stat" ] && [ "$(awk '{print $3}' "/proc/$p/stat" 2>/dev/null)" != Z ]; then
            printf 'mount still held by recovery tool\n' >> "$TEST_TRACE"
            exit 1
        fi
    done < "$TEST_PID"
fi
printf 'umount\n' >> "$TEST_TRACE"
STUB
printf '%s\n' '#!/bin/sh' 'echo "global sync invoked" >> "$TEST_TRACE"' 'exit 1' > "$work/bin/sync"
cat >"$work/bin/recover_mp4" <<'STUB'
#!/bin/sh
kind=reference
test "$1" != --probe || kind=probe
test "$1" != --stage-prefix || kind=repair
if [ "$kind" = "$TEST_HANG" ]; then
    echo "$$" > "$TEST_PID"
    sleep 12 &
    echo "$!" >> "$TEST_PID"
    wait "$!"
fi
test "$kind" != probe || { echo 'PROBE mock'; exit 4; }
if [ "$kind" = repair ]; then
    case "$3" in
        *_000000_000000_offline.mp4)
            state=$2.recover-state
            staged=$2.recovering
            dest=${3%000000_offline.mp4}000058_offline.mp4
            if [ "$TEST_RECOVER" = 1 ] && [ -f "$3" ]; then
                : > "$state"
                mv "$3" "$staged" || exit 1
            fi
            [ -f "$state" ] || exit 2
            if [ -f "$staged" ]; then
                [ ! -e "$dest" ] || exit 1
                mv "$staged" "$dest" || exit 1
            fi
            [ -f "$dest" ] && rm "$state" || exit 1
            printf 'RECOVERED_DURATION_SEC=58\nRECOVERED_PATH=%s\n' "$dest"
            exit 0 ;;
    esac
fi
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

rc=0
"$RECOVER_WATCHDOG" --watch-worker 10 sh -c 'sleep 12 & echo "$!" > "$TEST_PID"; exit 7' || rc=$?
test "$rc" -eq 7
test ! -e "/proc/$(cat "$TEST_PID")"

: > "$TEST_TRACE"
TEST_FAIL_UMOUNT=1 sh "$script" pre
grep -q 'could not release card' "$RECOVER_PRE_LOG"
! grep -q 'card released\|lazy\|global sync invoked' "$RECOVER_PRE_LOG" "$TEST_TRACE"

orphan="$RECOVER_PRE_MNT/Mp4Record/20261206/RecM09_20261206_000000_000000_offline.mp4"
destination="$RECOVER_PRE_MNT/Mp4Record/20261206/RecM09_20261206_000000_000058_offline.mp4"
printf '%s' repaired > "$orphan"
printf '%s' existing > "$destination"
TEST_RECOVER=1 sh "$script" pre
test "$(cat "$destination")" = existing
test ! -e "$orphan"
receipt="$RECOVER_PRE_MNT/recover/pending/20261206/${orphan##*/}.recover-state"
test "$(cat "${receipt%.recover-state}.recovering")" = repaired
rm "$destination"
TEST_RECOVER=1 sh "$script" pre
test ! -e "$orphan"
test "$(cat "$destination")" = repaired
mkdir -p "${receipt%/*}"
: > "$receipt"
sh "$script" pre
test ! -e "$receipt"
test ! -d "${receipt%/*}"
test "$(cat "$destination")" = repaired

echo 'PASS: mount safeguards, tool descendants, truthful release, hidden collision retry and receipt-only recovery.'
