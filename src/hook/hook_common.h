// FrameLock hook DLL - common include set for every translation unit of the hook DLL.
// Keeping one include order everywhere avoids subtle differences in Windows SDK macro state between modules.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <d3d9.h>
#include <d3d10_1.h>
#include <d3d10.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wincodec.h>
#include <tlhelp32.h>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <vector>
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <algorithm>
#include <memory>
#include <new>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cstdarg>
#include <cmath>
#include <limits>
#include "MinHook.h"
#include "common/shared.h"
#include "common/version.h"
#include "core/clock_math.h"
#include "core/present_gate.h"
#include "flcore.h"
