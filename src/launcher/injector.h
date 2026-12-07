// FrameLock launcher - loads the hook DLL into a running game process.
#pragma once
#include <windows.h>
#include <string>

// Loads `dllName` (a file next to the launcher executable) into process `pid` with a remote LoadLibraryW call.
// On success returns true and a process handle (caller closes it). On failure returns false and a user-facing message.
bool InjectHookDll(DWORD pid, const wchar_t* dllName, HANDLE& outProcess, std::wstring& err);
