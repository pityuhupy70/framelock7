// FrameLock hook DLL - process-wide runtime services: shared memory, logging, status, MinHook helpers.
#pragma once
#include "hook_common.h"

extern HMODULE   g_hMod;   // this DLL
extern FLShared* g_sh;     // per-PID shared memory with the launcher (null while dormant)

void LogInit();                        // resolves %TEMP%\FrameLock_<pid>.log; call once before the first Log()
void Log(const wchar_t* fmt, ...);     // thread-safe, appends one UTF-8 line
void SetStatus(const wchar_t* s);      // status line shown by the launcher (also logged)
void SetApi(const wchar_t* s);         // a capture path identified the graphics API
void SetApiHint(const wchar_t* s);     // informational API text, shown only until a capture path reports an API
bool ApiDetected();

void* Proc(const wchar_t* mod, const char* fn);                               // GetProcAddress of a loaded module
bool  Hook(void* target, void* detour, void** orig, const char* name);       // MinHook create + enable
HWND  DummyWnd();                                                             // hidden window for dummy devices
