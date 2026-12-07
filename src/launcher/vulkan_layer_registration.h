// FrameLock launcher - Vulkan implicit-layer manifest and per-user registration.
#pragma once
#include <string>

// Writes the layer manifests next to the hook DLLs and registers them under
// HKCU\Software\Khronos\Vulkan\ImplicitLayers. The layer is inert unless FRAMELOCK_VK_CAPTURE=1.
bool RegisterVulkanLayer(std::wstring& err);
