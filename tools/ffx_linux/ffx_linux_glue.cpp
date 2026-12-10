/* The FSR API's provider registry for the Linux build of AMD's FSR 3.1 upscaler (tools/ffx_linux/build_ffx_linux.py,
 * agent fsr1, 2026-12-10). AMD's FSR SDK 2.4.0 declares GetProvider / GetProviderVersions in api/internal/ffx_provider.h
 * (with inline versions taking the list of providers) but keeps their definitions, the list, in its own DLL build.
 * Here the list is the one provider this library carries: FSR 3.1.6 (upscalers/fsr3, MIT). No FSR 2 provider, no
 * driver-side provider (ffxProviderExternal is a never-valid stand-in on Linux). */
#include "ffx_provider.h"
#include "ffx_provider_fsr3upscale.h"

static ffxProvider* const* providers(size_t* n)
{
    static ffxProvider* const list[] = { &ffxProvider_FSR3Upscale::GetInstance() };
    *n = sizeof list / sizeof list[0];
    return list;
}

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
