// FrameLock shared control block: launcher <-> injected hook DLL.
// Named section  Local\FrameLock_<pid>  is created by the launcher (or tests/wine_harness.cpp) BEFORE injection.
// Fixed-width layout, identical for 32- and 64-bit builds (a 64-bit launcher may drive a 32-bit game).
#pragma once
#include <windows.h>

#define FL_SHARED_FMT L"Local\\FrameLock_%lu"
#define FL_MAGIC      0x4B4C4D46   /* 'FMLK' */
#define FL_VERSION    1

#pragma pack(push, 8)
struct FLShared {
    LONG     magic;          // launcher writes FL_MAGIC
    LONG     version;        // launcher may leave 0 (= FL_VERSION); hook writes FL_VERSION back
    LONG     fpsNum;         // capture rate fpsNum/fpsDen: game time advances EXACTLY this per captured frame
    LONG     fpsDen;
    LONG     wantRecord;     // launcher -> hook: 1 = start at next present (hook clears it)
    LONG     wantStop;       // launcher -> hook: 1 = stop after the next captured frame (manual takes)
    LONG     testFrames;     // >0: stop automatically after exactly this many frames, final status "TEST COMPLETE ..."
    LONG     jpegQuality;    // 1..100, 0 = default 95
    LONG     hooksReady;     // hook -> launcher
    LONG     isRecording;    // hook -> launcher
    LONGLONG framesQueued;   // frames captured on the game thread (current take)
    LONGLONG framesSaved;    // frames written to disk (current take)
    LONGLONG framesFailed;   // capture/encode/write failures; >0 => take invalid, final status "ERROR ..."
    LONGLONG spinLeakTicks;  // ticks the frozen clock was nudged forward to break a game's busy-wait (0 = exact take)
    WCHAR    api[16];        // "d3d11" | "d3d10" | "d3d9" | "gl"
    WCHAR    outDir[MAX_PATH];
    WCHAR    takeDir[MAX_PATH];
    WCHAR    status[256];    // READY | RECORDING | FINALIZING | TEST COMPLETE | SAVED | ERROR
};
#pragma pack(pop)

static_assert(sizeof(FLShared) == 10 * 4 + 4 * 8 + 2 * (16 + MAX_PATH + MAX_PATH + 256), "FLShared must not depend on bitness");
