#!/usr/bin/env bash
# Runs the harness under Wine (xvfb + Mesa lavapipe) and verifies every take with check_take.py.
# needs: wine64, xvfb, mesa-vulkan-drivers, python3-pil.  Run ./build.sh first.
set -uo pipefail
cd "$(dirname "$0")/.."
WINE=${WINE:-/usr/lib/wine/wine64}; pass=0; fail=0
run() { # api num den frames [lagMs]
  local d=out/$1_$2_$3_$4_${5:-0}; rm -rf $d; mkdir -p $d
  local W="Z:$(echo $PWD/$d | sed 's#/#\\#g')"
  (cd build && WINEDEBUG=-all timeout 300 xvfb-run -a -s '-screen 0 1024x768x24' $WINE wine_harness.exe $1 "$W" $2 $3 $4 ${5:-0}) 2>&1 | tr -d '\r' | grep status=
  if python3 -W ignore tests/check_take.py "$(ls -d $d/take_* | head -1)" $d/harness_$1.csv $2 $3 $4; then pass=$((pass+1)); else fail=$((fail+1)); fi
}
for a in d3d11 d3d10 d3d9 gl; do run $a 30 1 90; done
run d3d11 30000 1001 120; run gl 60 1 120; run d3d9 24000 1001 48; run d3d11 144 1 144
run d3d11 30 1 60 40; run gl 60 1 60 25; run d3d10 30 1 600
echo "MATRIX: $pass passed, $fail failed"; exit $fail
