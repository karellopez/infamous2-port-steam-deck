/* (fx3, 2026-12-11) AMD FSR 3 frame generation through AMD's FSR API (FSR SDK 2.4.0, MIT), Vulkan, Linux.
 *
 * libffx_fg_vk.so beside the exe (tools/ffx_linux/build_ffx_fg_linux.py, made by the normal build): AMD's FSR 3.1.6 frame
 * generation provider -- optical flow + frame interpolation -- built from the SDK's MIT source with Microsoft's DXC. NOT
 * AMD's frame interpolation swapchain: the game keeps its own swapchain and presents the generated frame itself
 * (rsx_vulkan_backend.c, "(fx3)": its own pacing thread, its menu and FPS HUD drawn on every shown frame), so the
 * provider is configured with FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY and its two dispatches are called by
 * hand, as AMD's swapchain would call them:
 *   - prepare (ffxDispatchDescFrameGenerationPrepareV2), at the title's composite: the scene depth and the camera motion
 *     vectors of this frame at the render size, with fx1's camera inputs (vk_fsr_cam_make: near / far, fov, the game's
 *     centimetres, the jitter when a temporal upscaler jitters, the wall-clock frame time, the reset at a camera cut);
 *     AMD's provider dilates them into its own images;
 *   - generate (ffxDispatchDescFrameGeneration), at the present: optical flow on the picture as shown (the game's HUD in
 *     it, the port's overlay not), then the frame half way between the previous picture and this one.
 * Separate from the upscaler: the same inputs whatever the Upscaler row says (Off, FSR 1, FSR 2.2, FSR 3.1); it needs
 * neither libffx_fsr3_vk.so nor the FSR 3.1 row. The device features its passes need (compute shader derivatives for
 * the SPD pyramid passes; subgroup arithmetic / quad, core) are the ones fx2 turns on for FSR 3.1.
 * Switches: PS3RECOMP_FRAMEGEN=1 (the option, read live by the present); PS3RECOMP_FG_LIB=0 (never load the library);
 * PS3RECOMP_FG_DEBUG_VIEW=1 (AMD's debug view in the generated frames); PS3RECOMP_FG_DEBUG_TEAR=1 (AMD's tear lines). */
#define VK_NO_PROTOTYPES
#include "vk_fg.h"
#include "vk_ffxup.h"   /* VK_FFXUP_* device feature bits */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(PS3RECOMP_FFXUP) && defined(__linux__) && defined(PS3RECOMP_FG_SDK)
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#define __declspec(x)
#include <ffx_api.h>
#include <ffx_api_types.h>
#include <vk/ffx_api_vk.h>
#include <ffx_framegeneration.h>
#undef __declspec

#define FG_LOG(...) do { fprintf(stderr, "[RSX vulkan] [fg] " __VA_ARGS__); } while (0)
#define FG_LIB_NAME "libffx_fg_vk.so"

static struct {
    int tried, ok, failed;
    void* lib;
    PfnFfxCreateContext create;
    PfnFfxDestroyContext destroy;
    PfnFfxQuery query;
    PfnFfxDispatch dispatch;
    PfnFfxConfigure configure;
    VkDevice dev;
    VkPhysicalDevice phys;
    PFN_vkGetDeviceProcAddr gdpa;
    ffxContext ctx;
    unsigned dw, dh, rw, rh;          /* the context's display / max render size */
    unsigned want_rw, want_rh;        /* the render size the last prepare saw (the next context's) */
    uint64_t fid;                     /* the frame id of the last prepare */
    int prepared;                     /* a prepare for this frame waits for its generate */
    int reset_next;                   /* the next prepare / generate start afresh */
    int release_pending;              /* the context goes after this frame's submit (vk_fg_after_submit) */
    unsigned n_prep, n_gen, n_fail, nmsg;
    uint64_t gen_fid;                 /* (fg2) the last generate's frame id, whether it reset, whether its id followed the last */
    int gen_reset, gen_disjoint, prep_reset;
    int said_hudless;
    char why[200];
    char version[32];
} G;

static char s_dir[1024];
static const char* fg_exe_dir(void)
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

