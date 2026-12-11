/* [up] AMD FSR upscaling through AMD's FSR API (FidelityFX SDK 2.4.0, deps/fidelityfx-sdk-2.4.0), Vulkan.
 *
 * The AMD choices of F2 > Graphics > Upscaler ("FSR 3.1" = PS3RECOMP_UPSCALER=fsr31, "FSR 4" = fsr4; the old fsr3 and Auto on
 * Windows = AMD's newest). AMD's signed
 * amd_fidelityfx_loader_vk.dll + amd_fidelityfx_upscaler_vk.dll (beside the exe; rebuild_win.py copies them,
 * licence: deps/fidelityfx-sdk-2.4.0/Kits/FidelityFX/docs/license.md) give the newest provider for this GPU:
 * FSR 3.1.6 on any GPU, FSR 4.1 (machine-learned) on the AMD cards that have it. Loaded at run time
 * (LoadLibrary, AMD's recommended way): without the DLLs, or off Windows, the port's own FSR 2.2.1 dispatcher
 * (vk_fsr2.inc) runs instead, then FSR 1.
 *
 * Inputs are FSR 2's and DLSS's (vk_upscale.inc): the composite's colour at the internal size (RGBA8, the
 * game's gamma-encoded LDR colour: FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE), the scene depth (D32S8 or D32,
 * not inverted, finite), camera motion vectors in render pixels without jitter (motionVectorScale 1, 1), the
 * reactive mask (characters + particles), and (fx1) the camera / depth inputs FSR 2.2 gets too (vk_fsr_cam.h, made once a
 * frame by vk_upscale.inc's vk_fsr_cam_make): the jitter in render pixels, near / far, the vertical fov, metres a unit
 * (0.01: the game's unit is a centimetre), the frame time, the reset.
 * All images stay in GENERAL (AMD's UNORDERED_ACCESS state); the output is a storage image at the window's
 * size. Guide: Kits/FidelityFX/docs/getting-started/ffx-api.md, techniques/super-resolution-upscaler.md.
 *
 * AMD's Vulkan backend uses fp16 and wave64 shader variants whenever the GPU offers them, so the device is
 * made with shaderFloat16 and subgroupSizeControl on when FSR may run (vk_ffxup_device_features, the backend).
 *
 * Linux (fsr1's test switch; fx2 2026-12-11: a real option): libffx_fsr3_vk.so beside the exe, loaded with dlopen --
 * AMD's FSR 3.1.6 upscaler (MIT source of FSR SDK 2.4.0) built for Linux by tools/ffx_linux/build_ffx_linux.py
 * (the normal build makes it: engine/CMakeLists.txt; its passes through Microsoft's DXC, FP32 + FP16 as AMD builds
 * them), the same FSR API. The Upscaler row's "FSR 3.1" runs it; "FSR 2.2" and the old "fsr3" value (the Steam Deck
 * Quality preset's) keep the port's FSR 2.2. No FSR 4 there (AMD ships FSR 4 only inside its signed Windows DLLs).
 * Without the .so, switched off (PS3RECOMP_FFX=0 or PS3RECOMP_FFX_LINUX=0) or without the device features its passes
 * need: FSR 2.2, with one log line saying why (vk_ffxup_why). PS3RECOMP_FFX_LINUX=1 (fsr1's switch) still makes the
 * old "fsr3" value / Auto run FSR 3.1 (vk_postfx.c). */
#define VK_NO_PROTOTYPES
#include "vk_ffxup.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
extern "C" int vk_postfx_upscaler(void);   /* vk_postfx.c */

#if defined(PS3RECOMP_FFXUP) && (defined(_WIN32) || defined(__linux__))
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
typedef HMODULE ffx_lib_t;
typedef wchar_t ffx_path_t;
#define FFX_PATH(s) L##s
#define FFX_PF "%ls"
#else
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
typedef void* ffx_lib_t;
typedef char ffx_path_t;
#define FFX_PATH(s) s
#define FFX_PF "%s"
#define __declspec(x)   /* ffx_api.h marks the entry points dllexport (for the library's own build) */
#endif
#include <ffx_api.h>
#include <ffx_api_types.h>
#include <vk/ffx_api_vk.h>
#include <ffx_upscale.h>
#if !defined(_WIN32)
#undef __declspec
#endif

