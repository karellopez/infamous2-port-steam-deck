/* The FSR API's provider registry for the Linux build of AMD's FSR 3.1 upscaler (tools/ffx_linux/build_ffx_linux.py,
 * agent fsr1, 2026-12-10). AMD's FSR SDK 2.4.0 declares GetProvider / GetProviderVersions in api/internal/ffx_provider.h
 * (with inline versions taking the list of providers) but keeps their definitions, the list, in its own DLL build.
 * Here the list is the one provider this library carries: FSR 3.1.6 (upscalers/fsr3, MIT). No FSR 2 provider, no
 * driver-side provider (ffxProviderExternal is a never-valid stand-in on Linux). */
#include "ffx_provider.h"
#ifdef FFXL_FG
/* (fx3, 2026-12-11) FFXL_FG: the same glue for libffx_fg_vk.so (tools/ffx_linux/build_ffx_fg_linux.py): its one provider is
 * FSR 3.1.6 frame generation (framegeneration/fsr3, MIT), called without AMD's frame interpolation swapchain. */
#include "ffx_provider_fsr3framegeneration.h"
#include "ffx_vk.h"
static ffxProvider* const* providers(size_t* n)
{
    static ffxProvider* const list[] = { &ffxProvider_Fsr3FrameGeneration::GetInstance() };
    *n = sizeof list / sizeof list[0];
    return list;
}
/* The backend's one call into AMD's swapchain (ffx_vk.cpp, with FFX_FRAMEGENERATION): only made when a configure asks
 * for the swapchain's callbacks; the game configures with FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY and
 * presents itself, so this never runs. Without AMD's swapchain in the library: an error, never a crash. */
FFX_API FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const* config)
{
    (void)config;
    return FFX_ERROR_INVALID_ARGUMENT;
}
#else
#include "ffx_provider_fsr3upscale.h"

static ffxProvider* const* providers(size_t* n)
{
    static ffxProvider* const list[] = { &ffxProvider_FSR3Upscale::GetInstance() };
    *n = sizeof list / sizeof list[0];
    return list;
}
#endif

ffxProvider* GetProvider(ffxStructType_t descType, uint64_t overrideId, void* device, std::optional<ffxProviderExternal>& extProviderSlot)
{
    size_t n = 0;
    ffxProvider* const* p = providers(&n);
    return GetProvider(descType, overrideId, device, extProviderSlot, std::span<ffxProvider* const>(p, n));
}

uint64_t GetProviderVersions(ffxStructType_t descType, void* device, uint64_t capacity, uint64_t* versionIds, const char** versionNames,
                             std::optional<ffxProviderExternal>& extProviderSlot)
{
    size_t n = 0;
    ffxProvider* const* p = providers(&n);
    return GetProviderVersions(descType, device, capacity, versionIds, versionNames, extProviderSlot, std::span<ffxProvider* const>(p, n));
}

/* (fx2, 2026-12-11) The Vulkan calls AMD's backend makes by name (ffx_vk.cpp: 13 of them; the rest go through the
 * vkGetDeviceProcAddr the game hands over), resolved at their first call from the system's Vulkan loader -- the
 * libvulkan.so.1 the game itself has loaded -- so the library links without a Vulkan library (a build needs only the
 * headers, as the game's own build). Same functions as a link to the loader would call (its exported entry points).
 * Hidden: the library exports only the FSR API. A loader without the symbol: an error code / nothing, never a crash. */
#include <dlfcn.h>
#include <vulkan/vulkan_core.h>
namespace {
void* ffxl_vk_lib()
{
    static void* const h = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    return h;
}
template <class F> F ffxl_vk(const char* name)
{
    void* const h = ffxl_vk_lib();
    return h ? reinterpret_cast<F>(dlsym(h, name)) : nullptr;
}
}  // namespace
#define FFXL_VK_RES(name, params, args)                                                    \
    extern "C" VKAPI_ATTR VkResult VKAPI_CALL name params                                  \
    {                                                                                      \
        static const PFN_##name f = ffxl_vk<PFN_##name>(#name);                            \
        return f ? f args : VK_ERROR_INITIALIZATION_FAILED;                                \
    }
#define FFXL_VK_VOID(name, params, args)                                                   \
    extern "C" VKAPI_ATTR void VKAPI_CALL name params                                      \
    {                                                                                      \
        static const PFN_##name f = ffxl_vk<PFN_##name>(#name);                            \
        if (f) f args;                                                                     \
    }
FFXL_VK_RES(vkAllocateMemory, (VkDevice d, const VkMemoryAllocateInfo* i, const VkAllocationCallbacks* a, VkDeviceMemory* m), (d, i, a, m))
FFXL_VK_RES(vkCreateBuffer, (VkDevice d, const VkBufferCreateInfo* i, const VkAllocationCallbacks* a, VkBuffer* b), (d, i, a, b))
FFXL_VK_RES(vkCreateImage, (VkDevice d, const VkImageCreateInfo* i, const VkAllocationCallbacks* a, VkImage* m), (d, i, a, m))
FFXL_VK_VOID(vkDestroyBuffer, (VkDevice d, VkBuffer b, const VkAllocationCallbacks* a), (d, b, a))
FFXL_VK_VOID(vkDestroyImage, (VkDevice d, VkImage m, const VkAllocationCallbacks* a), (d, m, a))
FFXL_VK_RES(vkEnumerateDeviceExtensionProperties, (VkPhysicalDevice p, const char* l, uint32_t* n, VkExtensionProperties* e), (p, l, n, e))
FFXL_VK_VOID(vkGetBufferMemoryRequirements, (VkDevice d, VkBuffer b, VkMemoryRequirements* r), (d, b, r))
FFXL_VK_VOID(vkGetImageMemoryRequirements, (VkDevice d, VkImage m, VkMemoryRequirements* r), (d, m, r))
FFXL_VK_VOID(vkGetPhysicalDeviceFeatures2, (VkPhysicalDevice p, VkPhysicalDeviceFeatures2* f2), (p, f2))
FFXL_VK_VOID(vkGetPhysicalDeviceMemoryProperties, (VkPhysicalDevice p, VkPhysicalDeviceMemoryProperties* m), (p, m))
FFXL_VK_VOID(vkGetPhysicalDeviceProperties, (VkPhysicalDevice p, VkPhysicalDeviceProperties* r), (p, r))
FFXL_VK_VOID(vkGetPhysicalDeviceProperties2, (VkPhysicalDevice p, VkPhysicalDeviceProperties2* r), (p, r))
extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice d, const char* n)
{
    static const PFN_vkGetDeviceProcAddr f = ffxl_vk<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
    return f ? f(d, n) : nullptr;
}

/* (fx2) What this build of the library needs from the device and how its passes were made (the build script writes
 * ffx_linux_build_info.h); the game reads both after loading it (vk_ffxup.cpp). Exported beside the FSR API. */
#include "ffx_linux_build_info.h"
extern "C" __attribute__((visibility("default"))) unsigned ffxLinuxBuildFlags(void) { return FFXL_BUILD_FLAGS; }
extern "C" __attribute__((visibility("default"))) const char* ffxLinuxBuildInfo(void) { return FFXL_BUILD_INFO; }