extern "C" int vk_fg_wanted(void)
{
    static int w = -1;
    if (w < 0) {
        const char* e = getenv("PS3RECOMP_FG_LIB");
        char p[1100];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", fg_exe_dir(), FG_LIB_NAME);
        const int here = stat(p, &st) == 0 && S_ISREG(st.st_mode);
        w = !(e && *e == '0') && here;
        if (e && *e == '0') snprintf(G.why, sizeof G.why, "switched off (PS3RECOMP_FG_LIB=0)");
        else if (!here) snprintf(G.why, sizeof G.why, "%s is not beside the game program", FG_LIB_NAME);
        if (w) FG_LOG("AMD FSR 3 frame generation (%s, built from AMD's MIT source) is here: the Frame generation option can run it\n", FG_LIB_NAME);
        else FG_LOG("AMD FSR 3 frame generation: %s; the Frame generation option is not available\n", G.why);
    }
    return w;
}

static void fg_msg(uint32_t type, const wchar_t* msg)
{
    if (!msg || G.nmsg >= 40u) return;
    G.nmsg++;
    fprintf(stderr, "[RSX vulkan] [fg] amd %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", msg);
}

extern "C" int vk_fg_init(VkPhysicalDevice phys, VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, unsigned feats)
{
    if (G.tried) return G.ok;
    G.tried = 1;
    if (!vk_fg_wanted()) return 0;
    char p[1100];
    snprintf(p, sizeof p, "%s/%s", fg_exe_dir(), FG_LIB_NAME);
    G.lib = dlopen(p, RTLD_NOW | RTLD_LOCAL);
    if (!G.lib) {
        const char* de = dlerror();
        snprintf(G.why, sizeof G.why, "%s could not be loaded (%s)", FG_LIB_NAME, de ? de : "?");
        FG_LOG("%s\n", G.why); return 0;
    }
    G.create = (PfnFfxCreateContext)dlsym(G.lib, "ffxCreateContext");
    G.destroy = (PfnFfxDestroyContext)dlsym(G.lib, "ffxDestroyContext");
    G.query = (PfnFfxQuery)dlsym(G.lib, "ffxQuery");
    G.dispatch = (PfnFfxDispatch)dlsym(G.lib, "ffxDispatch");
    G.configure = (PfnFfxConfigure)dlsym(G.lib, "ffxConfigure");
    if (!G.create || !G.destroy || !G.query || !G.dispatch || !G.configure) {
        snprintf(G.why, sizeof G.why, "%s lacks the FSR API entry points", FG_LIB_NAME);
        FG_LOG("%s\n", G.why); dlclose(G.lib); G.lib = NULL; return 0;
    }
    typedef unsigned (*PfnFlags)(void);
    typedef const char* (*PfnInfo)(void);
    PfnFlags fl = (PfnFlags)dlsym(G.lib, "ffxLinuxBuildFlags");
    PfnInfo in = (PfnInfo)dlsym(G.lib, "ffxLinuxBuildInfo");
    const unsigned bf = fl ? fl() : 0u;
    FG_LOG("library: %s; device: compute derivatives %s\n", in ? in() : "?", (feats & VK_FFXUP_DERIV) ? "on" : "off");
    if ((bf & 2u) && !(feats & VK_FFXUP_DERIV)) {
        snprintf(G.why, sizeof G.why, "the graphics driver has no compute shader derivatives (VK_KHR_compute_shader_derivatives), "
                 "which frame generation's passes need");
        FG_LOG("%s: frame generation not available\n", G.why);
        dlclose(G.lib); G.lib = NULL; return 0;
    }
    G.phys = phys; G.dev = dev; G.gdpa = gdpa;
    G.ok = 1;
    G.reset_next = 1;
    return 1;
}

extern "C" int vk_fg_ready(void) { return G.ok && !G.failed; }
extern "C" const char* vk_fg_why(void)
{
    if (G.ok && !G.failed) return NULL;
    return G.why[0] ? G.why : G.tried ? "frame generation could not start" : "not loaded";
}
extern "C" void vk_fg_stats(unsigned* prepared, unsigned* generated, unsigned* failed)
{
    if (prepared) *prepared = G.n_prep;
    if (generated) *generated = G.n_gen;
    if (failed) *failed = G.n_fail;
}

static FfxApiResource fg_res(const vk_dlss_image* im, uint32_t usage)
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

/* the backend's: the pacing thread's presents done and the GPU idle (rsx_vulkan_backend.c vk_fg_present.inc), before a
 * context goes -- frames in flight still use its images (destroyed under them, the GPU faulted: the first toggle off of
 * fx3's in-run A/B stalled every present for ~20 s) */
