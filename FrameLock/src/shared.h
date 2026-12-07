// FrameLock - shared memory layout between launcher (UI) and hook DLL
#pragma once
#include <windows.h>

#define FL_MAGIC 0x464C4B37u                      // review7: clock policy + hold-release fields (launcher and DLL must match)
#define FL_SHARED_FMT L"Local\\FrameLock_%lu"   // %lu = target process id

#define FL_MODE_LOCKED   0   // offline export: game clock stepped exactly 1/FPS per captured frame
#define FL_MODE_REALTIME 1   // real-time capture: clock untouched, every presented frame is saved

// review7: LOCKED-mode clock policy.
#define FL_CLOCK_AUTO    0   // hold each step's timestamp; if the game polls the clock in a wait loop (frame limiter)
                             // for longer than the adaptive hold, reads return the NEXT boundary B(n+1), never beyond
#define FL_CLOCK_STRICT  1   // never release a held boundary (games with clock-based frame limiters will stall)

#define FL_RESULT_NONE    0
#define FL_RESULT_RUNNING 1
#define FL_RESULT_OK      2
#define FL_RESULT_FAILED  3

#pragma pack(push, 8)
struct FLShared {
    DWORD          magic;
    volatile LONG  hooksReady;      // DLL: 1 once time hooks are active
    volatile LONG  wantRecord;      // UI / F9 hotkey: 1 = record, 0 = stop
    volatile LONG  isRecording;     // DLL: actual state
    volatile LONG  fpsNum;          // e.g. 24 or 24000
    volatile LONG  fpsDen;          // e.g. 1 or 1001
    volatile LONG  width;           // last captured frame size
    volatile LONG  height;
    volatile LONG64 framesSaved;    // frames fully written (JPEG on disk) in current/last take
    volatile LONG64 slipEvents;     // stall warnings (game waited > 3 s at a frame boundary; time is never slipped)
    wchar_t        outDir[MAX_PATH];
    wchar_t        takeDir[MAX_PATH];
    wchar_t        api[64];         // graphics API detected
    wchar_t        status[512];     // last status / error message
    // ---- v2
    volatile LONG  mode;            // FL_MODE_LOCKED / FL_MODE_REALTIME (read at record start)
    volatile LONG  testFrames;      // >0: next take is a self-test of this many frames (auto-stop + verify)
    volatile LONG64 framesCommitted;   // frames durably committed as final JPEG files
    volatile LONG  lastHr;          // last failing HRESULT (0 = none)
    // ---- review7
    volatile LONG  clockPolicy;     // FL_CLOCK_AUTO / FL_CLOCK_STRICT (read at record start)
    volatile LONG  holdMs;          // current adaptive hold in milliseconds (AUTO policy, diagnostic)
    volatile LONG64 boundaryReleases;  // steps in the current/last take whose held boundary was released to B(n+1)
    volatile LONG  takeResult;      // FL_RESULT_*: final verdict of the last take (set by the encoder worker)
};
#pragma pack(pop)