#define FFX_LOG(...) do { fprintf(stderr, "[RSX vulkan] [fsr3] " __VA_ARGS__); } while (0)

static struct {
    int tried, ok, failed;
    ffx_lib_t dll;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    PfnFfxConfigure configure;
    VkDevice dev;
    VkPhysicalDevice phys;
    PFN_vkGetDeviceProcAddr gdpa;
    ffxContext ctx;
    unsigned rw, rh, dw, dh;
    unsigned n, nmsg;
    char version[64];
    char why[200];          /* (fx2) why FSR 3.1 / 4 cannot run here (vk_ffxup_why) */
    unsigned nver;          /* (fx2) the providers this GPU + library offer, newest first */
    uint64_t ver_id[8];
    char ver_name[8][32];
    int want;               /* (fx2) 0 the newest, 3 FSR 3.x, 4 FSR 4.x (vk_ffxup_want) */
    uint64_t ctx_over;      /* the override id the context was made with (0: none, the newest) */
} F;

static ffx_path_t s_dir[1024];

#if defined(_WIN32)
static const wchar_t* ffx_exe_dir(void)
{
    if (!s_dir[0]) {
        DWORD n = GetModuleFileNameW(NULL, s_dir, (DWORD)(sizeof s_dir / sizeof s_dir[0]));
        if (n == 0 || n >= sizeof s_dir / sizeof s_dir[0]) { s_dir[0] = 0; return s_dir; }
        for (wchar_t* p = s_dir + wcslen(s_dir); p > s_dir; p--)
            if (p[-1] == L'\\' || p[-1] == L'/') { p[-1] = 0; break; }
    }
    return s_dir;
}
static void ffx_path(wchar_t* out, size_t n, const wchar_t* name) { swprintf(out, n, L"%ls\\%ls", ffx_exe_dir(), name); }
static int ffx_file(const wchar_t* name)
{
    wchar_t p[1100];
    ffx_path(p, sizeof p / sizeof p[0], name);
    const DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static ffx_lib_t ffx_open(const wchar_t* p) { return LoadLibraryW(p); }
static void* ffx_sym(ffx_lib_t l, const char* n) { return (void*)GetProcAddress(l, n); }
static void ffx_close(ffx_lib_t l) { FreeLibrary(l); }
static unsigned long ffx_err(void) { return (unsigned long)GetLastError(); }
#define FFX_LIB_NAME L"amd_fidelityfx_loader_vk.dll"
#else
static const char* ffx_exe_dir(void)
{
    if (!s_dir[0]) {
        const ssize_t n = readlink("/proc/self/exe", s_dir, sizeof s_dir - 1);
        if (n <= 0) { s_dir[0] = 0; return s_dir; }
        s_dir[n] = 0;
        char* slash = strrchr(s_dir, '/');
        if (slash) *slash = 0;
    }
    return s_dir;
}
static void ffx_path(char* out, size_t n, const char* name) { snprintf(out, n, "%s/%s", ffx_exe_dir(), name); }
static int ffx_file(const char* name)
{
    char p[1100];
    struct stat st;
    ffx_path(p, sizeof p, name);
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}
static ffx_lib_t ffx_open(const char* p) { return dlopen(p, RTLD_NOW | RTLD_LOCAL); }
static void* ffx_sym(ffx_lib_t l, const char* n) { return dlsym(l, n); }
static void ffx_close(ffx_lib_t l) { dlclose(l); }
static unsigned long ffx_err(void) { return 0; }
#define FFX_LIB_NAME "libffx_fsr3_vk.so"
#endif

/* Windows: AMD's DLLs beside the exe and not switched off (PS3RECOMP_FFX=0). Linux (fx2): libffx_fsr3_vk.so beside the
 * exe and not switched off (PS3RECOMP_FFX=0 or PS3RECOMP_FFX_LINUX=0). Asked before the device is made: when 1 the
 * device gets the features AMD's passes need (rsx_vulkan_backend.c) and the library is loaded after it; it runs only
 * while an AMD choice is picked (vk_upscale.inc). */
extern "C" int vk_ffxup_wanted(void)
{
    static int w = -1;
    if (w < 0) {
        const char* e = getenv("PS3RECOMP_FFX");
#if defined(_WIN32)
        w = !(e && *e == '0') && ffx_file(L"amd_fidelityfx_loader_vk.dll") && ffx_file(L"amd_fidelityfx_upscaler_vk.dll");
        if (!w && !(e && *e == '0'))
            FFX_LOG("amd_fidelityfx_loader_vk.dll / amd_fidelityfx_upscaler_vk.dll not beside the exe (%ls): FSR 3.1 off, FSR 2.2 instead\n",
                    ffx_exe_dir());
        if (!w) snprintf(F.why, sizeof F.why, "%s", (e && *e == '0') ? "switched off (PS3RECOMP_FFX=0)"
                                                                     : "AMD's FSR DLLs are not beside the game program");
#else
        /* (fx2) a real option: the library beside the exe is used unless switched off (PS3RECOMP_FFX=0, or fsr1's
         * PS3RECOMP_FFX_LINUX=0) */
        const char* lx = getenv("PS3RECOMP_FFX_LINUX");
        const int off = (e && *e == '0') || (lx && *lx == '0');
        w = !off && ffx_file(FFX_LIB_NAME);
        if (off)
            snprintf(F.why, sizeof F.why, "switched off (%s=0)", (e && *e == '0') ? "PS3RECOMP_FFX" : "PS3RECOMP_FFX_LINUX");
        else if (!w)
            snprintf(F.why, sizeof F.why, "%s is not beside the game program (%s)", FFX_LIB_NAME, ffx_exe_dir());
        if (w)
            FFX_LOG("AMD FSR 3.1 (%s, built from AMD's MIT source) is here: the Upscaler row's FSR 3.1 runs it\n", FFX_LIB_NAME);
        else
            FFX_LOG("AMD FSR 3.1: %s; the Upscaler row's FSR 3.1 runs FSR 2.2 instead\n", F.why);
#endif
    }
    return w;
}

static void ffx_msg(uint32_t type, const wchar_t* msg)
{
    if (!msg || F.nmsg >= 40u) return;
    F.nmsg++;
    fprintf(stderr, "[RSX vulkan] [fsr3] amd %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", msg);
}

extern "C" int vk_ffxup_init(VkPhysicalDevice phys, VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, unsigned feats)
{
    if (F.tried) return F.ok;
    F.tried = 1;
    if (!vk_ffxup_wanted()) return 0;
    ffx_path_t p[1100];
    ffx_path(p, sizeof p / sizeof p[0], FFX_LIB_NAME);
    F.dll = ffx_open(p);
#if defined(_WIN32)
    if (!F.dll) { snprintf(F.why, sizeof F.why, "the FSR DLL could not be loaded (error %lu)", ffx_err()); FFX_LOG("%s\n", F.why); return 0; }
#else
    if (!F.dll) { const char* de = dlerror(); snprintf(F.why, sizeof F.why, "%s could not be loaded (%s)", FFX_LIB_NAME, de ? de : "?");
                  FFX_LOG("%s: FSR 2.2 instead\n", F.why); (void)ffx_err; return 0; }
#endif
    F.create = (PfnFfxCreateContext)ffx_sym(F.dll, "ffxCreateContext");
    F.destroy = (PfnFfxDestroyContext)ffx_sym(F.dll, "ffxDestroyContext");
    F.query = (PfnFfxQuery)ffx_sym(F.dll, "ffxQuery");
    F.dispatch = (PfnFfxDispatch)ffx_sym(F.dll, "ffxDispatch");
    F.configure = (PfnFfxConfigure)ffx_sym(F.dll, "ffxConfigure");
    if (!F.create || !F.destroy || !F.query || !F.dispatch) {
        snprintf(F.why, sizeof F.why, "the FSR library lacks the FSR API entry points");
        FFX_LOG("%s: FSR 2.2 instead\n", F.why); return 0;
    }
#if !defined(_WIN32)
    /* (fx2) what this build of the library needs from the device (tools/ffx_linux: DXC's pyramid passes use compute
     * derivative groups; its FP16 passes Float16 + Int16, picked by AMD's backend whenever the GPU has shaderFloat16) */
    { typedef unsigned (*PfnFlags)(void);
      typedef const char* (*PfnInfo)(void);
      PfnFlags fl = (PfnFlags)ffx_sym(F.dll, "ffxLinuxBuildFlags");
      PfnInfo in = (PfnInfo)ffx_sym(F.dll, "ffxLinuxBuildInfo");
      const unsigned bf = fl ? fl() : 0u;   /* 1 FP16 passes, 2 needs compute derivatives (fsr1's glslang build: neither) */
      FFX_LOG("library: %s; device: fp16 %s, int16 %s, compute derivatives %s\n", in ? in() : "(fsr1's build: glslang, FP32)",
              (feats & VK_FFXUP_F16) ? "on" : (feats & VK_FFXUP_GPU_F16) ? "OFF" : "none", (feats & VK_FFXUP_I16) ? "on" : "off",
              (feats & VK_FFXUP_DERIV) ? "on" : "off");
      if ((bf & 2u) && !(feats & VK_FFXUP_DERIV)) {
          snprintf(F.why, sizeof F.why, "the graphics driver has no compute shader derivatives (VK_KHR_compute_shader_derivatives), "
                   "which this FSR 3.1 build needs");
          FFX_LOG("%s: FSR 2.2 instead\n", F.why);
          ffx_close(F.dll); F.dll = NULL; return 0;
      }
      if ((bf & 1u) && (feats & VK_FFXUP_GPU_F16) && !((feats & VK_FFXUP_F16) && (feats & VK_FFXUP_I16))) {
          /* AMD's backend picks the FP16 passes from what the GPU offers, not from what the device has on */
          setenv("PS3RECOMP_FFX_FP16", "0", 1);
          FFX_LOG("fp16 / int16 not on for this device: its FP32 passes instead (PS3RECOMP_FFX_FP16=0)\n");
      } else if (bf & 1u) {
          const char* h = getenv("PS3RECOMP_FFX_FP16");   /* the library reads it (a comparison switch) */
          FFX_LOG("passes: %s\n", (h && *h == '0') ? "FP32 (PS3RECOMP_FFX_FP16=0)"
                                  : (feats & VK_FFXUP_GPU_F16) ? "FP16 where AMD has them (AMD's choice on this GPU)" : "FP32 (no fp16 here)");
      } }
#else
    (void)feats;   /* AMD's own DLLs: their needs are AMD's (the device features above as before) */
#endif
    F.phys = phys; F.dev = dev; F.gdpa = gdpa;
    /* the versions this GPU + driver + DLLs offer (newest first) */
    {
        VkDeviceContext dc = { dev, phys, gdpa };
        uint64_t count = 8, ids[8] = { 0 };
        const char* names[8] = { 0 };
        ffxQueryDescGetVersions q;
        memset(&q, 0, sizeof q);
        q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        q.device = &dc;
        q.outputCount = &count;
        q.versionIds = ids;
        q.versionNames = names;
        const ffxReturnCode_t r = F.query(NULL, &q.header);
        char list[256] = "";
        for (uint64_t i = 0; r == FFX_API_RETURN_OK && i < count && i < 8; i++) {
            const size_t l = strlen(list);
            snprintf(list + l, sizeof list - l, "%s%s", i ? ", " : "", names[i] ? names[i] : "?");
            F.ver_id[F.nver] = ids[i];   /* (fx2) for the menu's choices and the version wanted */
            snprintf(F.ver_name[F.nver], sizeof F.ver_name[0], "%s", names[i] ? names[i] : "");
            F.nver++;
        }
        FFX_LOG("AMD FSR API loaded; upscalers here: %s (query %u)\n", list[0] ? list : "none listed", (unsigned)r);
    }
    F.ok = 1;
    return 1;
}

extern "C" const char* vk_ffxup_version(void) { return F.version[0] ? F.version : NULL; }
extern "C" int vk_ffxup_ready(void) { return F.ok && !F.failed; }
extern "C" const char* vk_ffxup_why(void)
{
    if (F.ok && !F.failed) return NULL;
    return F.why[0] ? F.why : F.tried ? "AMD's FSR could not start" : "not loaded";
}
/* (fx2) the provider of a major version (3 / 4), as AMD names them ("3.1.6", "4.1.2"; some builds "FSR 3.1.6"), -1 = none */
static int ffx_find(int major)
{
    for (unsigned i = 0; i < F.nver; i++) {
        const char* n = F.ver_name[i];
        while (*n && (*n < '0' || *n > '9')) n++;
        if (*n && atoi(n) == major) return (int)i;
    }
    return -1;
}
extern "C" int vk_ffxup_has(int major) { return F.ok && ffx_find(major) >= 0; }
extern "C" void vk_ffxup_want(int major) { F.want = major == 3 || major == 4 ? major : 0; }

static FfxApiResource ffx_res(const vk_dlss_image* im, uint32_t usage)
{
    FfxApiResource r;
    memset(&r, 0, sizeof r);
    r.resource = (void*)im->image;
    r.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;   /* VK_IMAGE_LAYOUT_GENERAL */
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = ffxApiGetSurfaceFormatVK(im->format);
    r.description.width = im->w;
    r.description.height = im->h;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = usage;
    return r;
}

static void ffx_release(void)
{
    if (F.ctx) { F.destroy(&F.ctx, NULL); F.ctx = NULL; }
}

extern "C" int vk_ffxup_evaluate(VkCommandBuffer cmd, const vk_dlss_image* color, const vk_dlss_image* depth,
                                 const vk_dlss_image* mv, const vk_dlss_image* react, const vk_dlss_image* out,
                                 const vk_fsr_cam* cam)
{
    if (!F.ok || F.failed || !color || !depth || !mv || !out || !cam) return 0;
    int reset = cam->reset;   /* (fx1) the inputs FSR 2.2 gets too (vk_fsr_cam_make) */
    if (depth->format != VK_FORMAT_D32_SFLOAT && depth->format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
        FFX_LOG("scene depth format %d is not a 32-bit float one: FSR 3.1 off, FSR 2.2 instead\n", (int)depth->format);
        F.failed = 1; return 0;
    }
    static int linear = -1;
    if (linear < 0) { const char* e = getenv("PS3RECOMP_FFX_LINEAR"); linear = e && *e == '1'; }
    /* (fx2) the provider wanted: FSR 3.x / 4.x by override when offered (the newest is the API's own pick) */
    const int vi = F.want ? ffx_find(F.want) : -1;
    const uint64_t over = vi > 0 ? F.ver_id[vi] : 0;   /* index 0 is the newest: no override needed */
    if (!F.ctx || F.rw != color->w || F.rh != color->h || F.dw != out->w || F.dh != out->h || over != F.ctx_over) {
        ffx_release();
        VkDeviceContext dc = { F.dev, F.phys, F.gdpa };
        ffxCreateContextDescUpscaleVersion ver;
        memset(&ver, 0, sizeof ver);
        ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        ver.version = FFX_UPSCALER_VERSION;
        ffxOverrideVersion ov;
        memset(&ov, 0, sizeof ov);
        ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        ov.versionId = over;
        if (over) ver.header.pNext = &ov.header;
        ffxCreateBackendVKDesc be;
        memset(&be, 0, sizeof be);
        be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        be.header.pNext = &ver.header;
        be.deviceContext = dc;
        ffxCreateContextDescUpscale cd;
        memset(&cd, 0, sizeof cd);
        cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        cd.header.pNext = &be.header;
        cd.flags = linear ? 0u : (uint32_t)FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;   /* LDR, depth not inverted, finite */
        cd.maxRenderSize.width = color->w; cd.maxRenderSize.height = color->h;
        cd.maxUpscaleSize.width = out->w; cd.maxUpscaleSize.height = out->h;
        cd.fpMessage = ffx_msg;
        const ffxReturnCode_t r = F.create(&F.ctx, &cd.header, NULL);
        if (r != FFX_API_RETURN_OK || !F.ctx) {
            snprintf(F.why, sizeof F.why, "AMD's FSR context could not be made (FSR API error %u)", (unsigned)r);
            FFX_LOG("%s: FSR 2.2 instead\n", F.why);
            F.ctx = NULL; F.failed = 1; return 0;
        }
        F.rw = color->w; F.rh = color->h; F.dw = out->w; F.dh = out->h; F.ctx_over = over;
        ffxQueryGetProviderVersion pv;
        memset(&pv, 0, sizeof pv);
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (F.query(&F.ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
            snprintf(F.version, sizeof F.version, "%s", pv.versionName);
        FFX_LOG("context %ux%u -> %ux%u, provider %s (id 0x%llX)%s%s\n", F.rw, F.rh, F.dw, F.dh,
                F.version[0] ? F.version : "?", (unsigned long long)pv.versionId,
                over ? " (picked: FSR 3)" : F.want == 4 && vi < 0 ? " (no FSR 4 here: the newest)" : "",
                linear ? ", colour as linear (PS3RECOMP_FFX_LINEAR=1)" : "");
#if !defined(_WIN32)
        /* (fs3) the Linux library's history at rest (tools/ffx_linux/build_ffx_linux.py: the texel itself where the
         * vector is zero; AMD's 4x4 Lanczos resampling there blurred the picture more every still frame) */
        { const char* e = getenv("PS3RECOMP_FFX_HISTFIX");
          FFX_LOG("history at rest: %s\n", e && *e == '0' ? "AMD's resampling (PS3RECOMP_FFX_HISTFIX=0)"
                                                          : "the texel itself (PS3RECOMP_FFX_HISTFIX=0 = AMD's resampling)"); }
#endif
        /* (fs3) PS3RECOMP_FFX_CFG=<key>=<value>[,...] (test switch): AMD's upscaler tuning keys (ffx_upscale.h
         * FFX_API_CONFIGURE_UPSCALE_KEY_*: 0 velocity factor, 1 reactiveness scale, 2 shading change scale,
         * 3 accumulation added per frame, 4 least disocclusion accumulation) */
        { const char* e = getenv("PS3RECOMP_FFX_CFG");
          for (const char* p = e; p && *p && F.configure; ) {
              char* q; const long k = strtol(p, &q, 10);
              if (*q != '=') break;
              float v = strtof(q + 1, &q);
              ffxConfigureDescUpscaleKeyValue kv;
              memset(&kv, 0, sizeof kv);
              kv.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
              kv.key = (uint64_t)k; kv.ptr = &v;
              FFX_LOG("tuning key %ld = %g (PS3RECOMP_FFX_CFG): %u\n", k, v, (unsigned)F.configure(&F.ctx, &kv.header));
              p = *q == ',' ? q + 1 : q;
          } }
        reset = 1;
    }
    ffxDispatchDescUpscale d;
    memset(&d, 0, sizeof d);
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = (void*)cmd;
    d.color = ffx_res(color, FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.depth = ffx_res(depth, FFX_API_RESOURCE_USAGE_DEPTHTARGET |
                             (depth->format == VK_FORMAT_D32_SFLOAT_S8_UINT ? FFX_API_RESOURCE_USAGE_STENCILTARGET : 0));
    d.motionVectors = ffx_res(mv, FFX_API_RESOURCE_USAGE_READ_ONLY);
    if (react) d.reactive = ffx_res(react, FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.output = ffx_res(out, FFX_API_RESOURCE_USAGE_UAV);
    d.jitterOffset.x = cam->jitter[0]; d.jitterOffset.y = cam->jitter[1];
    d.motionVectorScale.x = 1.0f; d.motionVectorScale.y = 1.0f;   /* render pixels */
    { static float msx = -1e9f, msy = 1.0f;   /* (fs3) PS3RECOMP_FFX_MVSCALE=<x>[,<y>] (test switch): the vectors' scale */
      if (msx == -1e9f) { msx = 1.0f; const char* e = getenv("PS3RECOMP_FFX_MVSCALE");
                          if (e && *e) { char* q; msx = msy = strtof(e, &q); if (*q == ',') msy = strtof(q + 1, NULL);
                                         FFX_LOG("vector scale %g, %g (PS3RECOMP_FFX_MVSCALE)\n", msx, msy); } }
      d.motionVectorScale.x = msx; d.motionVectorScale.y = msy; }
    d.renderSize.width = color->w; d.renderSize.height = color->h;
    d.upscaleSize.width = out->w; d.upscaleSize.height = out->h;
    d.enableSharpening = true;
    d.sharpness = 0.6f;
    { const char* e = getenv("PS3RECOMP_FFX_SHARPNESS"); if (e && *e) { d.sharpness = (float)atof(e); d.enableSharpening = d.sharpness > 0.0f; } }
    d.frameTimeDelta = cam->frame_ms > 0.0f ? cam->frame_ms : 16.7f;   /* ms; (fx1) the wall clock with the fix */
    d.preExposure = cam->pre_exposure;
    d.reset = reset ? true : false;
    d.cameraNear = cam->near_z > 0.0f ? cam->near_z : 0.1f;
    d.cameraFar = cam->far_z > d.cameraNear ? cam->far_z : 10000.0f;
    d.cameraFovAngleVertical = cam->fov_y > 0.0f ? cam->fov_y : 1.0f;
    d.viewSpaceToMetersFactor = cam->meters;   /* (fx1) 0.01: the game's unit is a centimetre (1 before the fix) */
    d.flags = linear ? 0u : (uint32_t)FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
    { static int dv = -1;   /* (fsr1) test switch: AMD's debug view (its inputs and internal buffers in panes) */
      if (dv < 0) { const char* e = getenv("PS3RECOMP_FFX_DEBUG_VIEW"); dv = e && *e == '1'; }
      if (dv) d.flags |= (uint32_t)FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW; }
    const ffxReturnCode_t r = F.dispatch(&F.ctx, &d.header);
    if (r != FFX_API_RETURN_OK) {
        if (F.n++ < 4u) FFX_LOG("dispatch failed (%u)\n", (unsigned)r);
        return 0;
    }
    if (F.n++ == 0u) FFX_LOG("first frame (%s)\n", F.version[0] ? F.version : "?");
    { static unsigned nr;   /* (fs3) how often the history starts afresh (a reset every frame would keep it from accumulating) */
      nr += d.reset ? 1u : 0u;
      if (F.n % 600u == 0u) { FFX_LOG("frames %u: %u resets in the last 600, jitter (%+.3f, %+.3f)\n", F.n, nr,
                                      d.jitterOffset.x, d.jitterOffset.y); nr = 0; } }
    return 1;
}

extern "C" void vk_ffxup_shutdown(void)
{
    ffx_release();
    if (F.dll) ffx_close(F.dll);
    const int want = F.want;
    memset(&F, 0, sizeof F);
    F.want = want;   /* (fx2) the menu's choice outlives a device */
}

#else   /* built without the SDK (or neither Windows nor Linux): FSR 2.2.1 (vk_fsr2.inc) is the temporal FSR */
extern "C" int vk_ffxup_wanted(void) { return 0; }
extern "C" int vk_ffxup_init(VkPhysicalDevice p, VkDevice d, PFN_vkGetDeviceProcAddr g, unsigned f) { (void)p; (void)d; (void)g; (void)f; return 0; }
extern "C" int vk_ffxup_ready(void) { return 0; }
extern "C" const char* vk_ffxup_why(void) { return "this build has no AMD FSR SDK"; }
extern "C" void vk_ffxup_want(int major) { (void)major; }
extern "C" int vk_ffxup_has(int major) { (void)major; return 0; }
extern "C" const char* vk_ffxup_version(void) { return NULL; }
extern "C" int vk_ffxup_evaluate(VkCommandBuffer c, const vk_dlss_image* a, const vk_dlss_image* z, const vk_dlss_image* m,
                                 const vk_dlss_image* k, const vk_dlss_image* o, const vk_fsr_cam* cam)
{ (void)c; (void)a; (void)z; (void)m; (void)k; (void)o; (void)cam; return 0; }
extern "C" void vk_ffxup_shutdown(void) {}
#endif
