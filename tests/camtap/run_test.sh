#!/usr/bin/env bash
# Exercises the camtap shim against a fake V4L2 camera (no Frame needed). Needs a writable /dev (e.g. a container
# or root) for the fake /dev/video77 path. Usage: tests/camtap/run_test.sh <build-dir>
set -euo pipefail
B=$(cd "${1:-build}" && pwd)
SRC=$(cd "$(dirname "$0")" && pwd)
touch /dev/video77 2>/dev/null || { echo "skip: can't create /dev/video77"; exit 0; }
g++ -std=c++17 -O2 -shared -fPIC -fvisibility=hidden "$SRC/fake_v4l2.cpp" -o "$B/libfake_v4l2.so" -ldl
g++ -std=c++17 -O2 "$SRC/fake_xrservice.cpp" -o "$B/XRService"
mkdir -p "/run/user/$(id -u)"
OUT=$(mktemp -d)
HOME=$OUT "$B/fht_camtap_dump" 3 > "$OUT/dump.log" 2>&1 &
sleep 0.5
LD_PRELOAD="$B/libfht_camtap.so $B/libfake_v4l2.so" "$B/XRService" 4
wait
cat "$OUT/dump.log"
grep -q "video77  frames" "$OUT/dump.log" && ls "$OUT"/fht_camtap_*/video77_a.png "$OUT"/fht_camtap_*/video77_b.png >/dev/null && echo "camtap test: PASS"
rm -f /dev/video77