extern "C" void vk_fg_device_idle(void);
/* The context goes only after the frame being recorded is submitted: its prepare (at the composite) is already in the frame's
 * command buffer with the context's images and descriptor sets -- destroyed before the submit, the submit failed and the
 * frame's swapchain image was never presented (fx3's first in-run A/B: every acquire timed out after the first toggle off). */
extern "C" void vk_fg_release(void)
{
    if (G.ctx) G.release_pending = 1;
    G.prepared = 0;
    G.reset_next = 1;
}
extern "C" void vk_fg_after_submit(void)
{
    if (!G.release_pending) return;
    G.release_pending = 0;
    if (G.ctx) { vk_fg_device_idle(); G.destroy(&G.ctx, NULL); G.ctx = NULL; FG_LOG("context released\n"); }
    G.dw = G.dh = G.rw = G.rh = 0;
    G.prepared = 0;
    G.reset_next = 1;
}

static unsigned fg_flags(void)
{
    static int dv = -1, tl = -1;
    if (dv < 0) { const char* e = getenv("PS3RECOMP_FG_DEBUG_VIEW"); dv = e && *e == '1';
                  e = getenv("PS3RECOMP_FG_DEBUG_TEAR"); tl = e && *e == '1'; }
    return (dv ? (unsigned)FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW : 0u) | (tl ? (unsigned)FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES : 0u);
}

