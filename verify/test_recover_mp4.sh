#!/bin/bash
# Repeatable end-to-end test of the power-cut recovery binary (recover_mp4).
#
# Takes a GOOD recording from the camera (one that still has its moov), simulates
# loss of the index with and without the camera's front padding, then repeats
# the front-padding case with the tail chopped to simulate a cut mid-write.
# For the clean case it also asserts the recovered video+audio sample tables are
# byte-identical to the original and that the recovered audio PCM matches bit-for-bit.
#
# This is the gate that must pass before trusting a comprehensive build's recovery.
#
# Prereqs (build host): aarch64-linux-gnu-gcc, qemu-aarch64-static, ffmpeg/ffprobe,
#   python3, and — for AUDIO recovery — the Helix AAC source fetched per
#   recover/helix/README.md (absent => the test exercises video-only recovery).
#
# Run it on a recording of EACH camera generation you ship to. The 7680x2160 variable-frame-rate
# firmware writes hvcC/stts/mdat differently from older recordings (zero-padded PPS, a zero-duration
# last sample, parameter sets ahead of every keyframe); a reference of that kind exercises those paths
# in steps 2-7, and a tool that only knew the older layout rejects it as a reference or splits it
# into the wrong samples (step 3 then reports hundreds of extra samples).
#
# Usage: bash verify/test_recover_mp4.sh <good_recording.mp4> [chop_bytes]
set -euo pipefail
GOOD="${1:?usage: bash verify/test_recover_mp4.sh <good_recording.mp4> [chop_bytes]}"
CHOP="${2:-1300000}"
[ -f "$GOOD" ] || { echo "ERROR: $GOOD not found"; exit 1; }
# Use NATIVE Linux ffmpeg/ffprobe (apt install ffmpeg) — a Windows ffmpeg.exe under WSL
# can't read the Linux work dir, so install the native package on the build host.
FFMPEG=ffmpeg; FFPROBE=ffprobe
for t in aarch64-linux-gnu-gcc qemu-aarch64-static python3 "$FFMPEG" "$FFPROBE"; do
  command -v "$t" >/dev/null || { echo "ERROR: need $t on PATH (apt install squashfs-tools gcc-aarch64-linux-gnu qemu-user-static ffmpeg)"; exit 1; }
done

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REC="$HERE/../recover"
HELIX="$REC/helix"
W="$(mktemp -d)"; trap "rm -rf '$W'" EXIT

