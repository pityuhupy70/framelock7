#!/usr/bin/env bash
# Cross-build FrameLockHook64.dll + tests/wine_harness.exe with MinGW-w64 (Ubuntu: g++-mingw-w64-x86-64).
set -euo pipefail
cd "$(dirname "$0")"
MH=src/third_party/minhook
mkdir -p build
for f in buffer hook trampoline hde/hde64; do x86_64-w64-mingw32-gcc -O2 -I$MH/include -c $MH/src/$f.c -o build/$(basename $f).o; done
LIBS="-static -static-libgcc -static-libstdc++ -ld3d11 -ld3d10 -ld3d9 -ldxgi -lopengl32 -lgdi32 -luser32 -luuid"
x86_64-w64-mingw32-g++ -O2 -std=c++17 -shared -o build/FrameLockHook64.dll src/hook.cpp build/*.o $LIBS
x86_64-w64-mingw32-g++ -O1 -std=c++17 -municode -o build/wine_harness.exe tests/wine_harness.cpp $LIBS
echo "built: build/FrameLockHook64.dll build/wine_harness.exe"