/* the context for this display size (the present's picture) and render size (the prepare's) */
static int fg_context(unsigned dw, unsigned dh, unsigned rw, unsigned rh)
{
    if (G.ctx && G.dw == dw && G.dh == dh && G.rw >= rw && G.rh >= rh) return 1;
    if (G.ctx || G.release_pending) { vk_fg_release(); return 0; }   /* the old one goes after this frame; a new one next frame */
    VkDeviceContext dc = { G.dev, G.phys, G.gdpa };
    ffxCreateContextDescFrameGenerationVersion ver;
    memset(&ver, 0, sizeof ver);
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    ver.version = FFX_FRAMEGENERATION_VERSION;
    ffxCreateBackendVKDesc be;
    memset(&be, 0, sizeof be);
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    be.header.pNext = &ver.header;
    be.deviceContext = dc;
    ffxCreateContextDescFrameGeneration cd;
    memset(&cd, 0, sizeof cd);
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    cd.header.pNext = &be.header;
    cd.flags = 0;   /* depth not inverted, finite; vectors at the render size, without jitter; LDR */
    cd.displaySize.width = dw; cd.displaySize.height = dh;
    cd.maxRenderSize.width = rw; cd.maxRenderSize.height = rh;
    cd.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    const ffxReturnCode_t r = G.create(&G.ctx, &cd.header, NULL);
    if (r != FFX_API_RETURN_OK || !G.ctx) {
        snprintf(G.why, sizeof G.why, "AMD's frame generation context could not be made (FSR API error %u)", (unsigned)r);
        FG_LOG("%s: frame generation off\n", G.why);
        G.ctx = NULL; G.failed = 1; return 0;
    }
    /* AMD's messages (errors / warnings) to the log */
    { ffxConfigureDescGlobalDebug dbg;
      memset(&dbg, 0, sizeof dbg);
      dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
      dbg.fpMessage = fg_msg;
      dbg.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
      (void)G.configure(&G.ctx, &dbg.header); }
    ffxQueryGetProviderVersion pv;
    memset(&pv, 0, sizeof pv);
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (G.query(&G.ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName)
        snprintf(G.version, sizeof G.version, "%s", pv.versionName);
    G.dw = dw; G.dh = dh; G.rw = rw; G.rh = rh;
    G.reset_next = 1;
    G.prepared = 0;
    FG_LOG("context: picture %ux%u, render up to %ux%u, provider %s\n", dw, dh, rw, rh, G.version[0] ? G.version : "?");
    return 1;
}

extern "C" int vk_fg_prepare(VkCommandBuffer cmd, const vk_dlss_image* depth, const vk_dlss_image* mv, const vk_fsr_cam* cam)
{
    if (!G.ok || G.failed || !depth || !mv || !cam) return 0;
    G.want_rw = depth->w; G.want_rh = depth->h;
    G.prepared = 0;
    if (!G.ctx || G.release_pending || depth->w > G.rw || depth->h > G.rh) { G.reset_next = 1; return 0; }   /* made at the next present */
    if (depth->format != VK_FORMAT_D32_SFLOAT && depth->format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
        snprintf(G.why, sizeof G.why, "the scene depth's format (%d) is not a 32-bit float one", (int)depth->format);
        FG_LOG("%s: frame generation off\n", G.why);
        G.failed = 1; return 0;
    }
    const uint64_t fid = G.fid + 1;
    ffxDispatchDescFrameGenerationPrepareV2 d;
    memset(&d, 0, sizeof d);
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    d.frameID = fid;
    d.flags = fg_flags();
    d.commandList = (void*)cmd;
    d.renderSize.width = depth->w; d.renderSize.height = depth->h;
    d.jitterOffset.x = cam->jitter[0]; d.jitterOffset.y = cam->jitter[1];
    d.motionVectorScale.x = 1.0f; d.motionVectorScale.y = 1.0f;   /* render pixels */
    d.frameTimeDelta = cam->frame_ms > 0.0f ? cam->frame_ms : 16.7f;
    d.reset = (cam->reset || G.reset_next) ? true : false;
    d.cameraNear = cam->near_z > 0.0f ? cam->near_z : 0.1f;
    d.cameraFar = cam->far_z > d.cameraNear ? cam->far_z : 10000.0f;
    d.cameraFovAngleVertical = cam->fov_y > 0.0f ? cam->fov_y : 1.0f;
    d.viewSpaceToMetersFactor = cam->meters > 0.0f ? cam->meters : 1.0f;
    d.depth = fg_res(depth, FFX_API_RESOURCE_USAGE_DEPTHTARGET |
                            (depth->format == VK_FORMAT_D32_SFLOAT_S8_UINT ? FFX_API_RESOURCE_USAGE_STENCILTARGET : 0));
    d.motionVectors = fg_res(mv, FFX_API_RESOURCE_USAGE_READ_ONLY);
    const ffxReturnCode_t r = G.dispatch(&G.ctx, &d.header);
    if (r != FFX_API_RETURN_OK) {
        if (G.n_fail++ < 4u) FG_LOG("prepare failed (%u)\n", (unsigned)r);
        G.reset_next = 1;
        return 0;
    }
    G.fid = fid;
    G.prepared = 1;
    G.prep_reset = d.reset ? 1 : 0;   /* (fg2) AMD's provider resets the generate of a prepare that asked to */
    if (d.reset) G.reset_next = 2;   /* the generate of this frame resets too */
    else G.reset_next = 0;
    if (G.n_prep++ == 0u)
        FG_LOG("first prepare: render %ux%u, near %g far %g, fov %.1f deg, %g m a unit, jitter (%+.3f, %+.3f) px, %.1f ms\n",
               depth->w, depth->h, d.cameraNear, d.cameraFar, d.cameraFovAngleVertical * 57.29578, d.viewSpaceToMetersFactor,
               d.jitterOffset.x, d.jitterOffset.y, d.frameTimeDelta);
    return 1;
}

extern "C" void vk_fg_frame_skipped(void) { G.prepared = 0; G.reset_next = 1; }

extern "C" int vk_fg_generate(VkCommandBuffer cmd, const vk_dlss_image* color, const vk_dlss_image* hudless, const vk_dlss_image* out)
{
    if (!G.ok || G.failed || !color || !out || G.release_pending) return 0;
    /* the context follows the picture's size and the render size the prepares see; a new one starts at the next frame */
    const unsigned rw = G.want_rw ? G.want_rw : color->w, rh = G.want_rh ? G.want_rh : color->h;
    if (!G.ctx || G.dw != color->w || G.dh != color->h || rw > G.rw || rh > G.rh) {
        fg_context(color->w, color->h, rw, rh);
        return 0;
    }
    if (!G.prepared) { G.reset_next = 1; return 0; }
    G.prepared = 0;
    ffxConfigureDescFrameGeneration c;
    memset(&c, 0, sizeof c);
    c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    c.swapChain = NULL;
    c.frameGenerationEnabled = true;
    c.allowAsyncWorkloads = false;
    c.flags = fg_flags() | (unsigned)FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    c.onlyPresentGenerated = false;
    c.frameID = G.fid;
    /* (fg2) the picture WITHOUT the game's HUD (the same post chain, the same scaling): AMD's optical flow and interpolation
     * run on it, and its last pass puts the HUD back from presentColor wherever the two differ (the current real frame's HUD,
     * never interpolated: the minimap, meters and text are not warped) */
    if (hudless && hudless->image && hudless->w == color->w && hudless->h == color->h) {
        c.HUDLessColor = fg_res(hudless, FFX_API_RESOURCE_USAGE_READ_ONLY);
        if (!G.said_hudless) { G.said_hudless = 1; FG_LOG("the game's HUD kept out of interpolation (AMD's HUD-less input, %ux%u)\n", hudless->w, hudless->h); }
    }
    ffxReturnCode_t r = G.configure(&G.ctx, &c.header);
    if (r != FFX_API_RETURN_OK) {
        if (G.n_fail++ < 4u) FG_LOG("configure failed (%u)\n", (unsigned)r);
        G.reset_next = 1; return 0;
    }
    ffxDispatchDescFrameGeneration d;
    memset(&d, 0, sizeof d);
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    d.commandList = (void*)cmd;
    d.presentColor = fg_res(color, FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.outputs[0] = fg_res(out, FFX_API_RESOURCE_USAGE_UAV);
    d.numGeneratedFrames = 1;
    d.reset = G.reset_next ? true : false;
    d.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    d.minMaxLuminance[0] = 0.0f; d.minMaxLuminance[1] = 1000.0f;
    d.frameID = G.fid;
    G.gen_disjoint = G.gen_fid && G.fid != G.gen_fid + 1u;   /* (fg2) AMD's provider resets then too */
    G.gen_fid = G.fid; G.gen_reset = (d.reset ? 1 : 0) | (G.prep_reset ? 2 : 0);   /* 1 the generate's, 2 its prepare's */
    r = G.dispatch(&G.ctx, &d.header);
    if (r != FFX_API_RETURN_OK) {
        if (G.n_fail++ < 4u) FG_LOG("generate failed (%u)\n", (unsigned)r);
        G.reset_next = 1; return 0;
    }
    const int was_reset = G.reset_next != 0;
    G.reset_next = 0;
    if (G.n_gen++ == 0u) FG_LOG("first generated frame (%ux%u%s)\n", color->w, color->h, was_reset ? ", reset" : "");
    /* a reset generates no motion: AMD's output is then the current picture (shown, not a jump) */
    return 1;
}

extern "C" void vk_fg_last(unsigned long long* fid, int* reset, int* disjoint, unsigned* prepares)
{
    if (fid) *fid = G.gen_fid;
    if (reset) *reset = G.gen_reset;
    if (disjoint) *disjoint = G.gen_disjoint;
    if (prepares) *prepares = G.n_prep;
}
extern "C" void vk_fg_shutdown(void)
{
    if (G.ctx) { vk_fg_device_idle(); G.destroy(&G.ctx, NULL); G.ctx = NULL; }
    if (G.lib) dlclose(G.lib);
    memset(&G, 0, sizeof G);
}

#else   /* no SDK at build time, or not Linux: the option says it is not here */
extern "C" int vk_fg_wanted(void) { return 0; }
extern "C" int vk_fg_init(VkPhysicalDevice p, VkDevice d, PFN_vkGetDeviceProcAddr g, unsigned f) { (void)p; (void)d; (void)g; (void)f; return 0; }
extern "C" int vk_fg_ready(void) { return 0; }
extern "C" const char* vk_fg_why(void) { return "this build has no AMD FSR 3 frame generation (Linux builds with the FSR SDK)"; }
extern "C" int vk_fg_prepare(VkCommandBuffer c, const vk_dlss_image* z, const vk_dlss_image* m, const vk_fsr_cam* cam)
{ (void)c; (void)z; (void)m; (void)cam; return 0; }
extern "C" int vk_fg_generate(VkCommandBuffer c, const vk_dlss_image* a, const vk_dlss_image* h, const vk_dlss_image* o) { (void)c; (void)a; (void)h; (void)o; return 0; }
extern "C" void vk_fg_frame_skipped(void) {}
extern "C" void vk_fg_release(void) {}
extern "C" void vk_fg_after_submit(void) {}
extern "C" void vk_fg_shutdown(void) {}
extern "C" void vk_fg_stats(unsigned* a, unsigned* b, unsigned* c) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; }
extern "C" void vk_fg_last(unsigned long long* f, int* r, int* d, unsigned* p) { if (f) *f = 0; if (r) *r = 0; if (d) *d = 0; if (p) *p = 0; }
#endif