echo "==> 1) build recover_mp4 (aarch64, static)"
if [ -d "$HELIX/ESP8266Audio/src/libhelix-aac" ] && [ -f "$HELIX/compat/Arduino.h" ]; then
  SRC="$HELIX/ESP8266Audio/src/libhelix-aac"
  mkdir -p "$W/hx"
  for c in "$SRC"/*.c; do
    aarch64-linux-gnu-gcc -O2 -DNDEBUG -DARDUINO -Wno-format -ffunction-sections -fdata-sections \
      -I"$HELIX/compat" -I"$SRC" -c "$c" -o "$W/hx/$(basename "$c" .c).o"
  done
  aarch64-linux-gnu-ar rcs "$W/hx/libhelixaac.a" "$W/hx"/*.o
  aarch64-linux-gnu-gcc -O2 -DNDEBUG -DARDUINO -static -I"$HELIX/compat" -I"$SRC" \
    "$REC/recover_mp4.c" "$W/hx/libhelixaac.a" -o "$W/recover_mp4"
  AUDIO=1; echo "   built WITH audio (Helix linked)"
else
  aarch64-linux-gnu-gcc -O2 -DNDEBUG -DNO_AUDIO -static "$REC/recover_mp4.c" -o "$W/recover_mp4"
  AUDIO=0; echo "   built VIDEO-ONLY (Helix source absent; see recover/helix/README.md)"
fi

# ---- helpers ----
strip() {  # strip <src> <dst> <chop_bytes> <front|append>
  python3 - "$1" "$2" "$3" "$4" <<'PY'
import struct,sys
src,dst,chop,layout=sys.argv[1],sys.argv[2],int(sys.argv[3]),sys.argv[4]
d=open(src,"rb").read(); o=0; out=bytearray()
while o+8<=len(d):
    sz=struct.unpack(">I",d[o:o+4])[0]; t=d[o+4:o+8]
    if sz==1: sz=struct.unpack(">Q",d[o+8:o+16])[0]
    elif sz==0: sz=len(d)-o
    if sz<8 or o+sz>len(d): sys.exit(f"invalid source box {t!r} at {o}")
    if t==b"moov" and layout=="front": out+=struct.pack(">I4s",sz,b"skip")+bytes(sz-8)
    elif t!=b"moov" and (layout=="front" or t not in (b"skip",b"free")): out+=d[o:o+sz]
    o+=sz
if chop: out=out[:len(out)-chop]
open(dst,"wb").write(out)
PY
}
decode_ok() {  # decode_ok <file>  -> prints stream summary, fails on decode error
  local err
  "$FFPROBE" -v error -show_entries stream=codec_type,nb_frames,duration -of csv=p=0 "$1"
  err="$("$FFMPEG" -nostdin -v error -xerror -threads 2 -i "$1" -f null - 2>&1)" || {
    printf '%s\n' "$err" >&2; return 1;
  }
  [[ -z "$err" ]] || { printf '%s\n' "$err" >&2; return 1; }
}
repair() {  # repair <file> <front|append>
  local stamp output
  stamp="$(stat -c %y "$1")"
  output="$(qemu-aarch64-static "$W/recover_mp4" "$1" "$GOOD" 2>&1)" || {
    printf '%s\n' "$output" >&2; return 1;
  }
  printf '%s\n' "$output"
  [[ "$(stat -c %y "$1")" == "$stamp" ]] || { echo '   mtime changed' >&2; return 1; }
  case "$2" in
    front) grep -Fq 'wrote into the front hole' <<<"$output" ;;
    append) grep -Fq 'appended' <<<"$output" ;;
  esac
}
probe() {
  local before after rc=0 output
  before="$(stat -c %y "$1");$(sha256sum "$1")"
  output="$(qemu-aarch64-static "$W/recover_mp4" --probe "$1" "$GOOD" 2>&1)" || rc=$?
  printf '%s\n' "$output"
  [[ $rc -eq 4 && "$output" == PROBE* ]] || { echo "   unexpected probe result: $rc" >&2; return 1; }
  after="$(stat -c %y "$1");$(sha256sum "$1")"
  [[ "$after" == "$before" ]] || { echo '   probe changed the file' >&2; return 1; }
}

echo "==> 2) CLEAN orphan (native front padding)"
strip "$GOOD" "$W/clean.mp4" 0 front
probe "$W/clean.mp4"
repair "$W/clean.mp4" front
decode_ok "$W/clean.mp4"

echo "==> 3) byte-exactness vs original (clean case)"
python3 - "$GOOD" "$W/clean.mp4" "$AUDIO" <<'PY'
import struct,sys
def tracks(p):
    d=open(p,"rb").read()
    def walk(b,s,e):
        o=s;r=[]
        while o+8<=e:
            sz=struct.unpack(">I",b[o:o+4])[0];t=b[o+4:o+8];h=8
            if sz==1:sz=struct.unpack(">Q",b[o+8:o+16])[0];h=16
            elif sz==0:sz=e-o
            r.append((t,o,sz,h));o+=sz if sz>0 else e
        return r
    def fa(b,s,e,tag):
        r=[]
        for t,o,sz,h in walk(b,s,e):
            if t==tag:r.append((o,sz,h))
            if t in(b"moov",b"trak",b"mdia",b"minf",b"stbl"):r+=fa(b,o+h,o+sz,tag)
        return r
    mo=[x for x in walk(d,0,len(d)) if x[0]==b"moov"][0];ms,me=mo[1]+mo[3],mo[1]+mo[2];out={}
    for to,tsz,_ in fa(d,ms,me,b"trak"):
        h=fa(d,to+8,to+tsz,b"hdlr")[0];ty=d[h[0]+16:h[0]+20]
        sz=fa(d,to+8,to+tsz,b"stsz")[0];b=d[sz[0]+8:sz[0]+sz[1]]
        ss=struct.unpack(">I",b[4:8])[0];cnt=struct.unpack(">I",b[8:12])[0]
        out[ty]=[ss]*cnt if ss else list(struct.unpack(">%dI"%cnt,b[12:12+4*cnt]))
    return out
a,b=tracks(sys.argv[1]),tracks(sys.argv[2]);audio=sys.argv[3]=="1";ok=True
for ty in ([b"vide",b"soun"] if audio else [b"vide"]):
    ra,rb=a.get(ty,[]),b.get(ty,[])
    m=sum(1 for i in range(min(len(ra),len(rb))) if ra[i]!=rb[i])
    s="OK" if (ra==rb) else "MISMATCH"
    # With no audio after it, the last picture of a file cannot be confirmed complete, so the
    # tool withholds it. Accept exactly that one missing sample, and only for a video-only reference.
    if ra!=rb and ty==b"vide" and b"soun" not in a and rb==ra[:-1]:
        s="OK (final picture withheld, video-only reference)"
    elif ra!=rb: ok=False
    print(f"   {ty.decode()}: ref={len(ra)} rec={len(rb)} size_mismatches={m} [{s}]")
sys.exit(0 if ok else 1)
PY

echo "==> 4) audio PCM bit-identical (clean case)"
REF_AUDIO="$("$FFPROBE" -v error -select_streams a -show_entries stream=index -of csv=p=0 "$GOOD")"
if [ "$AUDIO" = 1 ] && [ -n "$REF_AUDIO" ]; then
  rec_pcm="$("$FFMPEG" -nostdin -v error -xerror -i "$W/clean.mp4" -map 0:a -f s16le - | sha256sum)"
  ref_pcm="$("$FFMPEG" -nostdin -v error -xerror -i "$GOOD" -map 0:a -f s16le - | sha256sum)"
  [[ "$rec_pcm" == "$ref_pcm" ]] || { echo '   recovered PCM differs from reference' >&2; exit 1; }
  echo "   matched: $rec_pcm"
else echo "   (skipped: video-only build, or a reference without an audio track)"; fi

echo "==> 5) CLEAN orphan (no front padding)"
strip "$GOOD" "$W/append.mp4" 0 append
repair "$W/append.mp4" append
decode_ok "$W/append.mp4"

echo "==> 5b) wall-clock duration override (REC_TOTAL_SECONDS)"
# Video-only: the override sets the video length. With audio recovered, the
# audio sample clock sets it and the override must be ignored (A/V stay in sync).
strip "$GOOD" "$W/dur.mp4" 0 append
REC_TOTAL_SECONDS=123 qemu-aarch64-static "$W/recover_mp4" "$W/dur.mp4" "$GOOD" >/dev/null 2>&1
vdur="$("$FFPROBE" -v error -select_streams v:0 -show_entries stream=duration -of csv=p=0 "$W/dur.mp4")"
adur="$("$FFPROBE" -v error -select_streams a:0 -show_entries stream=duration -of csv=p=0 "$W/dur.mp4")"
if [ -n "$adur" ]; then want="$adur"; why="audio clock wins"; else want=123; why="override applied"; fi
python3 -c "import sys; sys.exit(0 if abs(float(sys.argv[1])-float(sys.argv[2]))<1.5 else 1)" "$vdur" "$want"   || { echo "   video duration $vdur s, expected about $want ($why)" >&2; exit 1; }
decode_ok "$W/dur.mp4"
echo "   video duration $vdur s ($why)"

echo "==> 6) POWER-CUT orphan (moov removed + ${CHOP}B tail chopped)"
strip "$GOOD" "$W/cut.mp4" "$CHOP" front
repair "$W/cut.mp4" front
decode_ok "$W/cut.mp4"
python3 - "$FFPROBE" "$GOOD" "$W/cut.mp4" <<'PY'
import json
import subprocess
import sys

ffprobe, good, cut = sys.argv[1:]

def video_hashes(path):
    data = subprocess.check_output([
        ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets",
        "-show_data_hash", "SHA256", "-show_entries", "packet=data_hash", "-of", "json", path,
    ])
    return [packet["data_hash"] for packet in json.loads(data)["packets"]]

reference, recovered = video_hashes(good), video_hashes(cut)
if not recovered or recovered != reference[:len(recovered)]:
    sys.exit("truncated recording is not a prefix of complete source video frames")
print(f"   verified {len(recovered)} complete video packets")
PY

echo "==> 7) split slice headers and damaged reference parameters"
python3 - "$GOOD" "$W" <<'PY'
import struct
import sys
from pathlib import Path

reference, work = map(Path, sys.argv[1:])
length = struct.pack(">I", 8)
first_slice = length + b"\x02\x01\x80\0\0\0\0\0"
continuation = length + b"\x02\x01\0\0\0\0\0\0"
for count in range(8):
    payload = first_slice * 2 + continuation[:count]
    (work / f"half-slice-{count}.mp4").write_bytes(
        struct.pack(">I4s", len(payload) + 8, b"mdat") + payload
    )
payload = first_slice * 2 + b"\x00\x40"
(work / "short-trailing-data.mp4").write_bytes(
    struct.pack(">I4s", len(payload) + 8, b"mdat") + payload
)

data = bytearray(reference.read_bytes())
box = data.index(b"hvcC")
config = box + 4
assert data[config] == 1
offset = config + 23
for _ in range(data[config + 22]):
    nal_type = data[offset] & 63
    count = int.from_bytes(data[offset + 1 : offset + 3], "big")
    offset += 3
    for _ in range(count):
        size = int.from_bytes(data[offset : offset + 2], "big")
        offset += 2
        if nal_type == 34:
            damaged_header = bytearray(data)
            damaged_header[offset + 1] &= 0xF8
            (work / "damaged-header.mp4").write_bytes(damaged_header)
            damaged_id = bytearray(data)
            damaged_id[offset + 2] = 0x82  # PPS ID zero, SPS ID prefix outside 0..15.
            (work / "damaged-pps-sps-id.mp4").write_bytes(damaged_id)
            data[offset + 2 : offset + size] = bytes(size - 2)
            (work / "damaged-pps-body.mp4").write_bytes(data)
            sys.exit(0)
        offset += size
sys.exit("reference has no PPS to test")
PY
for count in {0..7}; do
  probe "$W/half-slice-$count.mp4" | grep -F 'frames=1 '
done
probe "$W/short-trailing-data.mp4" | grep -F 'frames=2 '
rc=0
qemu-aarch64-static "$W/recover_mp4" --has-index "$GOOD" || rc=$?
[[ $rc -eq 2 ]] || { echo "good reference rejected (rc=$rc)" >&2; exit 1; }
for damage in header pps-sps-id pps-body; do
  rc=0
  qemu-aarch64-static "$W/recover_mp4" --has-index "$W/damaged-$damage.mp4" || rc=$?
  [[ $rc -eq 3 ]] || { echo "damaged $damage reference accepted (rc=$rc)" >&2; exit 1; }
done

echo "==> PASS: front and appended indexes, read-only probe, unchanged mtime and clean decode."
