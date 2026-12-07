// FrameLock launcher - Vulkan implicit-layer manifest and per-user registration.
#ifndef UNICODE
#define UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "vulkan_layer_registration.h"
#include <windows.h>
#include <cstring>
#include <cwchar>
#include <vector>

// Vulkan capture runs as an implicit Vulkan layer inside the hook DLL. Write its manifest next to the
// DLL and register it for the current user. The layer is gated by FRAMELOCK_VK_CAPTURE=1, which is set only for the
// process started by LaunchGame(), so other Vulkan apps are unaffected even though the registration persists.
// review4: BOTH layer architectures are registered whenever both hook DLLs sit next to the launcher, so a 32-bit
// Vulkan game started from FrameLock64.exe (or a 32-bit launcher stub that starts a 64-bit game, and vice versa) still
// gets the matching layer. HKCU\Software\Khronos\Vulkan\ImplicitLayers is read by both the 32-bit and the 64-bit
// Vulkan loader (HKCU\Software is not WOW64-redirected), so one key serves both. Manifest file_format_version 1.2.1
// adds "library_arch", which lets current loaders skip the wrong-bitness manifest without calling LoadLibrary; older
// loaders try LoadLibrary, fail with ERROR_BAD_EXE_FORMAT and skip the implicit layer (non-fatal). Layer names differ
// per bitness, so the two manifests never shadow each other.
struct VkLayerDesc { const wchar_t* dll; const wchar_t* manifest; const char* name; const char* arch; };
static const VkLayerDesc kVkLayers[2] = {
    { L"FrameLockHook64.dll", L"FrameLock_VkLayer64.json", "VK_LAYER_FRAMELOCK_capture64", "64" },
    { L"FrameLockHook32.dll", L"FrameLock_VkLayer32.json", "VK_LAYER_FRAMELOCK_capture32", "32" },
};
#ifdef _WIN64
static const int kOwnLayer = 0;
#else
static const int kOwnLayer = 1;
#endif
static std::string JsonEscapeUtf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string u(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &u[0], n, nullptr, nullptr);
    std::string o;
    for (char c : u) { if (c == '\\' || c == '"') o += '\\'; o += c; }
    return o;
}
static bool WriteLayerManifest(const std::wstring& dir, const VkLayerDesc& ly, std::wstring& json, std::wstring& err) {
    std::wstring dll = dir + ly.dll;
    json = dir + ly.manifest;
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) { err = std::wstring(ly.dll) + L" not found next to the launcher"; return false; }
    std::string body = std::string("{\n  \"file_format_version\": \"1.2.1\",\n  \"layer\": {\n    \"name\": \"") + ly.name +
        "\",\n    \"type\": \"GLOBAL\",\n    \"library_path\": \"" + JsonEscapeUtf8(dll) +
        "\",\n    \"library_arch\": \"" + ly.arch +
        "\",\n    \"api_version\": \"1.3.0\",\n    \"implementation_version\": \"1\",\n"
        "    \"description\": \"FrameLock frame-locked capture (active only for games started from FrameLock)\",\n"
        "    \"enable_environment\": { \"FRAMELOCK_VK_CAPTURE\": \"1\" },\n"
        "    \"disable_environment\": { \"DISABLE_FRAMELOCK_VK_CAPTURE\": \"1\" }\n  }\n}\n";
    HANDLE f = CreateFileW(json.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { err = std::wstring(L"cannot write ") + ly.manifest + L" next to the launcher (folder read-only?)"; return false; }
    DWORD wr = 0; BOOL ok = WriteFile(f, body.data(), (DWORD)body.size(), &wr, nullptr); CloseHandle(f);
    if (!ok || wr != body.size()) { err = std::wstring(L"writing ") + ly.manifest + L" failed"; return false; }
    return true;
}
// Returns true if the layer for the launcher's own bitness is registered (required). The other bitness is registered
// best-effort when its DLL is present; a note is put in 'err' if it is missing so the user can be told.
bool RegisterVulkanLayer(std::wstring& err) {
    wchar_t dirBuf[MAX_PATH]; GetModuleFileNameW(nullptr, dirBuf, MAX_PATH);
    if (wchar_t* s = wcsrchr(dirBuf, L'\\')) *(s + 1) = 0;
    const std::wstring dir = dirBuf;
    std::wstring json[2], werr[2]; bool wrote[2] = { false, false };
    for (int i = 0; i < 2; i++) wrote[i] = WriteLayerManifest(dir, kVkLayers[i], json[i], werr[i]);
    if (!wrote[kOwnLayer]) { err = werr[kOwnLayer]; return false; }
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Khronos\\Vulkan\\ImplicitLayers", 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) { err = L"cannot open HKCU Vulkan ImplicitLayers key"; return false; }
    // review3/4: remove stale FrameLock entries left behind when the FrameLock folder was moved or deleted. Only values
    // whose name ends in "\FrameLock_VkLayer64.json" or "\FrameLock_VkLayer32.json", that are not one of the current
    // manifests, AND whose file no longer exists are deleted, so other FrameLock copies and unrelated layers are never
    // touched. Best effort.
    {
        std::vector<std::wstring> stale;
        std::vector<wchar_t> name(32768);
        for (DWORD i = 0;; i++) {
            DWORD len = (DWORD)name.size();
            LONG e = RegEnumValueW(k, i, name.data(), &len, nullptr, nullptr, nullptr, nullptr);
            if (e == ERROR_NO_MORE_ITEMS) break;
            if (e != ERROR_SUCCESS) { if (i > 100000) break; continue; }   // e.g. ERROR_MORE_DATA: skip this value
            std::wstring n(name.data(), len);
            bool ours = false;
            for (int j = 0; j < 2; j++) {
                const std::wstring suffix = std::wstring(L"\\") + kVkLayers[j].manifest;
                if (n.size() > suffix.size() && _wcsicmp(n.c_str() + n.size() - suffix.size(), suffix.c_str()) == 0) ours = true;
            }
            if (ours && _wcsicmp(n.c_str(), json[0].c_str()) != 0 && _wcsicmp(n.c_str(), json[1].c_str()) != 0 &&
                GetFileAttributesW(n.c_str()) == INVALID_FILE_ATTRIBUTES)
                stale.push_back(n);
        }
        for (const auto& n : stale) RegDeleteValueW(k, n.c_str());   // delete after enumeration (indices shift)
    }
    DWORD zero = 0;   // 0 = enabled (still gated by enable_environment)
    LONG r = RegSetValueExW(k, json[kOwnLayer].c_str(), 0, REG_DWORD, (const BYTE*)&zero, sizeof(zero));
    const int other = 1 - kOwnLayer;
    if (wrote[other]) RegSetValueExW(k, json[other].c_str(), 0, REG_DWORD, (const BYTE*)&zero, sizeof(zero));   // best effort
    RegCloseKey(k);
    if (r != ERROR_SUCCESS) { err = L"cannot register the Vulkan layer manifest"; return false; }
    if (!wrote[other]) err = werr[other];   // informational only (return value stays true)
    return true;
}
