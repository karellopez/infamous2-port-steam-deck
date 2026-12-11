/*
 * ps3recomp - Vulkan RSX Backend. See rsx_vulkan_backend.h.
 *
 * The file, in order:
 *   loader and device      libvulkan by dlopen, Vulkan 1.0 entry points only;
 *                          device choice, BC textures when the device has them
 *   memory, images, submit helpers
 *   vtable fallback path   the null backend's fixed-function contract:
 *                          position = attribute 0, flat colour = attribute 3
 *                          of each triangle's first vertex, texcoord0 =
 *                          attribute 8, fetched and expanded through the
 *                          shared rsx_fetch_attrib(); unit 0 decoded through
 *                          rsx_texture_decode(); depth test, no blend/stencil
 *   disk caches            translated SPIR-V and the VkPipelineCache, kept
 *                          between runs (PS3RECOMP_VK_SHADER_CACHE)
 *   vtable guest programs  the same path running the decompilers' HLSL, with
 *                          whole mip chains and per-unit samplers
 *   optional window        SDL3 + swapchain; a present blits the frame into it
 *   draw engine backend    rsx_draw_backend: targets, clears, present and
 *                          readback (E1), pipelines and draws (E2), textures,
 *                          surface views and samplers (E3), depth snapshots
 *                          (E4), colour snapshots and the GPU light, SSAO
 *                          and depth-decode passes (E5, GLSL in
 *                          vulkan/rsx_vk_passes_glsl.h) -- the stage names
 *                          in the commit history
 *   public entry points    init picks the path, shutdown undoes everything
 *
 * Deliberately synchronous: every clear, draw and present is one one-shot
 * command buffer, submitted and waited on. Slow and trivially correct; it is
 * what lets the engine's submit_and_wait and staging reuse cost nothing, and
 * batching is the first thing to change once correctness is settled.
 *
 * Images stay in VK_IMAGE_LAYOUT_GENERAL for their whole life: legal for
 * transfers, sampling and as attachments, so there is no layout bookkeeping.
 *
 * Shaders: libs/video/vulkan/rsx_vk_fallback.{vert,frag}, embedded as SPIR-V.
 * Regenerate after editing them with:
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_vert_spv \
 *       -o rsx_vk_fallback_vert.spv.h rsx_vk_fallback.vert
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_frag_spv \
 *       -o rsx_vk_fallback_frag.spv.h rsx_vk_fallback.frag
 * then `expand -t 4` both outputs: glslang indents with tabs, the project
 * with spaces.
 */

#if !defined(_WIN32) || defined(PS3RECOMP_RSX_VULKAN)   /* Windows: opt-in build */

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "vk_dlss.h"   /* [up] NVIDIA DLSS (stubs without the SDK) */
#include "vk_ffxup.h"  /* [up] AMD FSR 3.1 / 4 through AMD's FSR API (stubs without the SDK) */
#include "vk_fg.h"     /* (fx3) AMD FSR 3 frame generation (stubs without the SDK / off Linux) */

#include "rsx_vulkan_backend.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_shader_spirv.h"
#include "rsx_draw_engine.h"
#include "vulkan/rsx_vk_fallback_vert.spv.h"
#include "vulkan/rsx_vk_fallback_frag.spv.h"
#include "vulkan/rsx_vk_passes_glsl.h"
#include "vk_postfx.h"                           /* [postfx] AA, sharpening, anisotropy */
#include "../../include/ps3emu/ps3_ftrace.h"    /* PS3_FTRACE: GPU_WAIT spans at each fence wait */
#include "../../include/ps3emu/ps3_toggles.h"   /* PS3_TOGGLE_FILE: PS3RECOMP_VK_BIAS_RESET live */
#include "../../include/ps3emu/ps3_settings.h"  /* [overlay] PC settings the in-game menu changes live */
#include "../../include/ps3emu/ps3_discord.h"   /* [discord] Rich Presence (libs/misc/ps3_discord.c) */
#include "../../include/ps3emu/ps3_lightfx.h"   /* [light] the menu's Lighting page: AO, light dither */
#include "../../include/ps3emu/ps3_hitchcatch.h" /* PS3RECOMP_HITCHCATCH: stacks of the frozen frames */
#include "../../include/ps3emu/ps3_achievements.h" /* ps3_rl_ach_frame: RecompLauncher achievements */
#include "../../include/ps3emu/ps3_liveab.h"     /* (ft1) PS3_LIVEAB: the in-run A/B (bench only) */
#include "vk_overlay.h"                          /* [overlay] HUD + settings menu (vk_overlay.cpp) */
#include "rsx_image_io.h"                        /* [fx] texture-pack PNGs */

/* SDL3 is already required off Windows (cellPad, cellAudio); here it only
 * opens the optional window. Same include style as those two. */
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>     /* log2, fabs (vk_upscale.inc): Linux has no implicit include */
#ifdef _WIN32
#  include <psapi.h>    /* (dips) K32GetProcessMemoryInfo: the play log's pf= (kernel32, no psapi.lib) */
#  define PORT_DECK_DEFAULT 0   /* PR #119's Deck-measured defaults: on for Linux, off on Windows until measured there */
#else
#  define PORT_DECK_DEFAULT 1
#endif
/* The disk caches: on Windows CreateDirectoryA, GetFileAttributesA and
 * MoveFileExA, from the <windows.h> ps3_ftrace.h already includes. */
#ifndef _WIN32
#include <sys/stat.h>       /* mkdir, stat */
#include <unistd.h>         /* getpid */
#include <pthread.h>        /* the background pipeline-cache save */
#include <sched.h>
#endif

/* ---------------------------------------------------------------------------
 * Run-time loaded entry points (Vulkan 1.0 core only)
 * -------------------------------------------------------------------------*/
#define VK_GLOBAL_FNS(X) X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties)
#define VK_INSTANCE_FNS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)
#define VK_DEVICE_FNS(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkInvalidateMappedMemoryRanges) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkQueueSubmit) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkResetDescriptorPool) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) \
    X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) \
    X(vkCmdSetStencilReference) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) \
    X(vkCmdSetDepthBias) X(vkCmdSetDepthBounds) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCmdBlitImage) X(vkCmdCopyImage) \
    X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) \
    X(vkGetQueryPoolResults) X(vkGetFenceStatus) \
    X(vkCreateComputePipelines) X(vkCmdDispatch)   /* (edge2) */
/* Window-system entry points, loaded only when a window was requested, so a
 * headless run never depends on a driver that can present. */
#define VK_WSI_INSTANCE_FNS(X) \
    X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VK_WSI_DEVICE_FNS(X) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)

#define VK_DECLARE(name) static PFN_##name p##name;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr;
VK_GLOBAL_FNS(VK_DECLARE)
VK_INSTANCE_FNS(VK_DECLARE)
VK_DEVICE_FNS(VK_DECLARE)
VK_WSI_INSTANCE_FNS(VK_DECLARE)
VK_WSI_DEVICE_FNS(VK_DECLARE)

/* GPU timestamp profiler (PS3RECOMP_VK_GPU_PROF): what each interval recorded. The
 * call-like macros count; the loader's assignments (no parentheses) are untouched,
 * and a macro does not expand inside itself, so the real pointer is called. */
static u32 s_gp_ops[8];
/* (track C) PS3_RSX_BARBATCH: every command this file records that executes GPU work (or a barrier) bumps the
 * recording thread's command count, so the barrier helpers can tell "nothing recorded since the last full
 * barrier" exactly (vk_bb_*). State-only commands (binds, viewport, scissor, timestamps) do not count. */
static _Thread_local u32 t_vk_cmd_seq;
/* (small spoons 6) every recorded command that reads or writes an image outside an engine pass's indexed draws
 * (copies, clears, blits, readbacks, non-indexed draws, any render pass begin) moves t_vk_other: an engine pass
 * start may leave its full barrier out only when nothing of that kind was recorded since the last one (vk_hz_*) */
static _Thread_local u32 t_vk_other;
static _Thread_local int t_vk_other_line;   /* (night 2026-12-01) the call site of the last such command (PS3_VK_BARSITE) */
#define pvkCmdCopyImage(...)              (t_vk_cmd_seq++, t_vk_other++, t_vk_other_line = __LINE__, s_gp_ops[0]++, pvkCmdCopyImage(__VA_ARGS__))
#define pvkCmdCopyBufferToImage(...)      (t_vk_cmd_seq++, t_vk_other++, t_vk_other_line = __LINE__, s_gp_ops[1]++, pvkCmdCopyBufferToImage(__VA_ARGS__))
#define pvkCmdCopyImageToBuffer(...)      (t_vk_cmd_seq++, t_vk_other++, t_vk_other_line = __LINE__, s_gp_ops[2]++, pvkCmdCopyImageToBuffer(__VA_ARGS__))
#define pvkCmdClearColorImage(...)        (t_vk_cmd_seq++, t_vk_other++, t_vk_other_line = __LINE__, s_gp_ops[3]++, pvkCmdClearColorImage(__VA_ARGS__))
#define pvkCmdClearDepthStencilImage(...) (t_vk_cmd_seq++, t_vk_other++, t_vk_other_line = __LINE__, s_gp_ops[4]++, pvkCmdClearDepthStencilImage(__VA_ARGS__))
#define pvkCmdBlitImage(...)              (t_vk_cmd_seq++, t_vk_other++, t_vk_other_line = __LINE__, s_gp_ops[5]++, pvkCmdBlitImage(__VA_ARGS__))
#define pvkCmdPipelineBarrier(...)        (t_vk_cmd_seq++, s_gp_ops[6]++, pvkCmdPipelineBarrier(__VA_ARGS__))
/* (morning 12-01) s_gp_verts: indices / vertices drawn since the last GPU-profiler stamp (PS3RECOMP_VK_GPU_PROF_DUMP's
 * "vtx="): whether a pass costs by its draw count or by its geometry */
static u64 s_gp_verts;
/* (drawmerge) with PS3RECOMP_VK_MERGE_STATS: the draws since the last stamp that could join the draw before them,
 * by tier: [0] as is, [1] + vertex constants by draw (fragment window the same), [2] + all constants by draw,
 * [3] + textures by draw, [4] any tier and the same mesh again (instancing). GPU_PROF=3 prints them per pass. */
static u32 s_gp_mj[8];   /* [5..7]: pipeline, set, buffer binds (filled at the stamp) */
#define pvkCmdDrawIndexed(cb_, n_, ...)   (t_vk_cmd_seq++, s_gp_ops[7]++, s_gp_verts += (n_), pvkCmdDrawIndexed(cb_, n_, __VA_ARGS__))
#define pvkCmdDraw(cb_, n_, ...)          (t_vk_cmd_seq++, t_vk_other++, t_vk_other_line = __LINE__, s_gp_ops[7]++, s_gp_verts += (n_), pvkCmdDraw(cb_, n_, __VA_ARGS__))
#define pvkCmdBeginRenderPass(...)        (t_vk_cmd_seq++, pvkCmdBeginRenderPass(__VA_ARGS__))

/* (deck) PS3RECOMP_VK_CALLSTATS=<frames>: Vulkan calls per frame by kind, printed every <frames> frames
 * (vk_callstats_frame, at each present) -- which per-draw calls the driver is paying for. */
static u64 s_vcs[12];
static const char* const s_vcs_name[12] = { "pipe", "dsets", "vbufs", "ibuf", "pushc", "viewport", "scissor",
                                            "sref", "dbias", "beginrp", "upd_ds", "alloc_ds" };
#define pvkCmdBindPipeline(...)           (s_vcs[0]++, pvkCmdBindPipeline(__VA_ARGS__))
/* (draw-merge) every descriptor-set bind and command-buffer begin this file records moves s_vk_dsb_seq:
 * PS3RECOMP_VK_SET_REUSE (vk_fd_record) skips a bind only when nothing moved it since its own */
static u32 s_vk_dsb_seq;
#define pvkCmdBindDescriptorSets(...)     (s_vcs[1]++, s_vk_dsb_seq++, pvkCmdBindDescriptorSets(__VA_ARGS__))
#define pvkBeginCommandBuffer(...)        (s_vk_dsb_seq++, pvkBeginCommandBuffer(__VA_ARGS__))
#define pvkCmdBindVertexBuffers(...)      (s_vcs[2]++, pvkCmdBindVertexBuffers(__VA_ARGS__))
#define pvkCmdBindIndexBuffer(...)        (s_vcs[3]++, pvkCmdBindIndexBuffer(__VA_ARGS__))
#define pvkCmdPushConstants(...)          (s_vcs[4]++, pvkCmdPushConstants(__VA_ARGS__))
#define pvkCmdSetViewport(...)            (s_vcs[5]++, pvkCmdSetViewport(__VA_ARGS__))
#define pvkCmdSetScissor(...)             (s_vcs[6]++, pvkCmdSetScissor(__VA_ARGS__))
#define pvkCmdSetStencilReference(...)    (s_vcs[7]++, pvkCmdSetStencilReference(__VA_ARGS__))
#define pvkCmdSetDepthBias(...)           (s_vcs[8]++, pvkCmdSetDepthBias(__VA_ARGS__))
#define pvkCmdBeginRenderPass(...)        (s_vcs[9]++, t_vk_other++, t_vk_other_line = __LINE__, pvkCmdBeginRenderPass(__VA_ARGS__))
#define pvkUpdateDescriptorSets(...)      (s_vcs[10]++, pvkUpdateDescriptorSets(__VA_ARGS__))
#define pvkAllocateDescriptorSets(...)    (s_vcs[11]++, pvkAllocateDescriptorSets(__VA_ARGS__))
static void vk_callstats_frame(void)
{
    static int every = -1; static u32 nf; static u64 d0;
    if (__builtin_expect(every < 0, 0)) { const char* e = getenv("PS3RECOMP_VK_CALLSTATS"); every = e ? atoi(e) : 0; }
    if (every <= 0 || ++nf < (u32)every) return;
    const u64 draws = (u64)s_gp_ops[7];
    fprintf(stderr, "[vk calls] per frame over %u:", nf);
    for (int k = 0; k < 12; k++) { fprintf(stderr, " %s %.0f", s_vcs_name[k], (double)s_vcs[k] / nf); s_vcs[k] = 0; }
    fprintf(stderr, " (draw calls counted by the GPU profiler: %.0f)\n", (double)(draws - d0) / nf);
    d0 = draws; nf = 0;
}

/* PS3RECOMP_VK_THREADED: vkCmd* recording on a second thread (vk_threaded_rec.h) */
#include "vk_threaded_rec.h"
/* (edge2) PS3RECOMP_EDGE_GPU (vk_edge.inc): the compute command buffer put in front of a submission of the
 * slot's frame command buffer, and a slot's completion */
static VkCommandBuffer vk_edge_presubmit(u32 slot);
static void vk_edge_completed(void);
#include "rsx_split.h"          /* (rsx-par) g_rsx_drain_end_hook (PS3RECOMP_VK_BT) */

/* ---------------------------------------------------------------------------
 * (rsx5, round 3) The background log writer: PS3RECOMP_LOG_ASYNC (default 1;
 * 0 = every write on the calling thread, as before).
 *
 * The play log's once-a-second line (PS3RECOMP_PLAYLOG: on in every play
 * session and every test) was written and flushed by the RSX thread inside
 * the present. The logs live on S:, a busy 2 TB SMR hard disk, where that
 * small write sometimes took 130-650 ms -- and the whole game stood still
 * with it: every "present stall" of the 2026-11-09 soaks began exactly at a
 * per-second line (the HITCH frame starts where the line was written). The
 * engine's [limits] lines went to stderr, a pipe the test runner copies to
 * the same disk. Now those threads only append to a buffer; this thread
 * writes and flushes (and serves the game-side screenshots, vk_shot_*).
 * Lines reach the file within ~50 ms; at exit everything queued is written.
 * -------------------------------------------------------------------------*/
#include <stdarg.h>
enum { VK_AIO_ERR, VK_AIO_PL, VK_AIO_SINKS };
typedef struct { char* buf; size_t n, cap; } vk_aio_q;
static struct {
    int on;                              /* 0 unread, -1 off (direct), 1 thread running, 2 stopped */
    vk_aio_q q[VK_AIO_SINKS];            /* bytes waiting, per sink (under the lock) */
    FILE* f[VK_AIO_SINKS];               /* stderr, the play log */
    int flush_req, quit;
    unsigned long long dropped;          /* refused: a sink more than 8 MB behind */
    volatile unsigned long long max_ns;  /* longest write+flush since vk_aio_take_max */
    void (*poll)(void);                  /* vk_shot_poll: on every wake, at least every 50 ms */
#ifdef _WIN32
    SRWLOCK lock; CONDITION_VARIABLE cv; HANDLE th;
#else
    pthread_mutex_t lock; pthread_cond_t cv; pthread_t th;
#endif
} s_aio;
#ifdef _WIN32
static void vk_aio_lock(void)   { AcquireSRWLockExclusive(&s_aio.lock); }
static void vk_aio_unlock(void) { ReleaseSRWLockExclusive(&s_aio.lock); }
static void vk_aio_signal(void) { WakeConditionVariable(&s_aio.cv); }
static void vk_aio_sleep(u32 ms) { SleepConditionVariableSRW(&s_aio.cv, &s_aio.lock, ms ? ms : INFINITE, 0); }
#else
static void vk_aio_lock(void)   { pthread_mutex_lock(&s_aio.lock); }
static void vk_aio_unlock(void) { pthread_mutex_unlock(&s_aio.lock); }
static void vk_aio_signal(void) { pthread_cond_signal(&s_aio.cv); }
static void vk_aio_sleep(u32 ms)
{
    if (!ms) { pthread_cond_wait(&s_aio.cv, &s_aio.lock); return; }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)(ms % 1000u) * 1000000L; ts.tv_sec += ms / 1000u + ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    pthread_cond_timedwait(&s_aio.cv, &s_aio.lock, &ts);
}
#endif
static int vk_aio_pending(void)
{
    for (int i = 0; i < VK_AIO_SINKS; i++) if (s_aio.q[i].n) return 1;
    return 0;
}
/* the writes themselves (this thread, or the caller's when the thread is off) */
static void vk_aio_put(int sink, const char* s, size_t n, int flush)
{
    FILE* f = s_aio.f[sink] ? s_aio.f[sink] : stderr;
    const u64 t0 = ps3_ft_now();
    if (n) fwrite(s, 1, n, f);
    if (flush || sink == VK_AIO_ERR) fflush(f);
    const u64 d = ps3_ft_now() - t0;
    if (d > s_aio.max_ns) s_aio.max_ns = d;    /* a gauge: a lost race only loses a sample */
}
#ifdef _WIN32
static DWORD WINAPI vk_aio_main(LPVOID unused)
#else
static void* vk_aio_main(void* unused)
#endif
{
    (void)unused;
    vk_aio_q mine[VK_AIO_SINKS];
    memset(mine, 0, sizeof mine);
    for (;;) {
        vk_aio_lock();
        if (!s_aio.quit && !s_aio.flush_req && !vk_aio_pending()) vk_aio_sleep(s_aio.poll ? 50u : 0u);
        const int quit = s_aio.quit, flush = s_aio.flush_req;
        s_aio.flush_req = 0;
        for (int i = 0; i < VK_AIO_SINKS; i++) {   /* take the bytes, leave an empty buffer */
            const vk_aio_q t = s_aio.q[i]; s_aio.q[i] = mine[i]; s_aio.q[i].n = 0; mine[i] = t;
        }
        vk_aio_unlock();
        for (int i = 0; i < VK_AIO_SINKS; i++)
            if (mine[i].n || (flush && i == VK_AIO_PL)) { vk_aio_put(i, mine[i].buf, mine[i].n, flush); mine[i].n = 0; }
        if (s_aio.poll) s_aio.poll();
        if (quit) break;
    }
    for (int i = 0; i < VK_AIO_SINKS; i++) free(mine[i].buf);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}
/* at exit (and from the play log's own exit hook): everything queued is written */
static void vk_aio_stop(void)
{
    if (s_aio.on != 1) return;
    vk_aio_lock();
    s_aio.on = 2;                         /* writers from now on write directly */
    s_aio.quit = 1;
    vk_aio_signal();
    vk_aio_unlock();
#ifdef _WIN32
    WaitForSingleObject(s_aio.th, 5000);  /* a disk stuck longer than that: give up waiting */
#else
    pthread_join(s_aio.th, NULL);
#endif
    vk_aio_lock();
    for (int i = 0; i < VK_AIO_SINKS; i++)
        if (s_aio.q[i].n) { vk_aio_put(i, s_aio.q[i].buf, s_aio.q[i].n, 1); s_aio.q[i].n = 0; }
    vk_aio_unlock();
    if (s_aio.f[VK_AIO_PL]) fflush(s_aio.f[VK_AIO_PL]);
    if (s_aio.dropped) fprintf(stderr, "[RSX vulkan] log writer: %llu bytes dropped (the disk was too slow)\n",
                               s_aio.dropped);
}
static int vk_aio_start(void)
{
    static volatile int starting;
    int on = __atomic_load_n(&s_aio.on, __ATOMIC_ACQUIRE);
    if (on) return on == 1;
    if (__atomic_exchange_n(&starting, 1, __ATOMIC_ACQ_REL)) {   /* another thread starts it */
#ifdef _WIN32
        while (!(on = __atomic_load_n(&s_aio.on, __ATOMIC_ACQUIRE))) SwitchToThread();
#else
        while (!(on = __atomic_load_n(&s_aio.on, __ATOMIC_ACQUIRE))) sched_yield();
#endif
        return on == 1;
    }
    const char* e = getenv("PS3RECOMP_LOG_ASYNC");
    if (e && e[0] == '0') { __atomic_store_n(&s_aio.on, -1, __ATOMIC_RELEASE); return 0; }
    s_aio.f[VK_AIO_ERR] = stderr;
#ifdef _WIN32
    InitializeSRWLock(&s_aio.lock);
    InitializeConditionVariable(&s_aio.cv);
    s_aio.th = CreateThread(NULL, 0, vk_aio_main, NULL, 0, NULL);
    if (!s_aio.th) { __atomic_store_n(&s_aio.on, -1, __ATOMIC_RELEASE); return 0; }
    SetThreadPriority(s_aio.th, THREAD_PRIORITY_BELOW_NORMAL);
#else
    pthread_mutex_init(&s_aio.lock, NULL);
    pthread_cond_init(&s_aio.cv, NULL);
    if (pthread_create(&s_aio.th, NULL, vk_aio_main, NULL) != 0) { __atomic_store_n(&s_aio.on, -1, __ATOMIC_RELEASE); return 0; }
#endif
    atexit(vk_aio_stop);
    __atomic_store_n(&s_aio.on, 1, __ATOMIC_RELEASE);
    return 1;
}
/* Append `n` bytes for `sink`; wake = write them now (else at the next wake,
 * <= 50 ms with screenshots on, or the next line that wakes). Thread-safe. */
static void vk_aio_write(int sink, const char* s, size_t n, int wake)
{
    if (!n && !wake) return;
    if (!s_aio.on) vk_aio_start();
    if (s_aio.on == 1) {
        vk_aio_lock();
        if (s_aio.on == 1) {
            vk_aio_q* q = &s_aio.q[sink];
            if (q->n + n > (8u << 20)) { s_aio.dropped += n; n = 0; }
            if (n && q->n + n > q->cap) {
                size_t c = q->cap ? q->cap : 65536u;
                while (c < q->n + n) c *= 2u;
                char* b = (char*)realloc(q->buf, c);
                if (b) { q->buf = b; q->cap = c; } else { s_aio.dropped += n; n = 0; }
            }
            if (n) { memcpy(q->buf + q->n, s, n); q->n += n; }
            if (wake) { if (sink == VK_AIO_PL) s_aio.flush_req = 1; vk_aio_signal(); }
            vk_aio_unlock();
            return;
        }
        vk_aio_unlock();
    }
    vk_aio_put(sink, s, n, wake);         /* off, or stopped: as before */
}
static void vk_aio_printf(int sink, const char* fmt, ...)
{
    char line[1024];
    va_list ap; va_start(ap, fmt);
    int k = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (k < 0) return;
    if (k >= (int)sizeof line) k = (int)sizeof line - 1;
    vk_aio_write(sink, line, (size_t)k, 1);
}
static void vk_aio_log_hook(const char* line, unsigned n) { vk_aio_write(VK_AIO_ERR, line, n, 1); }
static unsigned long long vk_aio_take_max(void)
{
    const unsigned long long m = s_aio.max_ns;
    s_aio.max_ns = 0;
    return m;
}

/* ---------------------------------------------------------------------------
 * Backend state
 * -------------------------------------------------------------------------*/
typedef struct vk_vertex {
    float pos[4];
    float col[4];
    float uv[2];
} vk_vertex;

typedef struct vk_buffer {
    VkBuffer       buf;
    VkDeviceMemory mem;
    void*          ptr;
    VkDeviceSize   size;
    int            coherent;
    u32            r5ref;   /* (r8) R5: a kept descriptor set names this buffer (vk_destroy_buffer: s_vkill) */
} vk_buffer;

typedef struct vk_image {
    VkImage        img;
    VkDeviceMemory mem;
    VkImageView    view;
    /* how vk_create_image_levels made it: the recycle pool's key (w == 0: an
     * image made elsewhere, never pooled) */
    VkFormat           fmt;
    u32                w, h, levels;
    VkImageUsageFlags  usage;
    VkImageAspectFlags aspect;
    u32                sub;     /* non-zero: `mem` is a texture block, this its slot (vk_ts_alloc) */
    u32                r5ser;   /* (r8) R5: this image's serial for the kept descriptor sets' keys (0: none given
                                 * yet). It travels with the image (the dead lists, the recycle pool: the same view)
                                 * and goes when the struct is cleared, which every path that lets go of a view does */
    u32                tkey;    /* (#171) an engine texture: faces | 0x100 (the texture pool's key with fmt/w/h/levels) */
    u32                tremap, trfmt, tkb;   /* its view's remap and RSX format, its memory in KB */
} vk_image;

#define VK_SAMPLER_CACHE 32
#define VK_PIPELINE_SLOTS (2 * 2 * 8)   /* ztest x zwrite x compare op */

typedef struct vk_state {
    void*            lib;
    VkInstance       instance;
    u32              inst_api;    /* the instance's apiVersion (1.2 when the loader has it, else 1.0) */
    u32              api;         /* what the device may use: min(inst_api, the device's own version) */
    VkPhysicalDevice phys;
    VkDevice         device;
    VkQueue          queue;
    u32              queue_family;
    VkPhysicalDeviceMemoryProperties memprops;

    u32              width, height;
    vk_image         color;           /* R8G8B8A8_UNORM                 */
    vk_image         depth;           /* D32_SFLOAT or fallback         */
    VkFormat         depth_format;

    VkRenderPass     render_pass;
    VkFramebuffer    framebuffer;
    VkShaderModule   vs, fs;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet  desc_set;
    VkPipelineLayout pipe_layout;
    VkPipeline       pipelines[VK_PIPELINE_SLOTS];
    VkSampler        sampler;

    vk_image         dummy;           /* 1x1 magenta: "nothing bound"    */
    vk_image         tex[RSX_MAX_TEXTURES];   /* decoded guest textures  */
    int              tex_ready[RSX_MAX_TEXTURES];
    /* Guest path only: each unit's sampler, built from its wrap, filter and
     * LOD registers (the fallback path keeps `sampler`, the null backend's
     * nearest + repeat). Cached by register value; VK_NULL_HANDLE = use
     * `sampler`. */
    VkSampler        tex_sampler[RSX_MAX_TEXTURES];
    struct { u64 key; VkSampler s; } samp_cache[VK_SAMPLER_CACHE];
    u32              samp_count;

    vk_buffer        vertices;        /* expanded triangle list          */
    vk_vertex*       cpu_verts;
    size_t           cpu_cap, cpu_count;

    vk_buffer        readback;
    VkCommandPool    pool;
    VkCommandBuffer  cmd;
    VkFence          fence;

    /* Optional window (PS3RECOMP_VK_WINDOW=1). Rendering stays offscreen
     * either way -- readback and the tests are unchanged -- and a present
     * additionally blits the frame into the window's swapchain. */
    int              eng_active;      /* the register-file engine drives us */
    int              bc_ok;           /* textureCompressionBC enabled       */
    int              windowed;
    SDL_Window*      window;
    const char*      inst_exts[16];
    u32              inst_ext_count;
    VkSurfaceKHR     surface;
    VkSwapchainKHR   swapchain;
    VkExtent2D       sc_extent;
    u32              sc_count;
    VkImage          sc_images[8];
    VkSemaphore      sc_done[8];      /* per image: the present waits on it */
    VkSemaphore      sem_acquire;
    double           hold_seconds;

    const rsx_state* state;           /* live RSX state, for draws       */
    u32              clear_argb;
    u32              last_center;
    u32              presented;
    const char*      dump_path;
} vk_state;

static vk_state s_vk;
/* ---- [res] internal resolution (PS3RECOMP_RENDER_SCALE) ---------------------
 * The draw engine's screen targets drawn s times the guest's size: 1 = 720p
 * (off, the old path exactly), 1.5 = 1080p, 2 = 1440p, 3 = 4K (quarter steps,
 * read once at the engine's init; vk_postfx.c parses the setting). Mirrors the
 * Metal backend's PS3_RES_SCALE (rsx_metal_backend.m res_px / s_res_scaled):
 *   - every engine object keeps the guest's size (gw, gh) and its image size
 *     (w, h); a colour or depth target is scaled when it fits the guest's
 *     display (w <= 1280, h <= 720): the screen-space chain. Anything larger --
 *     the sun-shadow cascades (1024x1024 in a 1280x1024 zeta) -- stays at its
 *     own size, and so does every guest texture;
 *   - copies, views, depth snapshots and decodes inherit the source's scale;
 *     viewports and scissors of a draw into a scaled target are scaled with
 *     Metal's edge rounding; fragment programs divide WPOS back
 *     (rsx_fp_set_wpos_scale_xy); the GPU light and SSAO passes run on the
 *     scaled images (SSAO: the game's half-res passes read the scaled depth
 *     and normals under each of their pixels, the upsample writes the scaled
 *     size, Metal's ssao_up4s_fs);
 *   - readbacks point-sample the scaled image down to the guest's pixels;
 *   - the present blits into a display image of the scaled size (s_res.disp),
 *     which vk_postfx.c takes as the frame (AA, sharpening, then FSR up or its
 *     area downsample to the window).
 * Fragment programs that read their own target (the engine's framebuffer
 * fetch, on whenever the targets are scaled) read a copy of it at their own
 * pixel (vk_res_fbf_rewrite): this backend has no input attachments. */
static struct {
    int       on;              /* the engine's screen targets are scaled         */
    u32       q;               /* the scale in twelfths (12 = 1x; [up] 6 .. 48)  */
    float     s;               /* q / 12                                         */
    u32       gw, gh;          /* the guest's display (what fits is scaled)      */
    vk_image  disp;            /* the display image at the scaled size           */
    vk_buffer readback;        /* ... and its CPU copy (PS3RECOMP_VK_DUMP)       */
    u32       dw, dh;
    u32       warned;
    /* [wide] x has its own scale xn / xd (sx as a float): q / 4 like y, or
     * with PS3RECOMP_ASPECT q * (the title's camera width) / (4 * gw) */
    u32       xn, xd;
    float     sx;
} s_res = { .q = 12u, .s = 1.0f, .xn = 12u, .xd = 12u, .sx = 1.0f };
/* Metal's floorf(v * s + 0.5), exact in twelfths (quarter steps before [up]:
 * the same numbers at 1x, 1.5x, 2x, 3x): a height or a y */
static u32 vk_res_px(u32 v) { return s_res.on ? (v * s_res.q + 6u) / 12u : v; }
/* [wide] a width or an x: floor(v * xn / xd + 0.5); (v * q + 6) / 12, as
 * vk_res_px, while the picture is 16:9 (xn = q, xd = 12) */
static u32 vk_res_px_x(u32 v) { return s_res.on ? (u32)(((u64)v * s_res.xn + s_res.xd / 2u) / s_res.xd) : v; }
static int vk_res_fits(u32 w, u32 h) { return s_res.on && w <= s_res.gw && h <= s_res.gh; }
/* the image the present reads (and the frame dump): the scaled one when on */
static vk_image* vk_disp_img(void) { return s_res.disp.img ? &s_res.disp : &s_vk.color; }
static u32 vk_disp_w(void) { return s_res.disp.img ? s_res.dw : s_vk.width; }
static u32 vk_disp_h(void) { return s_res.disp.img ? s_res.dh : s_vk.height; }
static vk_buffer* vk_disp_readback(void) { return s_res.disp.img ? &s_res.readback : &s_vk.readback; }
/* [up] PS3RECOMP_UPSCALE_MODE (vk_upscale.inc has the rest): the guest's
 * display buffers get twins of the window's 16:9 size (an engine object's
 * `scaled` = 2) for the HUD; the rest of the screen chain at s_res's size. */
static struct {
    int      on;               /* this session splits at the composite           */
    u32      w, h;             /* the display buffers' images                    */
    float    kx, ky;           /* w / gw, h / gh                                 */
    u32      pending;          /* the display buffer a composite drew into, 0 none */
    u32      src, hi;          /* a display buffer after its composite and its twin */
    struct { u32 src, hi; } tw[4];   /* the window-size twins, per display buffer */
    u32      tw_next;
    vk_image lo;               /* one fixed copy of the buffer: the post chain's source (its sets name one view) */
    u32      cdepth;           /* the depth bound at that composite              */
    u32      ptex;             /* the particle layer the composite blends in (a texture handle), 0 none */
    vk_image dh;               /* the depth for draws after it (w x h)           */
    u32      dsrc;             /* ... a copy of this depth target                */
    int      dh_ok, dblit;     /* dh holds this frame's copy; the format blits   */
    int      hudz;             /* (#158) no blit: dh copied (same size) or cleared, not the scratch */
    u32      n_comp, n_fin, n_fx, n_wpos, n_dclr;
} s_up;
static u32 vk_up_px(u32 v)   { return (u32)(((u64)v * s_up.h + s_res.gh / 2u) / s_res.gh); }
static u32 vk_up_px_x(u32 v) { return (u32)(((u64)v * s_up.w + s_res.gw / 2u) / s_res.gw); }
static u32 vk_up_init_scale(u32 q);     /* vk_upscale.inc */
static void vk_up_init_done(void);
static void vk_up_forget(u32 handle);
/* [live] vk_upscale_live.inc: the three Graphics settings changed while the game runs */
static int s_up_reset;                  /* FSR 2 / DLSS drop their history at their next run */
static int s_fg_reset = 1;              /* (fg2) frame generation drops its history at its next prepare (its own flag: s_up_reset
                                         * is cleared only by a temporal upscaler's run, so without one it stayed set) */
static int s_ub_init;                   /* 0: the texture mip bias for the temporal upscaler is found again */
static int s_live_on;                   /* the live appliers are registered (the draw engine path) */
/* PS3RECOMP_RES_LIVE=0: the three read at start only, as before (test switch); asked before vk_eng_init too */
static int vk_live_wanted(void) { const char* e = getenv("PS3RECOMP_RES_LIVE"); return !(e && *e == '0'); }
static int vk_live_jitter_on(void);
static void vk_live_test(void);         /* PS3RECOMP_LIVE_TEST: the menu's change, where the menu makes it */
static void vk_live_init(void);
/* ---- [res] end ---- */

/* ---- [wide] PS3RECOMP_ASPECT: a wider (or narrower) picture, hor+ ---------
 * docs/WIDESCREEN.md has the whole design. The title widens its cameras (the
 * port's game_patches.cpp: the camera's aspect, so its projection AND its
 * culling frustum, and the SPU Edge job's view-projection that comes from
 * them) and says what they see through ps3_aspect_game_set, e.g. 1680 x 720
 * at 21:9. The guest still draws 1280x720: its clip space now holds the
 * wider view. Here every screen target is made that much wider than the
 * guest's (anamorphic: [res]'s scaling with x apart, s_res.xn / xd), so the
 * pixels come out square; the title's HUD keeps 16:9 in the middle (the draw
 * engine flags its draws, PS3_ASPECT_HUD_AFTER, set_hud), a frame of overlay
 * alone (menu, movie, loading screen) gets black bars beside its 16:9, and
 * the present fits the wide frame into the window by its own shape.
 * Read at start; off (16:9) = none of this runs: set_hud is not installed,
 * x scales as y, the present fills the window as before. */
static struct {
    int      on;               /* anamorphic targets this session                */
    u32      cw;               /* the title's camera width at the guest's height */
    int      pin;              /* the draws being recorded are the HUD (set_hud 1) */
    int      bars;             /* the frame is overlay alone (set_hud 3; 4 clears) */
    vk_image black;            /* 8x8 of zeros: the bars are blits of it        */
} s_wide;
/* The 16:9 rectangle of a scaled target t: its guest gw x gh at ONE scale --
 * y's when the picture is wider than 16:9 (1: centred across), x's when it is
 * narrower (2: centred top to bottom) -- so the HUD keeps its shape.
 * (ui1) twin = 1: a display buffer's twin or the display image of a split
 * session ([up] `scaled` 2, PS3RECOMP_UP_WIDE_SPLIT): s_up's scales. */
static int vk_wide_pin_rect_t(int twin, u32 gw, u32 gh, u32 w, u32 h, u32* ox, u32* oy)
{
    if (twin ? s_up.kx >= s_up.ky : s_res.sx >= s_res.s) {
        const u32 pw = twin ? vk_up_px(gw) : vk_res_px(gw);
        *ox = w > pw ? (w - pw) / 2u : 0u; *oy = 0u;
        return 1;
    }
    const u32 ph = twin ? vk_up_px_x(gh) : vk_res_px_x(gh);
    *ox = 0u; *oy = h > ph ? (h - ph) / 2u : 0u;
    return 2;
}
/* Where a w x h frame goes in an sw x sh window: its own shape, centred. 0 =
 * the whole window (16:9 picture, or the same shape within a pixel). */
static int vk_wide_fit(u32 w, u32 h, u32 sw, u32 sh, VkOffset3D* o0, VkOffset3D* o1)
{
    o0->x = 0; o0->y = 0; o0->z = 0;
    o1->x = (int32_t)sw; o1->y = (int32_t)sh; o1->z = 1;
    /* (GitHub #35) also at 16:9: a window or screen of another shape (3440x1440 fullscreen) gets bars, not a
     * stretched picture; no [wide] state is needed, only the frame's and the window's own shapes */
    if (!w || !h || !sw || !sh) return 0;
    u32 fw = sw, fh = sh;
    const u64 a = (u64)w * sh, b = (u64)sw * h;     /* a > b: the frame is the wider */
    if (a > b) fh = (u32)(((u64)sw * h + w / 2u) / w);
    else if (a < b) fw = (u32)(((u64)sh * w + h / 2u) / h);
    if (fw > sw) fw = sw;
    if (fh > sh) fh = sh;
    if (fw + 1u >= sw && fh + 1u >= sh) return 0;
    o0->x = (int32_t)((sw - fw) / 2u); o0->y = (int32_t)((sh - fh) / 2u);
    o1->x = o0->x + (int32_t)fw; o1->y = o0->y + (int32_t)fh;
    return 1;
}
/* The window's bars: the swapchain image (TRANSFER_DST_OPTIMAL) cleared to
 * black before the frame's blit into the fitted rectangle. */
static void vk_wide_window_black(VkCommandBuffer cmd, VkImage img)
{
    const VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    const VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
    const VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                 .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                 .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT };
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
}
/* ---- [wide] end (the rest is marked [wide] where it is used) ---- */
static int s_vk_indep_blend;   /* device has independentBlend (per-attachment state) */
static int s_vk_depth_clamp_ok; /* device has depthClamp (ZMIN_MAX_CONTROL clamp, not clip) */
/* (M3, 2026-11-29) NV4097 depth bounds (0x0380..0x0388) as Vulkan's own depth-bounds test: both compare the depth
 * ALREADY STORED at the pixel. s_vk_dbounds_ok = the device has the feature (PS3_PC_DEPTH_BOUNDS=0: not used; the
 * engine then emulates it in the fragment program as before); the bounds are dynamic state, set by the engine before
 * each draw (set_depth_bounds) and recorded after a pipeline with the test is bound. */
static int s_vk_dbounds_ok; static float s_vk_db[2] = { 0.0f, 1.0f };
/* DEPTH, or DEPTH|STENCIL when the depth format carries the RSX's 8 stencil
 * bits (D32_SFLOAT_S8_UINT): barriers, clears and attachment views of a depth
 * image name every aspect it has; copies out of it name DEPTH alone. */
static VkImageAspectFlags s_vk_ds_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
#define VK_DS_ASPECT s_vk_ds_aspect

/* ---- batched recording (PS3RECOMP_VK_BATCH, default on) --------------------
 * The backend was written with every operation submitted and waited on, so a
 * draw cost a full CPU -> GPU -> CPU round trip: the inFAMOUS 2 title spent
 * ~265 ms of every ~340 ms frame inside RSX drains, most of it blocked on
 * fences, at 2.8 fps. Batched, the engine's draws and clears are recorded into
 * the one open command buffer and the batch is submitted only where something
 * needs it done: a present, a readback or snapshot (anything that already
 * calls vk_submit_and_wait), the engine's own submit_and_wait hook, a resource
 * about to be destroyed, or an arena running out. What a recorded draw reads
 * from host memory -- vertices, indices, the constant file -- is copied into
 * per-batch linear arenas, and each draw gets its own descriptor set from a
 * pool reset at every flush, so nothing a pending draw uses is overwritten.
 * PS3RECOMP_VK_BATCH=0 restores the synchronous path (A/B). */
#define VK_BATCH_SETS 16384u   /* per-draw sets a frame can hold before a mid-frame flush: the Empire City wide shots draw 5-8k (4096 cost a submit-and-wait each such frame) */
#define VK_BATCH_DEAD_FB 256u
/* (perf) Released images waiting for their batch: 256 -> 1024. Past the limit
 * every further release flushed the batch and waited for the GPU, and a frame
 * that brings in hundreds of textures evicts as many. PS3RECOMP_VK_DEAD_IMG=<n>
 * (16..1024) runs with fewer (256 = the old size). */
#define VK_BATCH_DEAD_IMG 1024u
#define VK_DEAD_AR 12u
typedef struct { vk_buffer b[VK_DEAD_AR]; u32 n; } vk_dead_arenas;
static struct {
    int          on;                     /* -1 unread, 0 off, 1 on            */
    int          recording;              /* s_vk.cmd holds batched work       */
    u32          draws;                  /* engine draws in the open batch    */
    vk_buffer    varena, iarena, uarena; /* vertex / index / uniform arenas   */
    vk_buffer    sarena;                 /* transfer staging (uploads, depth copies) */
    vk_buffer    garena;                 /* GPU-local bounce for image -> buffer -> image copies */
    VkDeviceSize vcur, icur, ucur, ualign, scur, gcur;
    VkFramebuffer dead_fb[VK_BATCH_DEAD_FB]; /* destroyed once the batch is done */
    u32          n_dead_fb;
    vk_image     dead_img[VK_BATCH_DEAD_IMG]; /* likewise images (and their views) */
    u32          n_dead_img;
    u32*         dead_vb;                /* likewise persistent vertex/index buffers (handles) */
    u32          n_dead_vb, cap_dead_vb;
    vk_dead_arenas dead_ar;              /* (render spoons 2) arenas replaced mid-frame, freed when the batch completes */
    int          zrgba_pending;          /* depth-as-RGBA8 passes recorded (their set ring's next slot) */
    int          light_pending;          /* the GPU light pass is recorded     */
    int          ssao_pending;           /* the GPU SSAO passes are recorded   */
    /* The engine render pass left open after a draw, so the next draw into the
     * same framebuffer continues it instead of paying a pass and barriers. */
    int          rp_open;
    VkFramebuffer rp_fb;
    VkRenderPass rp_rp;
    u32          rp_w, rp_h;             /* its render area (GPU timestamp labels) */
    u32          rp_rt[RSX_BE_MAX_COLOR_TARGETS], rp_nrt, rp_depth;
    unsigned long long merged;           /* draws that continued an open pass */
    VkDescriptorPool dpool;              /* per-draw descriptor sets          */
    u32          dsets;
    u8*          shadow;                 /* CPU copy of the constant file     */
    size_t       shadow_size;
    unsigned long long flushes, flushed_draws, max_draws;
} s_batch = { .on = -1 };

/* ---- frames in flight (PS3RECOMP_VK_FIF, default 2; 1 = the old behaviour) ---------
 * The windowed present used to submit the frame's batch and WAIT for it: the RSX
 * thread sat idle while the GPU drew, and the GPU idle while the next frame was
 * recorded -- a gameplay frame was ~8 ms of recording plus ~10 ms of waiting, in
 * series (inFAMOUS 2, 2026-11-07: the main thread then waited on the RSX thread).
 * With two slots the present submits slot A and returns; slot B (whose previous
 * frame is waited for, normally long done) records the next frame while the GPU
 * draws A. Everything the host writes for a batch, or that a recorded command
 * refers to by handle and the batch may free, is per slot: the command buffer and
 * fence, the swapchain acquire semaphore, the vertex/index/uniform/staging/bounce
 * arenas, the per-draw descriptor pool, the dead-object lists, the passes' UBOs and
 * descriptor sets (vk_lp_swap), the GPU-timestamp pool. The active slot's live in
 * s_vk/s_batch/s_lp as before -- no other code changed -- and the other slot's are
 * parked in s_fif_bs / s_lp_park. GPU-side order between frames is the queue's:
 * every pass starts with a barrier whose first scope is everything submitted before.
 * An object freed while the other slot may still use it joins the ACTIVE slot's
 * dead list, freed only after that slot's next submission completes -- which, the
 * queue being in order, is after the other slot's.
 *
 * (rx1) PS3RECOMP_VK_FRAMES=<2|3> (read once; default 3; 2 = the two slots above, exactly):
 * 3 = a third slot (Deck preset 800p under auto: +3.4 % fps, input -> picture +0.7 ms on the mean; NOTES.md step 8). The slots are used in turn (vk_fif_next); the present parks
 * the active one and makes the NEXT active, waiting for that slot's previous
 * frame -- with three, frame N-2 instead of N-1, so the RSX thread records N+1
 * while N-1 and N are still on the GPU. "The other slot" becomes "every other
 * slot": vk_fif_busy / vk_fif_wait_other look at each (newest first), the
 * async present waits for the present N-1 back to be submitted, the worker finds
 * a command buffer's slot by looking (vk_fif_slot_of), and the per-slot objects
 * (arenas, sets, Edge's arena, the passes' UBOs) exist for each slot in use.
 * Nothing the guest reads depends on it (NOTES.md step 8 "0b": labels, the
 * reference, reports and flips are the walker's, at walk time; a write-back
 * waits for the whole queue at its own FIFO point). The cost: one more frame the
 * CPU may run ahead of the GPU when the GPU is behind (latency), a third set of
 * arenas. PS3RECOMP_VK_FIF=1 (no frames in flight) wins over it. */
#define VK_FIF_MAX 3u
static int             s_fif = -1;             /* -1 unread, else 1 (none), 2 or 3 slots */
static u32             s_fif_cur;              /* the active slot */
static VkCommandBuffer s_fif_cmd[VK_FIF_MAX];
static VkFence         s_fif_fence[VK_FIF_MAX];
static VkSemaphore     s_fif_acq[VK_FIF_MAX];
static int             s_fif_pending[VK_FIF_MAX];  /* a submission on the fence nobody waited for */
/* (midsub) PS3RECOMP_VK_MIDSUBMIT (vk_ms_split): the slot's chunk buffers -- the frame's earlier parts, submitted
 * without a fence while it is still recorded; the slot's fence (the frame's last submit) covers them (queue order).
 * s_ms_n: chunks of the slot's open frame submitted, reset only once the slot's work is known complete. */
#define VK_MS_MAX 8u
static VkCommandBuffer s_ms_cb[VK_FIF_MAX][VK_MS_MAX];
static u32             s_ms_n[VK_FIF_MAX];
static u32             s_ms_mark;              /* s_batch.draws at the last split */
static unsigned long long s_ms_chunks, s_ms_frames;
static struct {
    vk_buffer        varena, iarena, uarena, sarena, garena;
    VkDescriptorPool dpool;
    u32              dsets;
    VkFramebuffer    dead_fb[VK_BATCH_DEAD_FB];
    u32              n_dead_fb;
    vk_image         dead_img[VK_BATCH_DEAD_IMG];
    u32              n_dead_img;
    u32*             dead_vb;
    u32              n_dead_vb, cap_dead_vb;
    vk_dead_arenas   dead_ar;               /* (render spoons 2) */
} s_fif_bs[VK_FIF_MAX];                         /* a parked slot's batch resources */
static void vk_fs_init(void);
static int vk_fif_on(void)
{
    if (s_fif < 0) {
        const char* e = getenv("PS3RECOMP_VK_FIF");
        const char* f = getenv("PS3RECOMP_VK_FRAMES");   /* (rx1) */
        s_fif = (e && e[0] == '1') ? 1 : (f && f[0] == '2' && !f[1]) ? 2 : 3;   /* (rx1) default 3 (measured: step 8) */
        fprintf(stderr, "[RSX vulkan] frames in flight: %d (PS3RECOMP_VK_FRAMES=2|3; PS3RECOMP_VK_FIF=1 = none)\n", s_fif);
        vk_fs_init();
    }
    return s_fif > 1;
}
/* (rx1) the slots that exist: 2 with frames in flight off too (as before), else the count */
static u32 vk_fif_nslots(void) { (void)vk_fif_on(); return s_fif > 2 ? (u32)s_fif : 2u; }
/* (rx1) the slot after / before s, in turn (two slots: s ^ 1 both ways) */
static inline u32 vk_fif_next(u32 s) { return s + 1u < (u32)s_fif ? s + 1u : 0u; }
static inline u32 vk_fif_prev(u32 s) { return s ? s - 1u : (u32)s_fif - 1u; }
/* (rx1) which slot's frame command buffer cb is (0 when none: frames in flight off) */
static u32 vk_fif_slot_of(VkCommandBuffer cb)
{
    if (!vk_fif_on()) return 0u;
    for (u32 k = 1; k < (u32)s_fif; k++) if (cb == s_fif_cmd[k]) return k;
    return 0u;
}
/* another slot's frame may still be on the GPU */
static int vk_fif_busy(void)
{
    if (s_fif <= 1) return 0;
    for (u32 o = vk_fif_prev(s_fif_cur); o != s_fif_cur; o = vk_fif_prev(o)) {   /* newest first */
        if (!s_fif_pending[o]) continue;
#ifndef VK_TQ_NO_ASYNC_PRESENT
        /* PS3RECOMP_VK_PRESENT_ASYNC: its submit may still be in the ring */
        if (__atomic_load_n(&s_tq_pres_done, __ATOMIC_ACQUIRE) < s_tq_pres_sent) return 1;
#endif
        if (pvkGetFenceStatus(s_vk.device, s_fif_fence[o]) != VK_SUCCESS) return 1;
    }
    return 0;
}
/* Hitch attribution (PS3RECOMP_PLAYLOG): the submit-and-waits in the middle of
 * a frame (a batch flush, a readback) and the waits for the other frame in
 * flight, since the last present; the source line of the longest flush. */
static struct { unsigned long long flush_n, flush_ns, flush_max, fif_ns; int flush_line; } s_ha;
/* wait for the other slots' frames (their cleanup stays for their turn) */
static void vk_fif_wait_other(void)
{
    if (s_fif <= 1) return;
    int any = 0;
    for (u32 o = vk_fif_next(s_fif_cur); o != s_fif_cur; o = vk_fif_next(o)) any |= s_fif_pending[o];
#ifndef VK_TQ_NO_ASYNC_PRESENT
    if (any) vk_tq_present_wait(s_tq_pres_sent);   /* submitted before it is waited for */
#endif
    if (!any) return;
    for (u32 o = vk_fif_prev(s_fif_cur); o != s_fif_cur; o = vk_fif_prev(o)) {   /* newest first: the rest are done then */
        if (!s_fif_pending[o]) continue;
        const uint64_t t0 = ps3_ft_now();
        pvkWaitForFences(s_vk.device, 1, &s_fif_fence[o], VK_TRUE, UINT64_MAX);
        s_ha.fif_ns += ps3_ft_now() - t0;
    }
}

/* (rx1) PS3RECOMP_VK_FIF_STATS=1 (bench only; read once with the slot count, unset = one cached flag tested at
 * the present and the slot swap): what the frames in flight do.
 *  - At each frame's submission: how many earlier frames are still on the GPU (0 .. slots - 1: "queued ahead").
 *  - A watcher thread waits for each submitted frame's fence in order: submit -> GPU done, as a PS3_FTRACE span of
 *    kind 14 (PS3_FT_GPU_EXEC: who = slot, a = queued ahead, b = 1; t0 = the submission, t1 = the fence seen
 *    signalled), so the timeline pairs it with the guest's flip request (kind 9) and the flip reached (kind 8).
 *  - At each slot swap: was the newest other frame (N-1) still on the GPU -- a two-slot pipeline would have
 *    waited for it here -- and did the swap wait (for N-1 with two slots, N-2 with three).
 * Every 5 s one "[fif]" line on stderr. A slot's fence is reset only after the watcher has seen its last
 * submission done (vk_fs_sync, at the slot's swap). Linux only (the bench). */
#ifndef _WIN32
#define VK_FS_Q 16u
static struct {
    int on;
    pthread_mutex_t mu; pthread_cond_t cv; pthread_t th;
    struct { VkFence f; u64 t; u64 seq; u32 slot, ahead; } q[VK_FS_Q];
    u64 head, tail;                            /* under mu: entries [head, tail) */
    volatile u64 done_seq;                     /* the watcher: entries up to this seq seen done */
    u64 next_seq, slot_seq[VK_FIF_MAX];
    /* the 5 s window (producer side: the submitting thread / the RSX thread; the watcher's under mu) */
    u64 ahead[VK_FIF_MAX], subs, sw_n, sw_newest_busy, sw_wait_n, sw_wait_ns;
    double lat_sum; u64 lat_n; u32 nl; float lat[2048];
    u64 t_print;
} s_fs;
static void* vk_fs_main(void* arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&s_fs.mu);
        while (s_fs.head == s_fs.tail) pthread_cond_wait(&s_fs.cv, &s_fs.mu);
        const u32 i = (u32)(s_fs.head % VK_FS_Q);
        const VkFence f = s_fs.q[i].f; const u64 t = s_fs.q[i].t, seq = s_fs.q[i].seq;
        const u32 slot = s_fs.q[i].slot, ahead = s_fs.q[i].ahead;
        pthread_mutex_unlock(&s_fs.mu);
        pvkWaitForFences(s_vk.device, 1, &f, VK_TRUE, 2000000000ull);
        const u64 t1 = ps3_ft_now();
        if (PS3_FT_ON()) ps3_ft_span(PS3_FT_GPU_EXEC, slot, ahead, 1u, t, t1);
        pthread_mutex_lock(&s_fs.mu);
        s_fs.head++;
        s_fs.lat_sum += (double)(t1 - t); s_fs.lat_n++;
        if (s_fs.nl < 2048u) s_fs.lat[s_fs.nl++] = (float)((double)(t1 - t) / 1e6);
        __atomic_store_n(&s_fs.done_seq, seq, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&s_fs.cv);
        pthread_mutex_unlock(&s_fs.mu);
    }
    return NULL;
}
static void vk_fs_init(void)
{
    const char* e = getenv("PS3RECOMP_VK_FIF_STATS");
    s_fs.on = e && *e && *e != '0' && s_fif > 1;
    if (!s_fs.on) return;
    pthread_mutex_init(&s_fs.mu, NULL); pthread_cond_init(&s_fs.cv, NULL);
    if (pthread_create(&s_fs.th, NULL, vk_fs_main, NULL)) { s_fs.on = 0; return; }
    fprintf(stderr, "[fif] PS3RECOMP_VK_FIF_STATS: queued frames, submit -> GPU done (ftrace kind 14), slot swaps\n");
}
/* a frame's command buffer was submitted with fence f (slot): queue it for the watcher */
static void vk_fs_submitted(VkFence f, u32 slot)
{
    const u64 t = ps3_ft_now();
    u32 ahead = 0;
    for (u32 o = vk_fif_next(slot); o != slot; o = vk_fif_next(o))
        if (s_fif_pending[o] && pvkGetFenceStatus(s_vk.device, s_fif_fence[o]) != VK_SUCCESS) ahead++;
    pthread_mutex_lock(&s_fs.mu);
    while (s_fs.tail - s_fs.head >= VK_FS_Q) pthread_cond_wait(&s_fs.cv, &s_fs.mu);
    const u32 i = (u32)(s_fs.tail % VK_FS_Q);
    s_fs.q[i].f = f; s_fs.q[i].t = t; s_fs.q[i].seq = ++s_fs.next_seq; s_fs.q[i].slot = slot; s_fs.q[i].ahead = ahead;
    s_fs.slot_seq[slot] = s_fs.next_seq;
    s_fs.tail++;
    s_fs.ahead[ahead < VK_FIF_MAX ? ahead : VK_FIF_MAX - 1u]++; s_fs.subs++;
    pthread_cond_broadcast(&s_fs.cv);
    pthread_mutex_unlock(&s_fs.mu);
}
/* the slot swap, before its wait: was the newest other frame still on the GPU */
static void vk_fs_swap(u32 in)
{
    const u32 nw = vk_fif_prev(in);              /* the frame just submitted is in nw; N-1 is the one before it */
    const u32 n1 = vk_fif_prev(nw);
    pthread_mutex_lock(&s_fs.mu);
    s_fs.sw_n++;
    if (n1 != nw && s_fif_pending[n1] && pvkGetFenceStatus(s_vk.device, s_fif_fence[n1]) != VK_SUCCESS) s_fs.sw_newest_busy++;
    pthread_mutex_unlock(&s_fs.mu);
}
/* after the swap's wait (t = its length, 0 = none): the watcher has seen the slot's last frame done, so its fence
 * may be reset; and the 5 s line */
static void vk_fs_sync(u32 in, u64 wait_ns, int waited)
{
    pthread_mutex_lock(&s_fs.mu);
    while (__atomic_load_n(&s_fs.done_seq, __ATOMIC_ACQUIRE) < s_fs.slot_seq[in] && s_fs.head != s_fs.tail)
        pthread_cond_wait(&s_fs.cv, &s_fs.mu);
    if (waited) s_fs.sw_wait_ns += wait_ns;
    if (waited && wait_ns >= 50000u) s_fs.sw_wait_n++;   /* a real wait: >= 50 us (the call itself is a few us) */
    const u64 now = ps3_ft_now();
    if (!s_fs.t_print) s_fs.t_print = now;
    if (now - s_fs.t_print >= 5000000000ull && s_fs.subs) {
        float* L = s_fs.lat; const u32 n = s_fs.nl;
        for (u32 a = 1; a < n; a++) { const float v = L[a]; u32 b = a; while (b && L[b - 1] > v) { L[b] = L[b - 1]; b--; } L[b] = v; }
        const double S = (double)s_fs.subs;
        fprintf(stderr, "[fif] %d slots, %llu frames: queued ahead at submit 0 %.1f %% / 1 %.1f %% / 2 %.1f %% (mean %.2f);"
                        " submit -> GPU done %.2f ms (p50 %.2f p90 %.2f p99 %.2f); swaps %llu: N-1 still on the GPU %.1f %%,"
                        " waited >= 50 us %.1f %% (%.3f ms a frame)\n", s_fif, (unsigned long long)s_fs.subs,
                100.0 * s_fs.ahead[0] / S, 100.0 * s_fs.ahead[1] / S, 100.0 * s_fs.ahead[2] / S,
                (s_fs.ahead[1] + 2.0 * s_fs.ahead[2]) / S, s_fs.lat_n ? s_fs.lat_sum / s_fs.lat_n / 1e6 : 0.0,
                n ? L[n / 2] : 0.f, n ? L[n * 9 / 10] : 0.f, n ? L[n * 99 / 100] : 0.f, (unsigned long long)s_fs.sw_n,
                s_fs.sw_n ? 100.0 * s_fs.sw_newest_busy / s_fs.sw_n : 0.0, s_fs.sw_n ? 100.0 * s_fs.sw_wait_n / s_fs.sw_n : 0.0,
                s_fs.sw_n ? s_fs.sw_wait_ns / 1e6 / s_fs.sw_n : 0.0);
        memset(s_fs.ahead, 0, sizeof s_fs.ahead); s_fs.subs = s_fs.sw_n = s_fs.sw_newest_busy = s_fs.sw_wait_n = s_fs.sw_wait_ns = 0;
        s_fs.lat_sum = 0; s_fs.lat_n = 0; s_fs.nl = 0; s_fs.t_print = now;
    }
    pthread_mutex_unlock(&s_fs.mu);
}
#else
static struct { int on; } s_fs;
static void vk_fs_init(void) { s_fs.on = 0; }
static void vk_fs_submitted(VkFence f, u32 slot) { (void)f; (void)slot; }
static void vk_fs_swap(u32 in) { (void)in; }
static void vk_fs_sync(u32 in, u64 wait_ns, int waited) { (void)in; (void)wait_ns; (void)waited; }
#endif

static int vk_batch_on(void)
{
    if (s_batch.on < 0) {
        const char* e = getenv("PS3RECOMP_VK_BATCH");
        s_batch.on = (e && e[0] == '0') ? 0 : 1;
        fprintf(stderr, "[RSX vulkan] draw batching %s (PS3RECOMP_VK_BATCH)\n",
                s_batch.on ? "on" : "off -- every operation waited on");
    }
    return s_batch.on;
}
static void vk_batch_flush_at(int line);
#define vk_batch_flush() vk_batch_flush_at(__LINE__)

#define VK_LOG(...)  fprintf(stderr, "[RSX vulkan] " __VA_ARGS__)
/* (lowend) vk_vram.inc: allocation accounting, the GPU's budget, the [vram] line */
static void vk_vram_install(void);
static void vk_vram_pick_heap(void);
static void vk_vram_frame(void);
#define VK_CHECK(call, what)                                               \
    do { VkResult r_ = (call);                                             \
         if (r_ != VK_SUCCESS) {                                           \
             VK_LOG("%s failed (VkResult %d)\n", (what), (int)r_);         \
             return -1; } } while (0)

/* ---------------------------------------------------------------------------
 * Loading
 * -------------------------------------------------------------------------*/
static int vk_load_library(void)
{
#ifdef _WIN32
    static const char* names[] = { "vulkan-1.dll" };   /* the system Vulkan loader */
#else
    static const char* names[] = { "libvulkan.so.1", "libvulkan.so" };
#endif
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !s_vk.lib; i++)
        s_vk.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (dlopen libvulkan.so.1: %s)\n", dlerror());
        return -1;
    }
    pvkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(s_vk.lib, "vkGetInstanceProcAddr");
    if (!pvkGetInstanceProcAddr) { VK_LOG("libvulkan has no vkGetInstanceProcAddr\n"); return -1; }
#define LOAD_G(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(VK_NULL_HANDLE, #name))) \
        { VK_LOG("missing global function " #name "\n"); return -1; }
    VK_GLOBAL_FNS(LOAD_G)
    return 0;
}

/* PS3RECOMP_VK_AS_VENDOR=0x1002 (test switch, unset = off): the engine reads this vendor ID instead of the GPU's,
 * so every vendor default (AMD's #27 set: depth-read copies, NaN preserve, own-pixel shadow masks, no barrier
 * batching, no framebuffer fetch at 1.0; DLSS only on NVIDIA) runs as on that vendor's card. For checking another
 * vendor's defaults on this GPU; the driver is still this one. */
static PFN_vkGetPhysicalDeviceProperties s_vk_real_gpdp;
static uint32_t s_vk_as_vendor;
static VKAPI_ATTR void VKAPI_CALL vk_gpdp_as_vendor(VkPhysicalDevice pd, VkPhysicalDeviceProperties* p)
{
    s_vk_real_gpdp(pd, p);
    if (p) p->vendorID = s_vk_as_vendor;
}

static int vk_load_instance_functions(void)
{
#define LOAD_I(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(s_vk.instance, #name))) \
        { VK_LOG("missing instance function " #name "\n"); return -1; }
    VK_INSTANCE_FNS(LOAD_I)
    { const char* e = getenv("PS3RECOMP_VK_AS_VENDOR");
      const uint32_t v = e && *e ? (uint32_t)strtoul(e, NULL, 0) : 0u;
      if (v) {
          s_vk_as_vendor = v; s_vk_real_gpdp = pvkGetPhysicalDeviceProperties;
          pvkGetPhysicalDeviceProperties = vk_gpdp_as_vendor;
          VK_LOG("test: the GPU's vendor ID reads as 0x%04X (PS3RECOMP_VK_AS_VENDOR)\n", v);
      } }
    return 0;
}

static int vk_load_wsi_instance_functions(void)
{
    VK_WSI_INSTANCE_FNS(LOAD_I)
    return 0;
}

static void vk_qlk_install_device(void);   /* (fx3) vk_fg_present.inc: the queue lock of frame generation's pacing */
static void vk_qlk_install_wsi(void);
static void vk_fgp_flush(void);
static int vk_fg_seq_size(u32* w, u32* h);   /* (fx3) PS3RECOMP_FG_SEQ's picture size */
static int vk_fgcap_wanted(void);            /* (fg2) vk_fg_present.inc: PS3RECOMP_FG_CAP (the swapchain is read back) */
static void vk_fgcap_fence_done(VkFence fence);
static void vk_fgpw_drain(void);             /* (fg2) PS3RECOMP_FG_PWAIT's waiter done with the swapchain */
static int vk_load_device_functions(void)
{
#define LOAD_D(name) \
    if (!(p##name = (PFN_##name)pvkGetDeviceProcAddr(s_vk.device, #name))) \
        { VK_LOG("missing device function " #name "\n"); return -1; }
    VK_DEVICE_FNS(LOAD_D)
    vk_qlk_install_device();                 /* (fx3) with frame generation's library here: before the recorder saves them */
    vk_vram_install();                       /* (lowend) before the recorder saves vkFreeMemory */
    vk_tq_install();                         /* PS3RECOMP_VK_THREADED=1 */
    return 0;
}

static int vk_load_wsi_device_functions(void)
{
    VK_WSI_DEVICE_FNS(LOAD_D)
    vk_qlk_install_wsi();                    /* (fx3) */
    return 0;
}

/* ---------------------------------------------------------------------------
 * Device selection: PS3RECOMP_VK_DEVICE if set, else the first discrete GPU,
 * else integrated, else anything that is not a CPU rasteriser, else whatever
 * is there (llvmpipe/lavapipe on a GPU-less CI runner).
 * -------------------------------------------------------------------------*/
static int vk_device_rank(VkPhysicalDeviceType t)
{
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return 0;
    default:                                     return 1;
    }
}

static int vk_find_graphics_queue(VkPhysicalDevice pd, u32* family)
{
    u32 n = 0;
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, NULL);
    if (n == 0 || n > 64) return -1;
    VkQueueFamilyProperties props[64];
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, props);
    for (u32 i = 0; i < n; i++) {
        if (!(props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (s_vk.windowed) {           /* the same queue must also present */
            VkBool32 ok = VK_FALSE;
            if (pvkGetPhysicalDeviceSurfaceSupportKHR(pd, i, s_vk.surface, &ok) != VK_SUCCESS || !ok)
                continue;
        }
        *family = i; return 0;
    }
    return -1;
}

static int vk_has_device_extension(VkPhysicalDevice pd, const char* name)
{
    u32 n = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || n == 0) return 0;
    VkExtensionProperties* e = (VkExtensionProperties*)malloc(n * sizeof *e);
    if (!e) return 0;
    int found = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) == VK_SUCCESS)
        for (u32 i = 0; i < n && !found; i++) found = strcmp(e[i].extensionName, name) == 0;
    free(e);
    return found;
}

static int vk_pick_device(void)
{
    u32 n = 0;
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, NULL), "vkEnumeratePhysicalDevices");
    if (n == 0) { VK_LOG("no Vulkan physical devices\n"); return -1; }
    if (n > 16) n = 16;
    VkPhysicalDevice devs[16];
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, devs), "vkEnumeratePhysicalDevices");

    int best = -1, best_rank = -1;
    const char* forced = getenv("PS3RECOMP_VK_DEVICE");
    for (u32 i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(devs[i], &p);
        u32 fam;
        int usable = vk_find_graphics_queue(devs[i], &fam) == 0 &&
                     (!s_vk.windowed ||
                      vk_has_device_extension(devs[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME));
        VK_LOG("device %u: %s (type %d, api %u.%u.%u)%s\n", i, p.deviceName,
               (int)p.deviceType, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
               usable ? "" : (s_vk.windowed ? " -- cannot present to the window"
                                            : " -- no graphics queue"));
        if (!usable) continue;
        if (forced) {
            if ((u32)atoi(forced) == i) { best = (int)i; break; }
            continue;
        }
        int rank = vk_device_rank(p.deviceType);
        if (rank > best_rank) { best = (int)i; best_rank = rank; }
    }
    if (best < 0) {
        if (forced) VK_LOG("PS3RECOMP_VK_DEVICE=%s is not a usable device\n", forced);
        else        VK_LOG("no device with a graphics queue\n");
        return -1;
    }
    s_vk.phys = devs[best];
    vk_find_graphics_queue(s_vk.phys, &s_vk.queue_family);
    pvkGetPhysicalDeviceMemoryProperties(s_vk.phys, &s_vk.memprops);
    vk_vram_pick_heap();                     /* (lowend) */
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    VK_LOG("using device %d: %s\n", best, p.deviceName);
    {   /* GitHub #27: the character shadow masks read their own pixel on AMD by default */
        static int told;
        /* (bx1) PS3_RSX_FBF1X_RADV (default 1): on Mesa's RADV driver (the Steam Deck) framebuffer fetch at render
         * scale 1.0 is on when PS3_RSX_FBF1X is unset (the draw engine's default leaves it off on every AMD GPU: the
         * #27 history of AMD's Windows driver; RADV already runs the path wherever the targets are scaled, 16:10 or
         * 1.5x, and with the Deck preset's PS3RECOMP_ENG_FBFETCH=1). With PS3RECOMP_ENG_FBFETCH unset (the player's
         * "Standard" settings) a 16:9 720p picture copied the decals' three targets before every decal draw: GPU-bound
         * on the Deck (bx1, 2026-11-29: 48.6 fps at 16:9 vs 58.1 at 16:10). Given as PS3_RSX_FBF1X=1, read by the
         * draw engine at its first decision (its own code unchanged: it keeps its PGO profile). Not with MSAA on (the
         * engine's own rule). =0: off on every AMD, as before. */
        if (p.vendorID == 0x1002u && strstr(p.deviceName, "RADV")) {
            const char* f = getenv("PS3_RSX_FBF1X");
            const char* r = getenv("PS3_RSX_FBF1X_RADV");
            const char* ms = getenv("PS3RECOMP_MSAA");
            const int ms_on = ms && *ms && strcmp(ms, "off") && strcmp(ms, "0") && atol(ms) >= 2;
            if (!(f && *f) && !(r && r[0] == '0' && !r[1]) && !ms_on) {
                ps3_setting_setenv("PS3_RSX_FBF1X", "1");
                const char* fb = getenv("PS3RECOMP_ENG_FBFETCH");   /* an explicit value still decides (live) */
                if (rsx_tc(TC_FBF1X) != 1)
                    VK_LOG("Mesa RADV: PS3_RSX_FBF1X_RADV NOT taken: the switches were read before the device was known\n");
                else if (fb && *fb)
                    VK_LOG("Mesa RADV: framebuffer fetch at render scale 1.0 when PS3RECOMP_ENG_FBFETCH is unset "
                           "(PS3_RSX_FBF1X_RADV); now PS3RECOMP_ENG_FBFETCH=%s decides: %s\n", fb, atoi(fb) ? "on" : "off");
                else
                    VK_LOG("Mesa RADV: framebuffer fetch at render scale 1.0 on (PS3_RSX_FBF1X_RADV; =0 turns it off)\n");
            }
        }
        const int how = rsx_fp_set_host_vendor(p.vendorID);
        if (!told) { told = 1;
            VK_LOG("RSX_FP_OWNPX: %s\n",
                   how == 1 ? "on (AMD GPU default: shadow masks c70407ba5c029d1c, 25f427a67ef667f7 read their own pixel; RSX_FP_OWNPX=0 turns it off)"
                 : how == 2 ? "on (the RSX_FP_OWNPX list set)"
                 : how == 3 ? "off (RSX_FP_OWNPX=0)"
                 : how == 0 ? "off (not an AMD GPU)"
                            : "decided before the device was known"); }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Memory, images, buffers
 * -------------------------------------------------------------------------*/
static int vk_find_memory_type(u32 type_bits, VkMemoryPropertyFlags want, u32* out)
{
    for (u32 i = 0; i < s_vk.memprops.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) &&
            (s_vk.memprops.memoryTypes[i].propertyFlags & want) == want) {
            *out = i; return 0;
        }
    return -1;
}

/* Recycled images. Every frame inFAMOUS 2 hands the backend a depth snapshot
 * (a new 1280x720 R32F texture per call) and new targets for its depth
 * decodes, and releases last frame's: three image + memory + view creations
 * and destructions a frame, each a kernel allocation (~12% of the RSX thread
 * in the Empire City shots). A destroyed image whose users are complete waits
 * here, and a request with the same format, size, levels, usage and aspect
 * takes it back; contents are undefined, as a fresh image's are (every first
 * use transitions from UNDEFINED, which any layout satisfies). Oldest out. */
#define VK_IMG_POOL 24u
static unsigned long long s_alloc_n;           /* vkAllocateMemory calls for images (hitch attribution) */
static vk_image s_imgpool[VK_IMG_POOL];
static u32 s_imgpool_n;
static void vk_destroy_image_real(vk_image* im);

static int vk_create_image_levels(vk_image* im, VkFormat fmt, u32 w, u32 h, u32 levels,
                                  VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    if (!levels) levels = 1;
    for (u32 k = 0; k < s_imgpool_n; k++) {
        const vk_image* q = &s_imgpool[k];
        if (q->fmt == fmt && q->w == w && q->h == h && q->levels == levels &&
            q->usage == usage && q->aspect == aspect) {
            *im = *q;
            memmove(&s_imgpool[k], &s_imgpool[k + 1], (s_imgpool_n - k - 1) * sizeof s_imgpool[0]);
            s_imgpool_n--;
            return 0;
        }
    }
    /* PS3RECOMP_VK_ALLOC_LOG=<frames>: after that many presents, log the next 300
     * image creations (steady-state churn: each is a kernel allocation). */
    { static long after = -2, left = 300;
      if (after == -2) { const char* e = getenv("PS3RECOMP_VK_ALLOC_LOG"); after = e ? atol(e) : -1; }
      if (after >= 0 && s_vk.presented >= (u32)after && left > 0) { left--;
          fprintf(stderr, "[vk-alloc] frame %u image %ux%u fmt %d levels %u usage 0x%X caller %p\n",
                  s_vk.presented, w, h, (int)fmt, levels, (unsigned)usage, __builtin_return_address(0)); } }
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = { w, h, 1 }, .mipLevels = levels, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(pvkCreateImage(s_vk.device, &ici, NULL, &im->img), "vkCreateImage");
    VkMemoryRequirements req;
    pvkGetImageMemoryRequirements(s_vk.device, im->img, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) {
        VK_LOG("no memory type for an image\n"); return -1;
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    s_alloc_n++;
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &im->mem), "vkAllocateMemory(image)");
    VK_CHECK(pvkBindImageMemory(s_vk.device, im->img, im->mem, 0), "vkBindImageMemory");
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { aspect, 0, levels, 0, 1 },
    };
    VK_CHECK(pvkCreateImageView(s_vk.device, &vci, NULL, &im->view), "vkCreateImageView");
    im->fmt = fmt; im->w = w; im->h = h; im->levels = levels; im->usage = usage; im->aspect = aspect;
    im->r5ser = 0;                          /* (r8) R5: a new view, no serial yet */
    return 0;
}

static int vk_create_image(vk_image* im, VkFormat fmt, u32 w, u32 h,
                           VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    return vk_create_image_levels(im, fmt, w, h, 1, usage, aspect);
}

static int vk_fif_busy(void);
static void vk_fif_wait_other(void);
static void vk_destroy_image_now(vk_image* im);
/* Bumped whenever an image (and with it a view) goes away or an engine object
 * is released: the descriptor memo (vk_eng_batch_set) holds views by handle. */
static u32 s_eobj_gen = 1;
/* (r8) PS3RECOMP_ENG_R8 bit 1 (R5, vk_eng_batch_set): bumped whenever a buffer a kept descriptor set names (the
 * uniform arena) or a sampler is really destroyed: a set kept across frames names them by handle value, and a new
 * object may get a dead one's value, so the kept sets are given up then. Views carry serials instead (r5ser). */
static u32 s_vkill = 1;
static u32 s_r5ser_next = 1;
static unsigned long long s_r5kn[4];   /* views destroyed: named by kept sets / not; buffers: named / not */
static u32 vk_dead_img_cap(void)
{
    static u32 cap;
    if (__builtin_expect(!cap, 0)) {
        const char* e = getenv("PS3RECOMP_VK_DEAD_IMG");
        long v = (e && *e) ? atol(e) : (long)VK_BATCH_DEAD_IMG;
        cap = (u32)(v < 16 ? 16 : v > (long)VK_BATCH_DEAD_IMG ? (long)VK_BATCH_DEAD_IMG : v);
    }
    return cap;
}
static void vk_destroy_image(vk_image* im)
{
    s_eobj_gen++;
    /* A batched draw may still sample or render into it -- or, frames in
     * flight, the other slot's frame: destroy it when the batch has completed
     * (or finish the batch now if the list is full). */
    if ((s_batch.recording || vk_fif_busy()) && (im->view || im->img)) {
        if (s_batch.n_dead_img >= vk_dead_img_cap()) {
            rsx_lim_event(RSX_LIM_VK_DEAD_IMG, 0, "released-image list full: the frame waits for the GPU");
            if (s_batch.recording) vk_batch_flush();
            else vk_fif_wait_other();
        }
        if ((s_batch.recording || vk_fif_busy()) &&
            s_batch.n_dead_img < vk_dead_img_cap()) {
            if (s_batch.n_dead_img + 1u > g_rsx_lim[RSX_LIM_VK_DEAD_IMG].peak) {
                rsx_lim_cap(RSX_LIM_VK_DEAD_IMG, vk_dead_img_cap());
                rsx_lim_use(RSX_LIM_VK_DEAD_IMG, s_batch.n_dead_img + 1u);
            }
            s_batch.dead_img[s_batch.n_dead_img++] = *im;
            memset(im, 0, sizeof *im);
            return;
        }
    }
    vk_destroy_image_now(im);
}
/* ---- (GitHub #171, 2026-12-08: prepared ahead) the texture pool --------------------------------------------------
 * A released engine texture kept its image, its memory slot and its view here instead of four driver calls to destroy
 * them; the next texture of the same format, size, levels and faces takes them back instead of six driver calls to
 * create (image, memory, bind, view, ...) on the draw thread. With the texture cache full (4096, every long session)
 * each new texture is one released, so most creates become a reuse. Contents are replaced by the uploads that follow,
 * as for a fresh image; a different swizzle makes a new view only. Oldest out past PS3RECOMP_VK_TEXPOOL_MB (default
 * 256 MB of video memory) or 1024 textures; 0 = off (destroyed and created as before). */
#define VK_TEXPOOL_N 1024u
static vk_image s_texpool[VK_TEXPOOL_N];
static u32 s_texpool_n;
static u64 s_texpool_kb;
static long s_texpool_cap_kb = -1;
static u64 s_texpool_hit, s_texpool_miss, s_texpool_review;
static void vk_destroy_image_real(vk_image* im);
static int vk_texpool_put(vk_image* im)
{
    if (__builtin_expect(s_texpool_cap_kb < 0, 0)) {
        const char* e = getenv("PS3RECOMP_VK_TEXPOOL_MB");
        s_texpool_cap_kb = ((e && *e) ? atol(e) : 256) * 1024L;
        if (s_texpool_cap_kb < 0) s_texpool_cap_kb = 0;
    }
    if (!s_texpool_cap_kb || !im->tkey || !im->img || !im->view || !im->mem || im->tkb > (u32)s_texpool_cap_kb) return 0;
    while (s_texpool_n && (s_texpool_n == VK_TEXPOOL_N || s_texpool_kb + im->tkb > (u64)s_texpool_cap_kb)) {
        s_texpool_kb -= s_texpool[0].tkb;
        vk_destroy_image_real(&s_texpool[0]);
        memmove(&s_texpool[0], &s_texpool[1], (s_texpool_n - 1u) * sizeof s_texpool[0]);
        s_texpool_n--;
    }
    s_texpool[s_texpool_n++] = *im;
    s_texpool_kb += im->tkb;
    return 1;
}
/* the newest pooled texture of this shape (0 = none) */
static int vk_texpool_take(vk_image* out, VkFormat fmt, u32 w, u32 h, u32 levels, u32 tkey)
{
    for (u32 k = s_texpool_n; k-- > 0;) {
        const vk_image* q = &s_texpool[k];
        if (q->w == w && q->h == h && q->fmt == fmt && q->levels == levels && q->tkey == tkey) {
            *out = *q;
            s_texpool_kb -= q->tkb;
            memmove(&s_texpool[k], &s_texpool[k + 1], (s_texpool_n - k - 1u) * sizeof s_texpool[0]);
            s_texpool_n--;
            s_texpool_hit++;
            return 1;
        }
    }
    s_texpool_miss++;
    return 0;
}

/* the list's own destroy: everything that could use it is complete */
static void vk_destroy_image_now(vk_image* im)
{
    if (im->tkey) {                                         /* an engine texture: the texture pool */
        if (vk_texpool_put(im)) { memset(im, 0, sizeof *im); return; }
        vk_destroy_image_real(im);
        return;
    }
    if (im->w && im->img && im->view && im->mem) {          /* recycle (see s_imgpool) */
        if (s_imgpool_n == VK_IMG_POOL) {
            vk_destroy_image_real(&s_imgpool[0]);
            memmove(&s_imgpool[0], &s_imgpool[1], (VK_IMG_POOL - 1) * sizeof s_imgpool[0]);
            s_imgpool_n--;
        }
        s_imgpool[s_imgpool_n++] = *im;
        if (s_imgpool_n > g_rsx_lim[RSX_LIM_VK_IMGPOOL].peak) { rsx_lim_cap(RSX_LIM_VK_IMGPOOL, VK_IMG_POOL); rsx_lim_use(RSX_LIM_VK_IMGPOOL, s_imgpool_n); }
        memset(im, 0, sizeof *im);
        return;
    }
    vk_destroy_image_real(im);
}
static void vk_ts_free(u32 sub);
static void vk_destroy_image_real(vk_image* im)
{
    if (im->view) { pvkDestroyImageView(s_vk.device, im->view, NULL); s_r5kn[im->r5ser ? 0 : 1]++; }   /* (r8) R5 */
    if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
    if (im->sub)       vk_ts_free(im->sub);      /* a slot of a shared block: never freed itself */
    else if (im->mem)  pvkFreeMemory(s_vk.device, im->mem, NULL);
    memset(im, 0, sizeof *im);
}

/* (drawmerge) PS3_PC_BARMEM (default 1; 0 = off): the persistent mesh vertex / index chunks in device-local,
 * host-visible memory (the PCIe BAR window, ~256 MB without resizable BAR) instead of system memory the GPU reads
 * across PCIe at every draw. Flight at 1.5x 1080p, RTX 2070S: GPU 6.4 -> 4.7 ms/frame, 157 -> 181 fps (lows
 * 125 -> 136); 720p +1.6%. The chunks are written only when a mesh streams in (~0.03 MB/frame). The per-frame
 * arenas there (tried as bits 2 / 4) lost fps: the CPU writes them across PCIe every draw. A chunk that does not
 * fit (the room rule below) stays in system memory. */
static int s_barmem = -1, s_barmem_log;   /* s_barmem_log: the switch was set (the upload report) */
static int s_host_local;   /* the next vk_create_host_buffer tries device-local host-visible memory first */
static unsigned long long s_barmem_mb, s_barmem_miss;
static u64 s_barmem_up[3];   /* mesh uploads since the last report: count, bytes, TSC ticks in the copy */
static int vk_barmem_heap_left(u32 heap, VkDeviceSize* left);   /* after vk_vram.inc */
static int vk_barmem_on(void)
{
    if (__builtin_expect(s_barmem < 0, 0)) {
        const char* e = getenv("PS3_PC_BARMEM");
        s_barmem = e && *e ? atoi(e) : 1; s_barmem_log = e && *e;
        fprintf(stderr, "[barmem] PS3_PC_BARMEM=%d (1: mesh chunks in GPU memory)\n", s_barmem);
    }
    return s_barmem;
}
static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const VkMemoryPropertyFlags coh = vis | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (s_host_local) {   /* (drawmerge) PS3_PC_BARMEM */
        s_host_local = 0;
        /* Room rule: the heap is shared with the driver and everything else placed there (without resizable BAR
         * ~256 MB), so leave max(64 MB, a quarter of the heap) free after this buffer; without the driver's
         * budget numbers, take at most half the heap. PS3_PC_BARMEM_FAIL=1: as if it never fits (the fallback test).
         * UMA / integrated GPUs and resizable BAR: the type is the big main heap and the rule always passes. */
        static int force_fail = -1;
        if (force_fail < 0) { const char* e = getenv("PS3_PC_BARMEM_FAIL"); force_fail = e && *e == '1'; }
        const char* why = "no device-local host-visible memory type";
        if (force_fail) why = "PS3_PC_BARMEM_FAIL=1";
        else if (vk_find_memory_type(req.memoryTypeBits, coh | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) == 0) {
            const u32 heap = s_vk.memprops.memoryTypes[type].heapIndex;
            const VkDeviceSize hsz = s_vk.memprops.memoryHeaps[heap].size;
            const VkDeviceSize reserve = hsz / 4u > (64ull << 20) ? hsz / 4u : (64ull << 20);
            VkDeviceSize left = 0;
            const int known = vk_barmem_heap_left(heap, &left);
            const int room = known ? left >= req.size + reserve : ((VkDeviceSize)s_barmem_mb << 20) + req.size <= hsz / 2u;
            why = "not enough room left in that heap";
            VkMemoryAllocateInfo lai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                         .allocationSize = req.size, .memoryTypeIndex = type };
            if (room && pvkAllocateMemory(s_vk.device, &lai, NULL, &b->mem) == VK_SUCCESS) {
                if (pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0) == VK_SUCCESS &&
                    pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr) == VK_SUCCESS) {
                    b->coherent = 1; b->size = size;
                    s_barmem_mb += req.size >> 20;
                    VkDeviceSize after = 0;
                    const int k2 = vk_barmem_heap_left(heap, &after);
                    VK_LOG("[barmem] %llu MB buffer in GPU memory (heap %u, %llu MB: ours %llu MB, left %s%llu MB)\n",
                           (unsigned long long)(req.size >> 20), heap, (unsigned long long)(hsz >> 20), s_barmem_mb,
                           k2 ? "" : "~", (unsigned long long)((k2 ? after : hsz - ((VkDeviceSize)s_barmem_mb << 20)) >> 20));
                    return 0;
                }
                pvkFreeMemory(s_vk.device, b->mem, NULL); b->mem = VK_NULL_HANDLE;
                why = "the allocation failed";
            } else if (room) why = "the allocation failed";
            if (!room)
                VK_LOG("[barmem] heap %u (%llu MB): %s%llu MB left, %llu MB kept free\n", heap, (unsigned long long)(hsz >> 20),
                       known ? "" : "~", (unsigned long long)((known ? left : hsz / 2u - ((VkDeviceSize)s_barmem_mb << 20)) >> 20),
                       (unsigned long long)(reserve >> 20));
        }
        s_barmem_miss++;
        VK_LOG("[barmem] a %llu MB buffer stays in system memory: %s (%llu so far)\n",
               (unsigned long long)(req.size >> 20), why, s_barmem_miss);
    }
    if (vk_find_memory_type(req.memoryTypeBits, coh, &type) == 0) b->coherent = 1;
    else if (vk_find_memory_type(req.memoryTypeBits, vis, &type) == 0) b->coherent = 0;
    else { VK_LOG("no host-visible memory for a buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    VK_CHECK(pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr), "vkMapMemory");
    b->size = size;
    return 0;
}

/* A buffer in device-local memory, not mapped: GPU-only traffic (the depth
 * decode's image -> buffer -> image bounces) stays on the card instead of
 * crossing PCIe twice through host memory. */
static int vk_create_device_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type)) {
        VK_LOG("no device-local memory for a buffer\n"); return -1;
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(device buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    b->size = size;
    return 0;
}

static void vk_destroy_buffer(vk_buffer* b)
{
    if (s_batch.recording && b->buf) vk_batch_flush();
    if (b->buf) vk_fif_wait_other();         /* the other slot's frame may read it */
    if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);
    if (b->buf) { pvkDestroyBuffer(s_vk.device, b->buf, NULL); if (b->r5ref) { s_vkill++; s_r5kn[2]++; } else s_r5kn[3]++; }   /* (r8) R5 */
    if (b->mem) pvkFreeMemory(s_vk.device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}
/* (render spoons 2) a buffer nothing pending reads any more (its batch completed, or never used): freed without
 * vk_destroy_buffer's flush and wait for the other frame slot */
static void vk_buffer_free_idle(vk_buffer* b)
{
    if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);
    if (b->buf) { pvkDestroyBuffer(s_vk.device, b->buf, NULL); if (b->r5ref) { s_vkill++; s_r5kn[2]++; } else s_r5kn[3]++; }
    if (b->mem) pvkFreeMemory(s_vk.device, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

/* Host writes to non-coherent memory need a flush; there is no
 * vkFlushMappedMemoryRanges loaded, so writes only ever go to coherent
 * buffers (every desktop/L4T driver exposes one). Reads invalidate. */
static void vk_invalidate(vk_buffer* b)
{
    if (b->coherent) return;
    VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                              .memory = b->mem, .offset = 0, .size = VK_WHOLE_SIZE };
    pvkInvalidateMappedMemoryRanges(s_vk.device, 1, &r);
}

/* ---------------------------------------------------------------------------
 * GPU timestamps (PS3RECOMP_VK_GPU_PROF=1)
 *
 * Where the GPU time of a batch goes. A timestamp (bottom of pipe) is written
 * at each boundary the backend crosses -- before an engine render pass (after
 * its barriers), at its end, around each backend pass (light, SSAO, depth
 * decodes) and around the present blit -- and each interval is credited to
 * the boundary that closes it: "gap" intervals are the copies, uploads and
 * barrier drains between passes, "pass" intervals the draws. Labels carry the
 * target size, so the deferred pipeline's passes can be told apart. Every 5 s
 * of batches it prints the top intervals per presented frame.
 * -------------------------------------------------------------------------*/
#ifndef CP1_GPU_DIAG
#define VK_GPROF_N 2048u
#else
#define VK_GPROF_N 8192u   /* (gp1) =3: a stamp per group of draws */
#endif
enum { GP_START = 0, GP_GAP = 1, GP_PASS = 2, GP_BGAP = 3, GP_BPASS = 4, GP_PGAP = 5, GP_BLIT = 6, GP_END = 7 };
static struct {
    int          on;                 /* -1 unread, 0 off, 1 on */
    struct {
        VkQueryPool pool;
        u32         n;                   /* stamps written into the slot's command buffer */
        u32         label[VK_GPROF_N];
#ifdef CP1_GPU_DIAG
        u32         id[VK_GPROF_N];      /* (cp1/gpu2) =2: what the interval is */
        u64         fp[VK_GPROF_N];      /* (gp1) =3: a draws interval's fragment program (structural hash) */
#endif
        u32         ops[VK_GPROF_N][8];  /* commands recorded in each interval */
        u64         verts[VK_GPROF_N];   /* (morning 12-01) indices / vertices drawn in each interval */
        u32         mj[VK_GPROF_N][8];   /* (drawmerge) s_gp_mj of each interval */
    } sl[VK_FIF_MAX];                    /* one per frame-in-flight slot */
    double       ns_per_tick;
    u32          klab[512]; double kms[512]; unsigned long long kcnt[512]; u32 nk;
    unsigned long long kdr[512], kvx[512], kmj[512][8];   /* (drawmerge) draws, indices, joins per label */
#ifdef CP1_GPU_DIAG
    u32          kid[512]; double kdrw[512];   /* (cp1/gpu2) =2: the key's id, its draws */
    int          detail;                       /* (cp1/gpu2) PS3RECOMP_VK_GPU_PROF=2 */
#endif
    double       total_ms; unsigned long long batches, frames, dropped;
    uint64_t     t_print;
} s_gp = { .on = -1 };
#ifndef CP1_GPU_DIAG
static const char* const gp_kind[8] = { "start", "gap", "pass", "bgap", "bpass", "pgap", "blit", "end" };
#else
/* (cp1, gpu2's measurement patch ported; CP1_GPU_DIAG builds only) PS3RECOMP_VK_GPU_PROF=2: each interval also carries an
 * id -- an engine pass's targets (colour 0's handle, their count, the depth's handle: nrt << 26 | z << 13 | rt0), a
 * backend pass's kind (0x40000000 | VK_PASS_*), 0 for the rest -- and the summary is split by it, with each pass's
 * draws per frame and its targets' formats and guest addresses (g_eng_gp_guest, written by the engine at each bind
 * while this is on); "post" = the present's AA / CAS / FSR (vk_postfx_apply) apart from the window blit. */
static const char* const gp_kind[10] = { "start", "gap", "pass", "bgap", "bpass", "pgap", "blit", "end", "post", "draws" };
enum { GP_POST = 8, GP_DRAWS = 9 };
static u32 s_gp_id, s_gp_rp_id;
extern u32 g_eng_gp_guest[8192];
extern int g_eng_gp_detail;
/* (gp1) PS3RECOMP_VK_GPU_PROF=3: the scene passes timed by groups of draws -- a stamp wherever the engine pipeline
 * changes inside an engine pass (vk_gprof_group), the interval credited to the group's fragment program
 * (g_eng_gp_fph: the engine's structural hash of the program each pipeline handle was bound with) and its pass.
 * Bottom-of-pipe stamps between draws: an interval is the time the GPU's completion advanced while that group's
 * draws were the newest work, so overlapping groups split their time by when they finish (the sum is the pass). */
extern u64 g_eng_gp_fph[32768];
static u32 s_gpg_pipe, s_gpg_draws;
static u64 s_gpg_fp, s_gp_cur_fp;
#define VK_GPG_N 4096u
static struct { u64 fp; u32 id, lab; double ms; unsigned long long cnt; double drw; } s_gpg[VK_GPG_N];
static u32 s_gpg_used;
#endif
#define GPS (s_gp.sl[s_fif_cur])
static u32 s_gp_pass_ord;   /* (2026-11-29) PS3RECOMP_VK_GPU_PROF=3: a game pass's place in the frame, printed as its width/4 */
static void vk_gprof_init(void)
{
    if (s_gp.on >= 0) return;
    { const char* e = getenv("PS3RECOMP_VK_GPU_PROF");   /* (rx1) =0 is off (it was on: set = on); (drawmerge) =2 / =3 levels */
      s_gp.on = (e && *e && strcmp(e, "0")) ? (e[0] == '2' ? 2 : e[0] == '3' ? 3 : 1) : 0; }
    if (!s_gp.on) return;
#ifdef CP1_GPU_DIAG
    s_gp.detail = atoi(getenv("PS3RECOMP_VK_GPU_PROF")) >= 2 ? atoi(getenv("PS3RECOMP_VK_GPU_PROF")) : 0;   /* (gp1) the level */
    g_eng_gp_detail = s_gp.detail;
#endif
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_gp.ns_per_tick = p.limits.timestampPeriod;
    VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                 .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = VK_GPROF_N };
    for (u32 k = 0; k < vk_fif_nslots(); k++)   /* (rx1) the slots that exist */
        if (pvkCreateQueryPool(s_vk.device, &qi, NULL, &s_gp.sl[k].pool) != VK_SUCCESS) { s_gp.on = 0; return; }
    fprintf(stderr, "[RSX vulkan] GPU timestamps on (%.2f ns/tick)\n", s_gp.ns_per_tick);
}
static void vk_gprof_stamp(u32 kind, u32 w, u32 h)
{
    if (s_gp.on <= 0) return;
    if (GPS.n >= VK_GPROF_N) { s_gp.dropped++; return; }
    pvkCmdWriteTimestamp(s_vk.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, GPS.pool, GPS.n);
    memcpy(GPS.ops[GPS.n], s_gp_ops, sizeof s_gp_ops); memset(s_gp_ops, 0, sizeof s_gp_ops);
    GPS.verts[GPS.n] = s_gp_verts; s_gp_verts = 0;
    { static u64 l0, l1, l2;   /* (drawmerge) [5..7]: pipeline, set, vertex / index buffer binds in the interval */
      s_gp_mj[5] = (u32)(s_vcs[0] - l0); s_gp_mj[6] = (u32)(s_vcs[1] - l1); s_gp_mj[7] = (u32)(s_vcs[2] + s_vcs[3] - l2);
      l0 = s_vcs[0]; l1 = s_vcs[1]; l2 = s_vcs[2] + s_vcs[3]; }
    memcpy(GPS.mj[GPS.n], s_gp_mj, sizeof s_gp_mj); memset(s_gp_mj, 0, sizeof s_gp_mj);
#ifdef CP1_GPU_DIAG
    GPS.id[GPS.n] = (s_gp.detail && ((kind >= GP_GAP && kind <= GP_BPASS) || kind == GP_DRAWS)) ? s_gp_id : 0u;
    GPS.fp[GPS.n] = kind == GP_DRAWS ? s_gp_cur_fp : 0u;
#endif
    GPS.label[GPS.n++] = (kind << 28) | ((w >> 2) & 0x3FFFu) << 14 | ((h >> 2) & 0x3FFFu);
}
/* a new command buffer: reset the pool and stamp its start */
static void vk_gprof_begin(void)
{
    if (s_gp.on < 0) vk_gprof_init();
    if (s_gp.on <= 0) return;
    pvkCmdResetQueryPool(s_vk.cmd, GPS.pool, 0, VK_GPROF_N);
    GPS.n = 0;
    vk_gprof_stamp(GP_START, 0, 0);
}
static void vk_gprof_note_present(void) { if (s_gp.on > 0) { s_gp.frames++; s_gp_pass_ord = 0; } }
#ifdef CP1_GPU_DIAG
static void vk_gprof_print_detail(int k, double F);   /* (cp1/gpu2) after the object table */
static void vk_gprof_print_groups(double F);          /* (gp1) =3 */
#endif
/* the batch is complete: read its stamps and credit the intervals */
static void vk_gprof_collect(void)
{
    if (s_gp.on <= 0 || GPS.n < 2) { GPS.n = 0; return; }
    static uint64_t ts[VK_GPROF_N];
    const u32 n = GPS.n;
    GPS.n = 0;
    if (pvkGetQueryPoolResults(s_vk.device, GPS.pool, 0, n, sizeof(uint64_t) * n, ts, sizeof(uint64_t),
                               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) return;
    /* PS3RECOMP_VK_GPU_PROF_DUMP=<batch>[,<batch>...] (morning 12-01: a list, up to 4; a value without a number = 1500):
     * the stamps of the batch at that count, one dump each */
    { static int dumped = 0, ndump = -1; static unsigned long long seen = 0, at[4];
      if (__builtin_expect(ndump < 0, 0)) {
          ndump = 0; const char* e = getenv("PS3RECOMP_VK_GPU_PROF_DUMP");
          while (e && *e && ndump < 4) { char* x; const unsigned long long v = strtoull(e, &x, 10);
                                         at[ndump++] = v ? v : 1500u; if (x == e) break; e = *x == ',' ? x + 1 : x; }
      }
      if (n > 20 && dumped < ndump && ++seen > at[dumped]) { dumped++;
          for (u32 i = 0; i < n; i++)
              fprintf(stderr, "[gpu-prof] raw %3u %-5s %4ux%-4u %llu  cpI=%u upl=%u cpB=%u clr=%u clz=%u blit=%u bar=%u drw=%u vtx=%llu\n",
                      i, gp_kind[GPS.label[i] >> 28],
                      ((GPS.label[i] >> 14) & 0x3FFFu) << 2, (GPS.label[i] & 0x3FFFu) << 2, (unsigned long long)ts[i],
                      GPS.ops[i][0], GPS.ops[i][1], GPS.ops[i][2], GPS.ops[i][3], GPS.ops[i][4], GPS.ops[i][5],
                      GPS.ops[i][6], GPS.ops[i][7], (unsigned long long)GPS.verts[i]); } }
    for (u32 i = 1; i < n; i++) {
        const double ms = (double)(ts[i] - ts[i - 1]) * s_gp.ns_per_tick / 1e6;
        const u32 lab = GPS.label[i];
        u32 k = 0;
#ifndef CP1_GPU_DIAG
        for (; k < s_gp.nk && s_gp.klab[k] != lab; k++) {}
        if (k == s_gp.nk) { if (s_gp.nk == 512) continue; s_gp.klab[s_gp.nk++] = lab; }
        s_gp.kms[k] += ms; s_gp.kcnt[k]++;
        s_gp.kdr[k] += GPS.ops[i][7]; s_gp.kvx[k] += GPS.verts[i];
        for (int j = 0; j < 8; j++) s_gp.kmj[k][j] += GPS.mj[i][j];
#else
        const u32 gid = GPS.id[i];
        for (; k < s_gp.nk && (s_gp.klab[k] != lab || s_gp.kid[k] != gid); k++) {}
        if (k == s_gp.nk) { if (s_gp.nk == 512) continue; s_gp.klab[s_gp.nk] = lab; s_gp.kid[s_gp.nk] = gid; s_gp.kdrw[s_gp.nk] = 0; s_gp.nk++; }
        s_gp.kms[k] += ms; s_gp.kcnt[k]++; s_gp.kdrw[k] += GPS.ops[i][7];
        if ((lab >> 28) == GP_DRAWS) {   /* (gp1) =3: by program */
            const u64 fp = GPS.fp[i];
            u32 h = (u32)((fp ^ (fp >> 29) ^ ((u64)gid * 0x9E3779B97F4A7C15ull)) >> 7) & (VK_GPG_N - 1u);
            for (u32 t = 0; t < VK_GPG_N; t++, h = (h + 1u) & (VK_GPG_N - 1u)) {
                if (s_gpg[h].cnt && (s_gpg[h].fp != fp || s_gpg[h].id != gid)) continue;
                if (!s_gpg[h].cnt) { if (s_gpg_used >= VK_GPG_N - 64u) break; s_gpg_used++; s_gpg[h].fp = fp; s_gpg[h].id = gid; s_gpg[h].lab = lab; s_gpg[h].ms = 0; s_gpg[h].drw = 0; }
                s_gpg[h].ms += ms; s_gpg[h].cnt++; s_gpg[h].drw += GPS.ops[i][7];
                break;
            }
        }
#endif
    }
    s_gp.total_ms += (double)(ts[n - 1] - ts[0]) * s_gp.ns_per_tick / 1e6;
    g_ps3_liveab_gpu_ns += (unsigned long long)((double)(ts[n - 1] - ts[0]) * s_gp.ns_per_tick);   /* (ft1) PS3_LIVEAB */
    s_gp.batches++;
    const uint64_t now = ps3_ft_now();
    if (!s_gp.t_print) s_gp.t_print = now;
    if (now - s_gp.t_print < 5000000000ull || !s_gp.frames) return;   /* ps3_ft_now: ns */
    const double F = (double)s_gp.frames;
    fprintf(stderr, "[gpu-prof] %llu frames, %llu batches: GPU busy %.2f ms/frame (%llu stamps dropped)\n",
            s_gp.frames, s_gp.batches, s_gp.total_ms / F, s_gp.dropped);
#ifndef CP1_GPU_DIAG
    for (int r = 0; r < 24; r++) {
#else
    for (int r = 0; r < (s_gp.detail ? 128 : 24); r++) {
#endif
        int best = -1;
        for (u32 k = 0; k < s_gp.nk; k++) if (s_gp.kcnt[k] && (best < 0 || s_gp.kms[k] > s_gp.kms[best])) best = (int)k;
        if (best < 0) break;
        const u32 lab = s_gp.klab[best];
        if (s_gp.kdr[best]) {   /* (drawmerge) draws per frame, indices per draw, Vulkan draws left per merge tier */
            const double dr = (double)s_gp.kdr[best];
            fprintf(stderr, "[gpu-prof]   %6.3f ms/frame  %5.1f x  %-5s %4ux%-4u  draws %6.0f  idx/draw %4.0f  ns/draw %4.0f"
                            "  merged: plain %.0f vsc %.0f const %.0f tex %.0f samemesh %.0f  binds: pipe %.0f set %.0f buf %.0f\n", s_gp.kms[best] / F,
                    (double)s_gp.kcnt[best] / F, gp_kind[lab >> 28], ((lab >> 14) & 0x3FFFu) << 2, (lab & 0x3FFFu) << 2,
                    dr / F, (double)s_gp.kvx[best] / dr, s_gp.kms[best] * 1e6 / dr,
                    (dr - (double)s_gp.kmj[best][0]) / F, (dr - (double)s_gp.kmj[best][1]) / F,
                    (dr - (double)s_gp.kmj[best][2]) / F, (dr - (double)s_gp.kmj[best][3]) / F,
                    (double)s_gp.kmj[best][4] / F, (double)s_gp.kmj[best][5] / F, (double)s_gp.kmj[best][6] / F,
                    (double)s_gp.kmj[best][7] / F);
        } else
#ifdef CP1_GPU_DIAG
        if (s_gp.detail) vk_gprof_print_detail(best, F); else
#endif
        fprintf(stderr, "[gpu-prof]   %6.3f ms/frame  %5.1f x  %-5s %4ux%-4u\n", s_gp.kms[best] / F,
                (double)s_gp.kcnt[best] / F, gp_kind[lab >> 28], ((lab >> 14) & 0x3FFFu) << 2, (lab & 0x3FFFu) << 2);
        s_gp.kcnt[best] = 0;
    }
#ifdef CP1_GPU_DIAG
    if (s_gp.detail >= 3) vk_gprof_print_groups(F);   /* (gp1) */
#endif
    /* [light] the per-interval sums too: a label slot reused after nk = 0 kept
     * adding to the old window's ms (intervals summed to more than the total) */
    for (u32 k = 0; k < s_gp.nk; k++) { s_gp.kms[k] = 0.0; s_gp.kcnt[k] = 0; s_gp.kdr[k] = 0; s_gp.kvx[k] = 0;
                                        memset(s_gp.kmj[k], 0, sizeof s_gp.kmj[k]); }
    s_gp.nk = 0; s_gp.total_ms = 0; s_gp.batches = 0; s_gp.frames = 0; s_gp.dropped = 0;
    s_gp.t_print = now;
}

/* (fastdraw) PS3RECOMP_ENG_FASTDRAW's backend half (draw_vbuf_ib_again,
 * vk_fd_*). The engine calls draw_vbuf_ib_again for a draw that sent nothing
 * since the draw before it but its constants (and a scissor, stencil
 * reference, depth bias or clamp whose registers changed). vk_eng_draw_ex_body
 * leaves a token after each draw it recorded into the open pass that the next
 * such draw may repeat: its pipeline, render pass, framebuffer, descriptor set
 * and the dynamic state the pass holds (s_ecs). While the token holds -- no
 * bind or set since (s_vk_bind_epoch), the pass still open, the set table,
 * the objects, the uniform arena and the anisotropy as they were, the same
 * topology and stride, room in the arenas without a flush -- the draw records
 * only its constant windows (the body's own code, vk_eng_cwin), the descriptor
 * set with their offsets, the vertex/index buffers when they differ, and the
 * draw: what the body records for it, without finding again everything the
 * previous draw found (~60 ns of ~120 a draw). Anything else: the whole body.
 * PS3RECOMP_VK_FASTDRAW=0: always the whole body. With
 * PS3RECOMP_ENG_FASTDRAW_VERIFY=1 the whole body records every draw and what
 * the fast record would have been is compared with it ([fastdraw-verify]
 * backend lines); binds then bump the epoch only when they change something,
 * so the engine's verify (which sends every bind again) leaves the token. */
static u32 s_vk_bind_epoch;
static struct { int on, verify, two; } s_fdb = { -1, 0, 0 };   /* two: PS3RECOMP_FASTDRAW2 */
#define VK_FD_BUMP(changed) do { if (!s_fdb.verify || (changed)) s_vk_bind_epoch++; } while (0)
/* (S1, budget) PS3RECOMP_ENG_TEXFAST (default on; PS3RECOMP_DRAWFAST bit 64 in the in-run A/B): a draw whose only
 * bind since the token is bind_textures (a texture change: 11% of the draws at m08, 1.7 us each through the whole
 * body) keeps the token: bind_textures moves s_vk_tex_epoch instead of the bind epoch, and draw_vbuf_ib_again finds
 * the new units' descriptor set (vk_eng_batch_set, its memos) and records the token's pass with that set
 * (vk_fd_record). Not when a unit samples one of the pass's own targets (the body breaks the pass for it). */
static u32 s_vk_tex_epoch;
static int s_vk_texfast = -1;
static inline int vk_texfast_on(void)
{
    const int lab = g_ps3_lab[PS3_LAB_DRAWFAST];
    if (__builtin_expect(lab >= 0, 0)) return (lab & 64) != 0;
    if (__builtin_expect(s_vk_texfast < 0, 0)) { const char* e = getenv("PS3RECOMP_ENG_TEXFAST"); s_vk_texfast = !(e && *e == '0'); }
    return s_vk_texfast;
}
extern u64 g_eng_fd_tex[8];   /* (S1) rsx_draw_fast.inc: [0] backend texture records, [1] own target sampled,
                                 [2] no set / set table moved, [3] a texture bind since, not a texture draw */
static struct {
    int valid;
    u32 epoch, tex_epoch, pid, topology, stride, dset_gen, eobj_gen, vs_bytes, ps_bytes, sref;
    int aniso;
    VkPipeline pipe; VkRenderPass rp; VkFramebuffer fb; VkDescriptorSet set; VkBuffer ubuf;
    VkViewport vp; VkRect2D sc;
    u32 tidx, vidx; VkPipeline dm_pipe;   /* (drawmerge) the token's variant; its draw twin while bound */
} s_fdt;
extern u64 g_eng_fd_be[10];   /* the engine's [fastdraw] counters (rsx_draw_fast.inc) */
extern u64 g_eng_fd2[8];      /* ... and round 2's (the set memo; [4]/[5] VERIFY=2's dry fast records) */
/* the draw engine's cost counters (PS3RECOMP_ENG_DELTA_STATS=2, rsx_draw_delta.inc): VK_BST's
 * stage marks, the descriptor-set split, the sampler searches */
extern u64 g_eng_bst_t;
extern u32 g_eng_bst_on, g_eng_bst_path;
extern u64 g_eng_bst[8][8];
extern u64 g_eng_bset[8][4], g_eng_bsetn[8][3], g_eng_bsamp[8][2];
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
static inline u64 vk_fd_tsc(void) { return __builtin_ia32_rdtsc(); }
#else
static inline u64 vk_fd_tsc(void) { return 0; }
#endif
static void vk_fd_init(void);

/* ---------------------------------------------------------------------------
 * One-shot command submission
 * -------------------------------------------------------------------------*/
/* Open the command buffer -- or, batching, keep appending to the open one. */
static void vk_batch_end_pass(void)
{
    s_fdt.valid = 0;   /* (fastdraw) the pass the token repeats into ends (or none is open) */
    if (s_batch.rp_open) {
        pvkCmdEndRenderPass(s_vk.cmd); s_batch.rp_open = 0;
#ifdef CP1_GPU_DIAG
        s_gp_id = s_gp_rp_id;   /* (cp1/gpu2) */
        if (s_gp.detail >= 3 && s_gpg_draws) {   /* (gp1) the pass's last group of draws */
            s_gp_cur_fp = s_gpg_fp; s_gpg_draws = 0; s_gpg_pipe = 0;
            vk_gprof_stamp(GP_DRAWS, s_batch.rp_w, s_batch.rp_h);
            return;
        }
        s_gpg_draws = 0; s_gpg_pipe = 0;
#endif
        vk_gprof_stamp(GP_PASS, s_gp.on == 3 ? (s_gp_pass_ord++) * 4u : s_batch.rp_w, s_batch.rp_h);
    }
}
static void vk_bb_forget(void);
static int vk_begin(void)
{
    /* Any operation other than a continuing draw starts outside a pass. */
    if (vk_batch_on() && s_batch.recording) { vk_batch_end_pass(); return 0; }
    vk_bb_forget();   /* (track C) a new command buffer: no barrier in it yet */
    VK_CHECK(pvkResetCommandBuffer(s_vk.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK_CHECK(pvkBeginCommandBuffer(s_vk.cmd, &bi), "vkBeginCommandBuffer");
    if (s_batch.on > 0) s_batch.recording = 1;
    vk_gprof_begin();
    return 0;
}

/* Submit everything recorded and wait for it: the whole batch, when batching.
 * Afterwards the arenas and the per-draw descriptor sets are free again. */
/* Which source line forced each batch flush (PS3RECOMP_VK_BATCH_STATS). */
static struct { int line; unsigned long long n, draws; } s_flush_why[32];
static void vk_flush_note(int line, u32 draws)
{
    int k = 0;
    for (; k < 32 && s_flush_why[k].line && s_flush_why[k].line != line; k++) {}
    if (k < 32) { s_flush_why[k].line = line; s_flush_why[k].n++; s_flush_why[k].draws += draws; }
}
static void vk_batch_completed(void);
#ifdef RX1_DUAL
static void vk_dual_completed(void);   /* (gp1) the dual-render check (vk_dual.inc) */
static u32 s_dual_zw[8192];            /* (gp1) the zd check: depth / stencil changing pipeline binds + clears, by depth handle */
static void vk_dual_draw_hook_at(u32 vertex_count, u32 index_count);
#endif
static void vk_vb_free_now(u32 h);
static u32 s_dset_gen;
/* (r8) R5 (vk_eng_batch_set, "the sets kept across frames"): each slot's kept-table generation and kill mark */
#define VK_R5_RESET (VK_BATCH_SETS / 2u)   /* a slot's pool past this at a completion is reset (room for a whole frame) */
static struct { u32 gen, kill; } s_r5s[VK_FIF_MAX];
static u32 s_r5_genc = 0x80000000u;
static int s_r5_mode = -1;                  /* -1 unread; 0 off; 1 on (the open frame's) */
static u32 s_r5_fno;                        /* frames seen (vk_r5_frame) */
static unsigned long long s_r5n[6];         /* hits, new sets, tables given up (kill), pool resets, kept at completion, frames */
static void s_r5c_drop(void);               /* (r8) R5 check: captures whose sets a pool reset freed */
static void vk_reuse_stats(void);
/* (st1) PS3RECOMP_VK_ARENA_PREGROW: the arenas' use before the frame's mid-frame flushes (their completion resets the
 * cursors), so the pre-growth sees the frame's whole use */
static VkDeviceSize s_aw_acc[3];
static int vk_submit_and_wait_at(int line)
{
    const int was_batch = s_batch.recording;
    if (was_batch) vk_flush_note(line, s_batch.draws);
    if (was_batch) {   /* (rsx5) PS3RECOMP_LIMITS: the frame's batch submitted and waited on */
        char why[96];
        snprintf(why, sizeof why, "the frame waits for the GPU mid-frame (rsx_vulkan_backend.c:%d)", line);
        rsx_lim_event(RSX_LIM_VK_MIDFLUSH, 0, why);
    }
    vk_batch_end_pass();
    vk_gprof_stamp(GP_END, 0, 0);
    vk_bb_forget();                         /* (track C) */
    s_batch.recording = 0;                  /* even on failure: never append to a dead buffer */
    const uint64_t hs0 = ps3_ft_now();
    VK_CHECK(pvkEndCommandBuffer(s_vk.cmd), "vkEndCommandBuffer");
    VkCommandBuffer cbs[2]; u32 ncb = 0;       /* (edge2) the slot's Edge dispatch first */
    { const VkCommandBuffer ecb = vk_edge_presubmit(vk_fif_on() ? s_fif_cur : 0u); if (ecb) cbs[ncb++] = ecb; }
    cbs[ncb++] = s_vk.cmd;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = ncb, .pCommandBuffers = cbs };
    VK_CHECK(pvkResetFences(s_vk.device, 1, &s_vk.fence), "vkResetFences");
    VK_CHECK(pvkQueueSubmit(s_vk.queue, 1, &si, s_vk.fence), "vkQueueSubmit");
    const uint64_t ft0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    VK_CHECK(pvkWaitForFences(s_vk.device, 1, &s_vk.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    { const uint64_t d = ps3_ft_now() - hs0;
      s_ha.flush_n++; s_ha.flush_ns += d;
      if (d > s_ha.flush_max) { s_ha.flush_max = d; s_ha.flush_line = line; } }
    if (ft0) ps3_ft_span(PS3_FT_GPU_WAIT, 0, was_batch ? 3u : 0u, s_batch.draws, ft0, ps3_ft_now());
    if (s_ms_n[s_fif_cur]) {                /* (midsub) the fence covered the chunks too: the slot's buffers are free */
        s_ms_n[s_fif_cur] = 0;
        s_vk.cmd = s_fif_cmd[s_fif_cur];
    }
    if (was_batch) { s_aw_acc[0] += s_batch.vcur; s_aw_acc[1] += s_batch.icur; s_aw_acc[2] += s_batch.ucur; }   /* (st1) */
    if (was_batch) vk_batch_completed();
    return 0;
}

/* The batch just submitted has completed: its arenas, descriptor sets and
 * retired objects are free again. */
static void vk_batch_completed(void)
{
    vk_edge_completed();                       /* (edge2) mode 2's comparisons, the upload ring's mark */
    vk_gprof_collect();
#ifdef RX1_DUAL
    vk_dual_completed();                       /* (gp1) the dual check's compares of this slot */
#endif
    {
        /* (rsx5) PS3RECOMP_LIMITS: what this batch used of the arenas and sets */
        rsx_lim_cap(RSX_LIM_VK_ARENA_V, s_batch.varena.size >> 20); rsx_lim_use(RSX_LIM_VK_ARENA_V, s_batch.vcur >> 20);
        rsx_lim_cap(RSX_LIM_VK_ARENA_I, s_batch.iarena.size >> 20); rsx_lim_use(RSX_LIM_VK_ARENA_I, s_batch.icur >> 20);
        rsx_lim_cap(RSX_LIM_VK_ARENA_U, s_batch.uarena.size >> 20); rsx_lim_use(RSX_LIM_VK_ARENA_U, s_batch.ucur >> 20);
        rsx_lim_cap(RSX_LIM_VK_ARENA_S, s_batch.sarena.size >> 20); rsx_lim_use(RSX_LIM_VK_ARENA_S, s_batch.scur >> 20);
        rsx_lim_cap(RSX_LIM_VK_ARENA_G, s_batch.garena.size >> 20); rsx_lim_use(RSX_LIM_VK_ARENA_G, s_batch.gcur >> 20);
        rsx_lim_cap(RSX_LIM_VK_DSETS, VK_BATCH_SETS); rsx_lim_use(RSX_LIM_VK_DSETS, s_batch.dsets);
        s_batch.flushes++;
        s_batch.flushed_draws += s_batch.draws;
        if (s_batch.draws > s_batch.max_draws) s_batch.max_draws = s_batch.draws;
        s_batch.draws = 0;
        s_batch.vcur = s_batch.icur = s_batch.ucur = s_batch.scur = s_batch.gcur = 0;
        s_batch.zrgba_pending = 0;
        s_batch.light_pending = s_batch.ssao_pending = 0;
        for (u32 k = 0; k < s_batch.n_dead_fb; k++)
            pvkDestroyFramebuffer(s_vk.device, s_batch.dead_fb[k], NULL);
        s_batch.n_dead_fb = 0;
        for (u32 k = 0; k < s_batch.n_dead_img; k++)
            vk_destroy_image_now(&s_batch.dead_img[k]);   /* its users are complete */
        s_batch.n_dead_img = 0;
        for (u32 k = 0; k < s_batch.n_dead_vb; k++)
            vk_vb_free_now(s_batch.dead_vb[k]);
        s_batch.n_dead_vb = 0;
        for (u32 k = 0; k < s_batch.dead_ar.n; k++) vk_buffer_free_idle(&s_batch.dead_ar.b[k]);   /* (render spoons 2) */
        s_batch.dead_ar.n = 0;
        /* (r8) R5: with the sets kept across frames the pool is reset only when it fills up (its kept table goes
         * with it); every set in it belongs to this slot, whose submission just completed */
        if (s_batch.dpool && s_batch.dsets && s_r5_mode > 0 && s_batch.dsets < VK_R5_RESET) s_r5n[4]++;
        else if (s_batch.dpool && s_batch.dsets) {
            pvkResetDescriptorPool(s_vk.device, s_batch.dpool, 0);
            s_batch.dsets = 0;
            s_r5s[s_fif_cur].gen = ++s_r5_genc;   /* (r8) R5: the slot's kept sets are gone */
            s_r5c_drop();                         /* (r8) R5 check: and what was captured with them */
            if (s_r5_mode > 0) s_r5n[3]++;
        }
        s_dset_gen++;                           /* vk_eng_batch_set's table: those sets are gone */
        static int stats = -1;   /* PS3RECOMP_VK_BATCH_STATS=<every n flushes> (1 = 2000) */
        if (stats < 0) { const char* e = getenv("PS3RECOMP_VK_BATCH_STATS");
                         stats = e ? (atoi(e) > 1 ? atoi(e) : 2000) : 0; }
        if (stats && (s_batch.flushes % (unsigned long long)stats) == 0)
            fprintf(stderr, "[RSX vulkan] batching: %llu flushes, %.1f draws/flush (max %llu), %llu draws continued a pass\n",
                    s_batch.flushes, (double)s_batch.flushed_draws / (double)s_batch.flushes,
                    s_batch.max_draws, s_batch.merged);
        if (stats && (s_batch.flushes % (unsigned long long)stats) == 0) vk_reuse_stats();
        if (stats && (s_batch.flushes % (unsigned long long)stats) == 0) {
            for (int k = 0; k < 32 && s_flush_why[k].line; k++)
                if (s_flush_why[k].n)
                    fprintf(stderr, "[RSX vulkan]   flush from line %d: %llu (%.1f draws each)\n",
                            s_flush_why[k].line, s_flush_why[k].n,
                            (double)s_flush_why[k].draws / (double)s_flush_why[k].n);
            memset(s_flush_why, 0, sizeof s_flush_why);
        }
    }
}
/* Every later call names its source line, for the flush breakdown. */
#define vk_submit_and_wait() vk_submit_and_wait_at(__LINE__)

static void vk_batch_flush_at(int line)
{
    if (s_batch.recording) vk_submit_and_wait_at(line);
}

/* (Re)create one batch arena with room for at least `need`; only while idle. */
/* (perf) An arena that fills up in the middle of a batch costs that batch a
 * submit-and-wait (vk_batch_flush) -- every frame, when it is the frame's own
 * draws that fill it (the city seen from above: ~12k draws). It used to grow
 * only for a single request larger than the whole arena; now an arena that ran
 * out is doubled right after that flush (the batch is complete, the arena
 * idle), up to `cap`, so the next frame fits. ThiagoFraga761/infamous2-pc
 * (MIT) does the same with its rings. PS3RECOMP_VK_ARENA_GROW=0: the old way. */
static int s_arena_grow_off;                   /* a growth was refused: sizes stay from then on */
static int vk_arena_grow_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_VK_ARENA_GROW"); on = (e && e[0] == '0') ? 0 : 1; }
    return on && !s_arena_grow_off;
}
static VkDeviceSize vk_arena_need(const vk_buffer* b, VkDeviceSize request, int overflowed,
                                  VkDeviceSize cap, const char* what)
{
    if (overflowed && b->buf && b->size < cap && vk_arena_grow_on()) {
        static int said;
        if (said++ < 16)
            VK_LOG("batching: the %s arena filled up mid-frame -- %llu -> %llu MB\n", what,
                   (unsigned long long)(b->size >> 20), (unsigned long long)((b->size * 2) >> 20));
        return b->size * 2 > request ? b->size * 2 : request;
    }
    return request;
}
static int vk_batch_arena(vk_buffer* b, VkDeviceSize need, VkDeviceSize floor_size,
                          VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= need) return 0;
    VkDeviceSize size = b->size ? b->size * 2 : floor_size;
    while (size < need) size *= 2;
    vk_destroy_buffer(b);
    if (vk_create_host_buffer(b, size, usage) || !b->coherent) {
        VK_LOG("batching: could not get a %llu-byte host-coherent arena\n", (unsigned long long)size);
        vk_destroy_buffer(b);
        return -1;
    }
    return 0;
}
/* vk_batch_arena with the growth above: `request` is what the caller needs now;
 * a growth the driver refuses falls back to the old size and turns growth off. */
static int vk_batch_arena_grow(vk_buffer* b, VkDeviceSize request, int overflowed, VkDeviceSize cap,
                               VkDeviceSize floor_size, VkBufferUsageFlags usage, const char* what)
{
    const VkDeviceSize old = b->buf ? b->size : 0;
    const VkDeviceSize need = vk_arena_need(b, request, overflowed, cap, what);
    if (!vk_batch_arena(b, need, floor_size, usage)) return 0;
    if (need == request || !old) return -1;
    s_arena_grow_off = 1;
    VK_LOG("batching: the %s arena could not grow; it stays at %llu MB\n", what, (unsigned long long)(old >> 20));
    return vk_batch_arena(b, old > request ? old : request, floor_size, usage);
}

/* (st1) PS3RECOMP_VK_ARENA_FLOOR_MB=<vertex>,<index> (default 64,16; 32,8 = before): the vertex and index arenas'
 * first size. At 32 / 8 MB the first world frame after a load filled the index arena in nearly every one of the
 * player's sessions (the vertex arena reached 31 of 32 MB): a submit-and-wait of 66-519 ms on that frame before it
 * grew. Bench cost of 64,16 + the pre-growth: -0.75 % fps (SE 1.07, 5 pairs: none measurable). */
static VkDeviceSize vk_arena_floor(int index)
{
    static VkDeviceSize f[2];
    if (!f[0]) {
        int v = 64, i = 16;
        const char* e = getenv("PS3RECOMP_VK_ARENA_FLOOR_MB");
        if (e && *e) { v = atoi(e); const char* c = strchr(e, ','); if (c) i = atoi(c + 1); }
        if (v < 8) v = 8;
        if (v > 512) v = 512;
        if (i < 2) i = 2;
        if (i > 256) i = 256;
        f[0] = (VkDeviceSize)v << 20; f[1] = (VkDeviceSize)i << 20;
    }
    return f[index ? 1 : 0];
}
/* (st1) PS3RECOMP_VK_ARENA_PREGROW (default 1; 0 = off): a slot's vertex / index / uniform arena doubled (until the
 * last frame's use is under 5/8 of it) when the slot comes round, idle, if the last frame used more than 5/8 of it --
 * the growth the mid-frame path would make later behind a submit-and-wait of the whole GPU (14-91 ms in the player's
 * play sessions; and the second frame after a load, the other slot's own overflow). The old buffer is freed at once:
 * it is this slot's alone (the other slot has its own arenas) and this slot's work has completed; a uniform arena a
 * kept descriptor set names gives those sets up, as vk_destroy_buffer does (s_vkill). */
static VkDeviceSize s_aw_use[3];          /* the last frame's use: vertex, index, uniform */
static unsigned long long s_aw_grown;
static int vk_arena_grow_on(void);
static __attribute__((noinline)) void vk_arena_pregrow(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_VK_ARENA_PREGROW"); on = !(e && *e == '0'); }
    if (!on || !vk_arena_grow_on()) return;
    vk_buffer* const bs[3] = { &s_batch.varena, &s_batch.iarena, &s_batch.uarena };
    static const VkDeviceSize cap[3] = { 512ull << 20, 256ull << 20, 1024ull << 20 };
    static const VkBufferUsageFlags us[3] = { VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT };
    static const char* const nm[3] = { "vertex", "index", "uniform" };
    for (int k = 0; k < 3; k++) {
        vk_buffer* b = bs[k];
        if (!b->buf || s_aw_use[k] * 8u <= b->size * 5u || b->size * 2u > cap[k]) continue;
        VkDeviceSize to = b->size * 2u;          /* doubled until the last frame's use is under 5/8 of it */
        while (s_aw_use[k] * 8u > to * 5u && to * 2u <= cap[k]) to *= 2u;
        vk_buffer nb; memset(&nb, 0, sizeof nb);
        if (vk_create_host_buffer(&nb, to, us[k]) || !nb.coherent) {
            if (nb.ptr) pvkUnmapMemory(s_vk.device, nb.mem);
            if (nb.buf) pvkDestroyBuffer(s_vk.device, nb.buf, NULL);
            if (nb.mem) pvkFreeMemory(s_vk.device, nb.mem, NULL);
            continue;
        }
        if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);
        pvkDestroyBuffer(s_vk.device, b->buf, NULL);
        if (b->r5ref) { s_vkill++; s_r5kn[2]++; } else s_r5kn[3]++;   /* (r8) R5: as vk_destroy_buffer */
        if (b->mem) pvkFreeMemory(s_vk.device, b->mem, NULL);
        if (s_aw_grown++ < 16)
            VK_LOG("batching: the %s arena grown ahead, idle: %llu -> %llu MB (the last frame used %llu MB)\n",
                   nm[k], (unsigned long long)(b->size >> 20), (unsigned long long)(nb.size >> 20),
                   (unsigned long long)(s_aw_use[k] >> 20));
        *b = nb;
    }
}

/* (freeze) The staging arena's first size. At 64 MB the first frame of the world
 * (644 textures, 64-72 MB of uploads in one batch) filled it, and a full arena
 * mid-batch is a submit-and-wait: 94-152 ms on top of that frame. 128 MB holds
 * it. PS3RECOMP_VK_STAGE_MB=64: the old size (16..1024). */
static int s_arena_spoon;   /* (render spoons 2) PS3_PC_ARENA_SPOON, defined with the batch arenas' sizes below */
static void vk_arena_sizes(void);
static VkDeviceSize vk_stage_floor(void)
{
    static VkDeviceSize v;
    if (!v) {
        const char* e = getenv("PS3RECOMP_VK_STAGE_MB");
        int mb = (e && *e) ? atoi(e) : 128;
        if (mb < 16) mb = 16;
        if (mb > 1024) mb = 1024;
        v = (VkDeviceSize)mb << 20;
    }
    return v;
}
/* `bytes` of transfer staging that lives until the batch completes: the
 * replacement for a temporary buffer created, used and destroyed per call.
 * Returns the offset into s_batch.sarena, or -1. May flush (before the
 * caller opens its recording, so callers reserve first). */
static int64_t vk_batch_stage(VkDeviceSize bytes)
{
    for (int pass = 0; pass < 2; pass++) {
        const VkDeviceSize o = (s_batch.scur + 15u) & ~(VkDeviceSize)15u;
        if (s_batch.sarena.buf && o + bytes <= s_batch.sarena.size) {
            s_batch.scur = o + bytes;
            return (int64_t)o;
        }
        if (pass) break;
        const int was_recording = s_batch.recording;   /* a full arena mid-batch, not a first use */
        if (s_arena_spoon < 0) vk_arena_sizes();
        if (s_batch.sarena.buf || s_arena_spoon == 0) vk_batch_flush();   /* (render spoons 2) a first one: no wait */
        if (vk_batch_arena_grow(&s_batch.sarena, bytes, was_recording, 1024ull << 20, vk_stage_floor(),
                                VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, "staging"))
            return -1;
    }
    return -1;
}

/* `bytes` of the GPU-local bounce arena, live until the batch completes (as
 * vk_batch_stage, for copies the host never touches). May flush. */
static int64_t vk_batch_gstage(VkDeviceSize bytes)
{
    for (int pass = 0; pass < 2; pass++) {
        const VkDeviceSize o = (s_batch.gcur + 255u) & ~(VkDeviceSize)255u;
        if (s_batch.garena.buf && o + bytes <= s_batch.garena.size) {
            s_batch.gcur = o + bytes;
            return (int64_t)o;
        }
        if (pass) break;
        const int was_recording = s_batch.recording;
        vk_batch_flush();
        const VkDeviceSize old = s_batch.garena.buf ? s_batch.garena.size : 0;
        const VkDeviceSize need = vk_arena_need(&s_batch.garena, bytes, was_recording, 512ull << 20, "GPU bounce");
        if (s_batch.garena.buf && s_batch.garena.size >= need) continue;
        /* [res] the depth decodes it bounces are s^2 larger: as many fit a batch as at 1x */
        VkDeviceSize size = s_batch.garena.size ? s_batch.garena.size * 2
                                                : ((VkDeviceSize)(64u << 20) * s_res.xn * s_res.q / (12u * s_res.xd));   /* [wide] x * y (q * q / 144 at 16:9) */
        while (size < need) size *= 2;
        vk_destroy_buffer(&s_batch.garena);
        if (vk_create_device_buffer(&s_batch.garena, size,
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&s_batch.garena);
            /* a refused growth: back to the old size, no more growing */
            if (need == bytes || !old || old < bytes) return -1;
            s_arena_grow_off = 1;
            if (vk_create_device_buffer(&s_batch.garena, old,
                                        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
                vk_destroy_buffer(&s_batch.garena);
                return -1;
            }
        }
    }
    return -1;
}

/* Destroy a framebuffer a recorded command may still use, once it cannot. */
static void vk_batch_retire_fb(VkFramebuffer fb)
{
    if (!fb) return;
    if (!s_batch.recording && !vk_fif_busy()) { pvkDestroyFramebuffer(s_vk.device, fb, NULL); return; }
    if (s_batch.n_dead_fb >= VK_BATCH_DEAD_FB) {
        rsx_lim_event(RSX_LIM_VK_DEAD_FB, 0, "released-framebuffer list full: the frame waits for the GPU");
        if (s_batch.recording) vk_batch_flush();   /* frees the list */
        else vk_fif_wait_other();
    }
    if ((s_batch.recording || vk_fif_busy()) && s_batch.n_dead_fb < VK_BATCH_DEAD_FB) {
        s_batch.dead_fb[s_batch.n_dead_fb++] = fb;
        if (s_batch.n_dead_fb > g_rsx_lim[RSX_LIM_VK_DEAD_FB].peak) { rsx_lim_cap(RSX_LIM_VK_DEAD_FB, VK_BATCH_DEAD_FB); rsx_lim_use(RSX_LIM_VK_DEAD_FB, s_batch.n_dead_fb); }
    }
    else pvkDestroyFramebuffer(s_vk.device, fb, NULL);
}

/* Order everything recorded before against everything after: within one
 * batch a draw may sample what an earlier draw rendered. */
/* (track C) PS3_RSX_BARBATCH (default on, off on AMD: an image barrier there may be what decompresses
 * DCC / HTILE, so AMD keeps every one). Every barrier here is ALL_COMMANDS -> ALL_COMMANDS with
 * MEMORY_WRITE -> MEMORY_READ|WRITE, and every one drains the GPU: the dock frame had ~430 of them between
 * its 63 passes (3.4 ms of 7.7 ms GPU time in the gaps). Left out, exactly:
 *  - a full barrier when this thread recorded nothing on this command buffer since the last full barrier
 *    (two in a row are one);
 *  - a GENERAL -> GENERAL image barrier right behind a full barrier (the full barrier's memory dependency
 *    already covers every image; a layout transition is always recorded);
 *  - the full + image barriers in front of a target copy (color snapshot) or a clear when everything
 *    recorded since the last full barrier is copies / clears of OTHER images (vk_bb_chain_ok): they cannot
 *    conflict, and the barrier before the first of them orders all of them after the work before it.
 * The next render pass, readback or anything else still gets its full barrier (there is work since). */
static _Thread_local struct { VkCommandBuffer cb; u32 seq, ncmd, nimg; VkImage img[32]; } t_bb;
static int s_bb_on = -2;
static int vk_bb_on(void)
{
    if (__builtin_expect(s_bb_on == -2, 0)) {
        int v = rsx_tc(TC_BARBATCH);
        if (v < 0) {   /* unset: on, but not on AMD */
            VkPhysicalDeviceProperties p;
            memset(&p, 0, sizeof p);
            if (s_vk.phys) pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
            v = p.vendorID != 0x1002u;
        }
        s_bb_on = v;
        fprintf(stderr, "[RSX vulkan] barriers the GPU does not need left out: %s (PS3_RSX_BARBATCH)\n", v ? "on" : "off");
    }
    return s_bb_on;
}
/* nothing recorded by this thread on the current command buffer since its last full barrier */
static inline int vk_bb_not_worker(void)
{
#ifdef _WIN32
    return !t_tq_worker;   /* the recording worker's own direct recording (the present) keeps every barrier */
#else
    return 1;
#endif
}
static inline int vk_bb_clean(void) { return t_bb.cb && t_bb.cb == s_vk.cmd && t_vk_cmd_seq == t_bb.seq && vk_bb_not_worker(); }
static void vk_bb_forget(void) { t_bb.cb = VK_NULL_HANDLE; t_bb.ncmd = t_bb.nimg = 0; }
/* Since this thread's last full barrier on this command buffer it recorded only copies / clears (one
 * command each), none of them of a or b. */
static int vk_bb_chain_ok(VkImage a, VkImage b)
{
    if (!vk_bb_on() || !vk_bb_not_worker() || !t_bb.cb || t_bb.cb != s_vk.cmd || t_vk_cmd_seq != t_bb.seq + t_bb.ncmd ||
        t_bb.nimg + 2u > 32u) return 0;
    for (u32 i = 0; i < t_bb.nimg; i++) if (t_bb.img[i] == a || (b && t_bb.img[i] == b)) return 0;
    return 1;
}
/* After the one command of a copy / clear of a (and b): it joins the chain, or the chain is over. */
static void vk_bb_chain_add2(VkImage a, VkImage b)
{
    if (!vk_bb_on() || !t_bb.cb || t_bb.cb != s_vk.cmd || t_vk_cmd_seq != t_bb.seq + t_bb.ncmd + 1u || t_bb.nimg + 2u > 32u) {
        if (t_bb.cb && t_vk_cmd_seq != t_bb.seq) t_bb.ncmd = 0xFFFF0000u;   /* broken: no chain until the next full barrier */
        return;
    }
    if (t_bb.ncmd) rsx_tc_count(TCC_BAR_CHAIN, 1);   /* it shared the barrier of the first */
    t_bb.img[t_bb.nimg++] = a;
    if (b) t_bb.img[t_bb.nimg++] = b;
    t_bb.ncmd++;
}
/* (small spoons 6) PS3_VK_BARSITE=1 also classifies every engine pass start against what the GPU wrote (pass
 * attachments) and sampled since the last full barrier: does the new pass need it? */
/* (small spoons 6) PS3_VK_PASSDEP (default 1; 0 = every engine pass start behind a full barrier, as before): the
 * engine surfaces the GPU wrote (pass attachments) and sampled (every engine draw's textures) since the last full
 * barrier, as epoch stamps per object. An engine pass start that samples nothing written since, draws into nothing
 * written or sampled since, with nothing else recorded since (t_vk_other) on the same command buffer, needs no
 * barrier: the last full barrier already ordered everything it touches. Measured in flight: ~46 of ~75 pass starts a
 * frame, each a whole-GPU drain (ALL_COMMANDS -> ALL_COMMANDS). */
#define VK_HZ_N 8192
static u32 s_hz_ws[VK_HZ_N], s_hz_rs[VK_HZ_N], s_hz_ep = 1;
static VkCommandBuffer s_hz_cb;      /* the command buffer of the last full barrier */
static u32 s_hz_gen, s_hz_bar_gen;   /* frames (vk_fif_advance): a full barrier per frame at least */
static u32 s_hz_other_ref; static const u32* s_hz_other_thr;
static int s_hz_on = -1;
static u64 s_hz_n[8];   /* pass starts: total, samples a written image, attachments written before, attachments sampled before, independent, same framebuffer, barriers left out, other work since */
static inline void hz_mark_ref(void) { s_hz_other_ref = t_vk_other; s_hz_other_thr = &t_vk_other; }
/* (night 2026-12-01, small spoons 8) PS3_VK_HZ_STAMP (default 1): a clear or a colour snapshot of an engine surface
 * records its own full barrier first (unless chained), so right after it the only work not ordered is that one
 * command on known surfaces: they are stamped (written / sampled since the barrier) and the blanket "other work"
 * mark is taken back -- a later pass start that touches none of them needs no barrier of its own. Measured in
 * flight: ~11 of the ~22 pass starts a frame that only "other work" held behind a full barrier were these. */
static int s_hz_stamp = -1;
static inline void hz_stamp_after(int chained, u32 wrote, u32 read)
{
    if (__builtin_expect(s_hz_stamp < 0, 0)) {
        const char* e = getenv("PS3_VK_HZ_STAMP"); s_hz_stamp = !(e && *e == '0');
        fprintf(stderr, "[RSX vulkan] clears and colour snapshots stamp their surfaces instead of blocking the next pass start: %s (PS3_VK_HZ_STAMP)\n",
                s_hz_stamp ? "on" : "off");
    }
    if (!s_hz_stamp || s_hz_on <= 0 || chained || !s_batch.recording) return;
    if (s_hz_other_thr != &t_vk_other || s_hz_other_ref + 1u != t_vk_other || s_hz_cb != s_vk.cmd) return;   /* more than this one */
    if (!wrote || wrote >= VK_HZ_N || read >= VK_HZ_N) return;
    s_hz_ws[wrote] = s_hz_ep;
    if (read) s_hz_rs[read] = s_hz_ep;
    hz_mark_ref();
}
/* (night 2026-12-01) PS3_VK_BARSITE: pass starts kept behind a full barrier ONLY by other work, by the line that
 * recorded the last of it */
static struct { int line; u64 n; } s_oline[32];
static void vk_oline_note(int line)
{
    for (int i = 0; i < 32; i++) {
        if (s_oline[i].line == line) { s_oline[i].n++; return; }
        if (!s_oline[i].line) { s_oline[i].line = line; s_oline[i].n = 1; return; }
    }
}
/* (small spoons 6) PS3_VK_BARSITE=1: full barriers recorded per frame by call site (every ~5 s, from the present) */
static int s_bsite_on = -1;
static struct { const char* f; int line; u64 n; } s_bsite[64];
static u64 s_bsite_frames;
static void vk_bsite_note(const char* f, int line)
{
    for (int i = 0; i < 64; i++) {
        if (s_bsite[i].f == f && s_bsite[i].line == line) { s_bsite[i].n++; return; }
        if (!s_bsite[i].f) { s_bsite[i].f = f; s_bsite[i].line = line; s_bsite[i].n = 1; return; }
    }
}
static void vk_bsite_frame(void)
{
    if (__builtin_expect(s_bsite_on < 0, 0)) { const char* e = getenv("PS3_VK_BARSITE"); s_bsite_on = e && *e == '1'; }
    if (s_bsite_on <= 0) return;
    if (++s_bsite_frames % 1200u) return;
    char b[1600]; int o = snprintf(b, sizeof b, "[vk-barsite] full barriers per frame by site:");
    for (int i = 0; i < 64 && s_bsite[i].f && o < (int)sizeof b - 40; i++) {
        const char* f = s_bsite[i].f; const char* q = f;
        for (const char* c = f; *c; c++) if (*c == '/' || *c == 92) q = c + 1;
        if (s_bsite[i].n) o += snprintf(b + o, sizeof b - o, " %s:%d %.1f", q, s_bsite[i].line, s_bsite[i].n / 1200.0);
        s_bsite[i].n = 0;
    }
    fprintf(stderr, "%s\n", b);
    const double f = 1200.0;
    fprintf(stderr, "[vk-barsite] engine pass starts per frame %.1f: sample an image written since the last full barrier %.1f,"
                    " draw into one written since %.1f, draw into one sampled since %.1f, independent %.1f; same framebuffer as the last %.1f\n",
            s_hz_n[0] / f, s_hz_n[1] / f, s_hz_n[2] / f, s_hz_n[3] / f, s_hz_n[4] / f, s_hz_n[5] / f);
    fprintf(stderr, "[vk-barsite] PS3_VK_PASSDEP: full barriers left out %.1f a frame; pass starts after other work %.1f\n", s_hz_n[6] / f, s_hz_n[7] / f);
    {
        char ob[600]; int oo = snprintf(ob, sizeof ob, "[vk-barsite] kept only by other work, by the line of the last one:");
        for (int i = 0; i < 32 && s_oline[i].line && oo < (int)sizeof ob - 24; i++) {
            if (s_oline[i].n) oo += snprintf(ob + oo, sizeof ob - oo, " %d:%.1f", s_oline[i].line, s_oline[i].n / f);
            s_oline[i].n = 0;
        }
        fprintf(stderr, "%s\n", ob);
    }
    memset(s_hz_n, 0, sizeof s_hz_n);
}
static void vk_barrier_all_at(const char* file, int line)
{
    if (vk_bb_on() && vk_bb_clean()) { rsx_tc_count(TCC_BAR_FULL_SKIP, 1); return; }
    if (__builtin_expect(s_bsite_on < 0, 0)) { const char* e = getenv("PS3_VK_BARSITE"); s_bsite_on = e && *e == '1'; }
    if (s_bsite_on > 0) vk_bsite_note(file, line);
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    rsx_tc_count(TCC_BAR_FULL, 1);
    if (vk_bb_on()) { t_bb.cb = s_vk.cmd; t_bb.seq = t_vk_cmd_seq; t_bb.ncmd = t_bb.nimg = 0; }
    if (++s_hz_ep == 0) { memset(s_hz_ws, 0, sizeof s_hz_ws); memset(s_hz_rs, 0, sizeof s_hz_rs); s_hz_ep = 1; }   /* a new epoch: nothing written / sampled since */
    s_hz_cb = s_vk.cmd; s_hz_bar_gen = s_hz_gen; hz_mark_ref();
}
#define vk_barrier_all() vk_barrier_all_at(__FILE__, __LINE__)

/* Order this command buffer's use of an image after everything submitted
 * before it; from UNDEFINED it is also the one-time move to GENERAL. */
static void vk_barrier_image(VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout)
{
    if (old_layout == VK_IMAGE_LAYOUT_GENERAL && vk_bb_on() && vk_bb_clean()) { rsx_tc_count(TCC_BAR_IMG_SKIP, 1); return; }
    rsx_tc_count(TCC_BAR_IMG, 1);
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = old_layout, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* ---------------------------------------------------------------------------
 * Texture unit 0
 * -------------------------------------------------------------------------*/
static void vk_write_texture_descriptor(void)
{
    VkDescriptorImageInfo ii = { .sampler = s_vk.sampler,
                                 .imageView = s_vk.tex_ready[0] ? s_vk.tex[0].view
                                                                : s_vk.dummy.view,
                                 .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .dstSet = s_vk.desc_set, .dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = &ii };
    pvkUpdateDescriptorSets(s_vk.device, 1, &w, 0, NULL);
}

/* Replace *dst with an RGBA8 image of `nlv` levels: level m is lw[m] x lh[m]
 * texels, tightly packed, the levels one after another in `rgba`. */
static int vk_upload_texture_levels(vk_image* dst, const u8* rgba,
                                    const u32* lw, const u32* lh, u32 nlv)
{
    VkBufferImageCopy regions[RSX_MAX_TEXTURE_LEVELS];
    if (!nlv || nlv > RSX_MAX_TEXTURE_LEVELS) return -1;
    VkDeviceSize total = 0;
    for (u32 m = 0; m < nlv; m++) {
        regions[m] = (VkBufferImageCopy){
            .bufferOffset = total,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1 },
            .imageExtent = { lw[m], lh[m], 1 },
        };
        total += (VkDeviceSize)lw[m] * lh[m] * 4u;
    }
    vk_buffer staging = {0};
    if (vk_create_host_buffer(&staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !staging.coherent) {
        vk_destroy_buffer(&staging); return -1;
    }
    memcpy(staging.ptr, rgba, (size_t)total);

    vk_image fresh = {0};
    if (vk_create_image_levels(&fresh, VK_FORMAT_R8G8B8A8_UNORM, lw[0], lh[0], nlv,
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&fresh); vk_destroy_buffer(&staging); return -1;
    }
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(fresh.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        pvkCmdCopyBufferToImage(s_vk.cmd, staging.buf, fresh.img, VK_IMAGE_LAYOUT_GENERAL,
                                nlv, regions);
        rc = vk_submit_and_wait();
    }
    vk_destroy_buffer(&staging);
    if (rc) { vk_destroy_image(&fresh); return -1; }

    vk_destroy_image(dst);          /* idle: every submission is waited on */
    *dst = fresh;
    return 0;
}

static int vk_upload_texture(vk_image* dst, const u8* rgba, u32 w, u32 h)
{
    return vk_upload_texture_levels(dst, rgba, &w, &h, 1);
}

/* NV4097_SET_TEXTURE_ADDRESS wrap field, one per axis -- the table the Metal
 * backend and the live draw engine use: 1 WRAP, 2 MIRROR, 3 CLAMP_TO_EDGE,
 * 4 BORDER, 5 CLAMP, 6..8 MIRROR_ONCE. Vulkan 1.0 has MIRROR_CLAMP_TO_EDGE
 * only behind an extension, so the MIRROR_ONCE family clamps to edge here --
 * exact for texcoords in [0,1], the mirrored half is what is lost. */
static VkSamplerAddressMode vk_gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 9:  case 10:                       /* vk_eng_wrap_border's opaque black / white BORDER */
             return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;      /* 3, 5..8, unset */
    }
}

/* A unit's sampler from its registers, decoded as the Metal backend's
 * samp_slot_for does: SET_TEXTURE_FILTER min at [18:16] (1 NEAREST,
 * 2 LINEAR, 3..6 the four nearest/linear x nearest/linear-mip pairs), mag at
 * [26:24]; SET_TEXTURE_CONTROL0 max LOD at [18:7], min LOD at [30:19], 4.8
 * fixed point. The LOD bias (FILTER [12:0]) is not applied, as in Metal.
 * VK_NULL_HANDLE on failure: the caller falls back to `sampler`. */
static VkSampler vk_unit_sampler(const rsx_texture_state* t)
{
    const u32 minf = (t->filter >> 16) & 7u, magf = (t->filter >> 24) & 7u;
    const u32 lod  = (t->control0 >> 7) & 0xFFFFFFu;       /* max then min LOD */
    const u64 key  = (u64)minf | ((u64)magf << 3)
                   | ((u64)(t->address & 0x000F0F0Fu) << 6) | ((u64)lod << 26);
    for (u32 i = 0; i < s_vk.samp_count; i++)
        if (s_vk.samp_cache[i].key == key) return s_vk.samp_cache[i].s;
    if (s_vk.samp_count >= VK_SAMPLER_CACHE) return VK_NULL_HANDLE;

    const int mip_present = (minf >= 3);
    const int mip_linear  = (minf == 5 || minf == 6);
    /* A min filter with no mip term samples level 0 only: pin the range. */
    const float min_lod = (float)((t->control0 >> 19) & 0xFFFu) / 256.0f;
    float max_lod = mip_present ? (float)((t->control0 >> 7) & 0xFFFu) / 256.0f : 0.0f;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (magf == 2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = (minf == 2 || minf == 4 || minf == 6) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(t->address),
        .addressModeV = vk_gcm_wrap(t->address >> 8),
        .addressModeW = vk_gcm_wrap(t->address >> 16),
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
    };
    VkSampler smp = VK_NULL_HANDLE;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return VK_NULL_HANDLE;
    s_vk.samp_cache[s_vk.samp_count].key = key;
    s_vk.samp_cache[s_vk.samp_count].s   = smp;
    s_vk.samp_count++;
    return smp;
}

/* One level of a guest texture into tightly packed RGBA8, with the null
 * backend's decode (rsx_null_backend.c, nullsw_bind_texture): formats that
 * decode to fewer than four bytes are splayed, alpha forced opaque. */
static int vk_decode_level_rgba8(u8* dst, const u8* src, u32 w, u32 h,
                                 const rsx_tex_layout* tl)
{
    const u32 pitch = w * 4u;
    if (tl->fmt == RSX_TEXFMT_R8G8B8A8) {
        rsx_texture_decode(dst, pitch, src, w, h, tl, rsx_texture_argb_is_rgba());
        return 0;
    }
    const u32 srcp = tl->row_bytes;
    u8* tmp = (u8*)malloc((size_t)srcp * h);
    if (!tmp) return -1;
    rsx_texture_decode(tmp, srcp, src, w, h, tl, 0);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* sp = tmp + (size_t)y * srcp + (size_t)x * tl->bytes_per_texel;
            u8* dp = dst + (size_t)y * pitch + (size_t)x * 4u;
            dp[0] = sp[0];
            dp[1] = tl->bytes_per_texel > 1 ? sp[1] : sp[0];
            dp[2] = tl->bytes_per_texel > 2 ? sp[2] : sp[0];
            dp[3] = 255;
        }
    free(tmp);
    return 0;
}

/* Unit `unit` has nothing usable bound. The fallback path's descriptor only
 * ever shows unit 0, so only that one needs rewriting. */
static void vk_tex_off(u32 unit)
{
    s_vk.tex_ready[unit] = 0;
    s_vk.tex_sampler[unit] = VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* Same decode as the headless null backend (rsx_null_backend.c,
 * nullsw_bind_texture), so both backends sample identical texels. */
static void vk_cb_bind_texture(void* ud, u32 unit, const rsx_texture_state* t)
{
    (void)ud;
    if (unit >= RSX_MAX_TEXTURES || !t || !s_vk.device) return;
    if (!(t->control0 & 0x80000000u) || !t->offset) { vk_tex_off(unit); return; }

    u32 w = (t->image_rect >> 16) & 0xFFFFu;
    u32 h =  t->image_rect        & 0xFFFFu;
    if (!w || !h || w > 4096u || h > 4096u) { vk_tex_off(unit); return; }

    u32 ea = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
    if (!vm_base || ea == 0xFFFFFFFFu) { vk_tex_off(unit); return; }
    const u32 fmt = (t->format >> 8) & 0xFFu;

    /* The whole mip chain, as the Metal backend reads it: SET_TEXTURE_FORMAT's
     * level count above bit 15 and SET_TEXTURE_CONTROL3's row pitch, laid out
     * by the shared rsx_texture_mip_chain() (which clamps the count to what
     * the dimensions allow). Cube maps are not handled yet: face 0 only. */
    const u32 levels    = (t->format >> 16) & 0xFFFFu;
    const u32 row_pitch = t->control3 & 0xFFFFFu;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, row_pitch, lv);
    if (!nlv || lv[0].tl.compressed) { vk_tex_off(unit); return; }   /* no BC path yet */

    size_t total = 0, off[RSX_MAX_TEXTURE_LEVELS];
    u32 lw[RSX_MAX_TEXTURE_LEVELS], lh[RSX_MAX_TEXTURE_LEVELS];
    for (u32 m = 0; m < nlv; m++) {
        off[m] = total;
        lw[m] = lv[m].w; lh[m] = lv[m].h;
        total += (size_t)lv[m].w * lv[m].h * 4u;
    }
    u8* buf = (u8*)malloc(total);
    if (!buf) { vk_tex_off(unit); return; }
    for (u32 m = 0; m < nlv; m++)
        if (vk_decode_level_rgba8(buf + off[m], vm_base + ea + lv[m].offset,
                                  lv[m].w, lv[m].h, &lv[m].tl)) {
            free(buf); vk_tex_off(unit); return;
        }
    s_vk.tex_ready[unit] = vk_upload_texture_levels(&s_vk.tex[unit], buf, lw, lh, nlv) == 0;
    free(buf);
    s_vk.tex_sampler[unit] = s_vk.tex_ready[unit] ? vk_unit_sampler(t) : VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* ---------------------------------------------------------------------------
 * Disk caches: translated SPIR-V and the driver's pipeline cache
 *
 * Every run used to translate each guest shader HLSL -> SPIR-V through
 * glslang and have the driver build every pipeline from nothing: the long
 * black screen at a level load, and the hitch the first time an effect
 * appears. Both now persist, in one directory:
 *
 *   <key>.spv      one shader, exactly as glslang wrote it. The key is 128
 *                  bits -- FNV-1a under two seeds -- of VK_SC_VERSION, the
 *                  translator fingerprint (below), the fragcoord knob the
 *                  translator reads, the stage and the whole HLSL text. A hit
 *                  skips glslang. A file is used only if it is whole words,
 *                  starts with the SPIR-V magic and its instruction stream
 *                  ends exactly on an OpFunctionEnd, as every module glslang
 *                  writes does; anything else is a miss and is rewritten.
 *   pipelines.bin  the VkPipelineCache every vkCreateGraphicsPipelines goes
 *                  through, behind a 32-byte header of our own (magic, size,
 *                  hash). The driver's header in it -- vendor, device, cache
 *                  UUID -- is checked here before the driver sees the data,
 *                  as not every driver checks it: another GPU or a driver
 *                  update starts an empty cache. Saved at shutdown, after
 *                  every VK_SC_SAVE_EVERY new pipelines (at most every 2 s),
 *                  and at the first present 2 s after the last new one --
 *                  the game is usually killed rather than closed. A save
 *                  whose bytes match the file is not written.
 *
 * Every file is written under a temporary name and renamed over the old one,
 * so a killed process never leaves a torn file. Nothing is evicted: delete
 * the directory to start again.
 *
 * VK_SC_VERSION is in every key: bump it when the HLSL -> SPIR-V translation
 * changes in a way the fingerprint cannot see. The fingerprint is the SPIR-V
 * of two small canary shaders, translated once per run before the first
 * lookup: a glslang update, or a change to the translator's options (Y flip,
 * binding shifts, the fragcoord preamble), changes it and with it every key.
 *
 *   PS3RECOMP_VK_SHADER_CACHE=<dir>  the directory, created as needed. Default
 *       %LOCALAPPDATA%\ps3recomp\shader_cache\<title> on Windows, else
 *       ${XDG_CACHE_HOME:-$HOME/.cache}/ps3recomp/shader_cache/<title>, where
 *       <title> is the window title with anything but [A-Za-z0-9_-] as '_'.
 *   PS3RECOMP_VK_SHADER_CACHE=0      off: every shader and pipeline is built
 *       from scratch, exactly as before.
 *   PS3RECOMP_VK_SHADER_CACHE_STATS=1  the stats line at every pipeline-cache
 *       save; by default at most once per VK_SC_STATS_EVERY shaders and
 *       pipelines, and at shutdown.
 *
 * PS3_FTRACE spans, kind PS3_FT_COMPILE: who 1/2 a vertex/fragment shader
 * (SPIR-V, then vkCreateShaderModule), a = 1 built, b = 1 from the disk
 * cache; who 3 one vkCreateGraphicsPipelines, a = 1 built, b = 0 engine,
 * 1 guest, 2 fallback, 3 full-screen pass; who 5 a pipeline-cache save,
 * a = KB written (0: unchanged or failed), b = 0 periodic, 1 idle, 2 shutdown.
 * -------------------------------------------------------------------------*/
#define VK_SC_VERSION      "ps3recomp-vk-spirv-2"   /* bump: the translation changed (2: one binding per unit) */
#define VK_SC_PATH         1024u
#define VK_SC_SAVE_EVERY   64u
#define VK_SC_SAVE_GAP_NS  2000000000ull     /* periodic saves at most this often   */
#define VK_SC_IDLE_NS      2000000000ull     /* idle save: no new pipeline this long */
#define VK_SC_STATS_EVERY  64ull
#define VK_SC_SEED_A       14695981039346656037ull   /* the FNV-1a offset basis */
#define VK_SC_SEED_B       0x9E3779B97F4A7C15ull
#define VK_SC_PC_MAGIC     "PS3RVKPC"
#define VK_SC_PC_HEADER    32u
#ifdef _WIN32
#define VK_SC_SEP '\\'
#else
#define VK_SC_SEP '/'
#endif

static u64 vk_fnv1a64(const void* d, size_t n, u64 h);   /* guest programs */

/* -- shader cache: pure helpers (no Vulkan, no backend state) -- */
typedef struct { u64 a, b; } vk_sc_key;

static void vk_sc_key_add(vk_sc_key* k, const void* d, size_t n)
{
    k->a = vk_fnv1a64(d, n, k->a);
    k->b = vk_fnv1a64(d, n, k->b);
}

static vk_sc_key vk_sc_spv_key(const char* version, u64 fingerprint, u32 frag_rcp,
                               int stage, const char* text)
{
    vk_sc_key k = { VK_SC_SEED_A, VK_SC_SEED_B };
    const u32 st = (u32)stage;
    const size_t n = strlen(text);
    const u64 len = (u64)n;
    vk_sc_key_add(&k, version, strlen(version) + 1u);
    vk_sc_key_add(&k, &fingerprint, sizeof fingerprint);
    vk_sc_key_add(&k, &frag_rcp, sizeof frag_rcp);
    vk_sc_key_add(&k, &st, sizeof st);
    vk_sc_key_add(&k, &len, sizeof len);
    vk_sc_key_add(&k, text, n);
    return k;
}

/* <dir><sep><name>; -1 if it does not fit. */
static int vk_sc_join(char* out, size_t cap, const char* dir, const char* name)
{
    const int r = snprintf(out, cap, "%s%c%s", dir, VK_SC_SEP, name);
    return (r < 0 || (size_t)r >= cap) ? -1 : 0;
}

static int vk_sc_spv_path(char* out, size_t cap, const char* dir, vk_sc_key k)
{
    char name[48];
    snprintf(name, sizeof name, "%016llx%016llx.spv", (unsigned long long)k.a,
             (unsigned long long)k.b);
    return vk_sc_join(out, cap, dir, name);
}

/* `title` as one path component: [A-Za-z0-9_-] kept, anything else '_', at
 * most 48 characters, "default" when there is nothing. */
static void vk_sc_component(const char* title, char* out, size_t cap)
{
    size_t n = 0;
    for (const char* p = title; p && *p && n + 1u < cap && n < 48u; p++) {
        const char c = *p;
        const int keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_' || c == '-';
        out[n++] = keep ? c : '_';
    }
    out[n] = 0;
    if (!n) snprintf(out, cap, "default");
}

/* The cache directory: `env` (PS3RECOMP_VK_SHADER_CACHE) when set, without
 * trailing separators, else the per-user default for `title`. -1 when there
 * is neither (no LOCALAPPDATA / HOME) or it does not fit. */
static int vk_sc_choose_dir(const char* env, const char* title, char* out, size_t cap)
{
    out[0] = 0;
    int r;
    if (env && *env) {
        r = snprintf(out, cap, "%s", env);
        if (r < 0 || (size_t)r >= cap) return -1;
        size_t n = (size_t)r;
        while (n > 1u && (out[n - 1u] == '/' || out[n - 1u] == '\\') && out[n - 2u] != ':')
            out[--n] = 0;
        return 0;
    }
    char comp[64];
    vk_sc_component(title, comp, sizeof comp);
#ifdef _WIN32
    const char* base = getenv("LOCALAPPDATA");
    if (!base || !*base) return -1;
    r = snprintf(out, cap, "%s\\ps3recomp\\shader_cache\\%s", base, comp);
#else
    const char* xdg = getenv("XDG_CACHE_HOME");
    const char* home = getenv("HOME");
    if (xdg && *xdg)        r = snprintf(out, cap, "%s/ps3recomp/shader_cache/%s", xdg, comp);
    else if (home && *home) r = snprintf(out, cap, "%s/.cache/ps3recomp/shader_cache/%s", home, comp);
    else                    return -1;
#endif
    if (r < 0 || (size_t)r >= cap) { out[0] = 0; return -1; }
    return 0;
}

static int vk_sc_is_dir(const char* p)
{
#ifdef _WIN32
    const DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static void vk_sc_mkdir(const char* p)
{
#ifdef _WIN32
    CreateDirectoryA(p, NULL);              /* exists or fails: is_dir decides */
#else
    mkdir(p, 0755);
#endif
}

/* mkdir -p: every prefix ending before a separator, then the whole path. */
static int vk_sc_make_dirs(char* path)
{
    for (char* q = path + 1; *q; q++) {
        if ((*q != '/' && *q != '\\') || q[-1] == ':' || q[-1] == '/' || q[-1] == '\\')
            continue;
        const char c = *q;
        *q = 0;
        vk_sc_mkdir(path);
        *q = c;
    }
    vk_sc_mkdir(path);
    return vk_sc_is_dir(path) ? 0 : -1;
}

static unsigned long vk_sc_pid(void)
{
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    const pid_t p = getpid();
    return (unsigned long)p;
#endif
}

/* `head` then `body` into `path`, through <path>.<pid>.tmp and a rename over
 * it: a reader sees the old file or the whole new one, never a torn one. */
static int vk_sc_write_file(const char* path, const void* head, size_t nhead,
                            const void* body, size_t nbody)
{
    char tmp[VK_SC_PATH];
    const int r = snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, vk_sc_pid());
    if (r < 0 || (size_t)r >= sizeof tmp) return -1;
    FILE* f = fopen(tmp, "wb");
    if (!f) return -1;
    int ok = (!nhead || fwrite(head, 1, nhead, f) == nhead) &&
             (!nbody || fwrite(body, 1, nbody, f) == nbody);
    if (fclose(f) != 0) ok = 0;
#ifdef _WIN32
    if (ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) return 0;
#else
    if (ok && rename(tmp, path) == 0) return 0;
#endif
    remove(tmp);
    return -1;
}

/* The whole of `path` into buf[0, cap): 0 and its size, or -1 when it is
 * missing, unreadable or larger than cap. */
static int vk_sc_read_into(const char* path, void* buf, size_t cap, size_t* got)
{
    *got = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    const size_t n = fread(buf, 1, cap, f);
    const int bad = ferror(f) || (n == cap && fgetc(f) != EOF);
    fclose(f);
    if (bad) return -1;
    *got = n;
    return 0;
}

/* The whole of `path` in a malloc'd buffer (NULL when missing, empty or
 * unreadable). */
static u8* vk_sc_read_all(const char* path, size_t* size)
{
    *size = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    long end = -1;
    if (fseek(f, 0, SEEK_END) == 0) end = ftell(f);
    u8* buf = (end > 0 && fseek(f, 0, SEEK_SET) == 0) ? (u8*)malloc((size_t)end) : NULL;
    if (buf && fread(buf, 1, (size_t)end, f) != (size_t)end) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) *size = (size_t)end;
    return buf;
}

/* Worth handing to vkCreateShaderModule: whole words, the SPIR-V magic, a
 * header with an id bound, instructions that tile the rest exactly and end
 * on OpFunctionEnd, and every function an OpEntryPoint or OpFunctionCall
 * names defined -- glslang's HLSL output is a `main` wrapper plus `@main`,
 * so a file cut just after the first of them is refused too. */
static int vk_sc_spirv_ok(const u32* w, size_t bytes)
{
    if (bytes % 4u || bytes < 24u) return 0;
    const size_t n = bytes / 4u;
    if (w[0] != 0x07230203u || w[3] == 0u || w[4] != 0u) return 0;
    u32 fn[64], nfn = 0, last = 0;
    int all_fn = 1;
    for (size_t i = 5; i < n;) {
        const u32 wc = w[i] >> 16;
        if (wc == 0u || wc > n - i) return 0;
        last = w[i] & 0xFFFFu;
        if (last == 54u && wc >= 3u) {       /* OpFunction: result id in word 2 */
            if (nfn < 64u) fn[nfn++] = w[i + 2];
            else           all_fn = 0;       /* too many to check: structure only */
        }
        i += wc;
    }
    if (last != 56u) return 0;               /* OpFunctionEnd */
    for (size_t i = 5; all_fn && i < n; i += w[i] >> 16) {
        const u32 op = w[i] & 0xFFFFu, wc = w[i] >> 16;
        u32 target;
        if (op == 15u && wc >= 3u)      target = w[i + 2];   /* OpEntryPoint    */
        else if (op == 57u && wc >= 4u) target = w[i + 3];   /* OpFunctionCall  */
        else continue;
        u32 k = 0;
        while (k < nfn && fn[k] != target) k++;
        if (k == nfn) return 0;
    }
    return 1;
}

/* pipelines.bin: our header -- VK_SC_PC_MAGIC, format u32 1, u32 0, data
 * bytes u64, vk_sc_blob_hash u64, all little-endian -- then the bytes
 * vkGetPipelineCacheData returned. The hash takes eight bytes a step: the
 * blob can be tens of MB and is hashed at every save. */
static u64 vk_sc_blob_hash(const u8* p, size_t n)
{
    u64 h = VK_SC_SEED_A ^ (u64)n;
    size_t i = 0;
    for (; i + 8u <= n; i += 8u) {
        u64 v;
        memcpy(&v, p + i, sizeof v);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    h ^= h >> 32;
    h *= 0xD6E8FEB86659FD93ull;
    h ^= h >> 32;
    return h;
}

static u32 vk_sc_le32(const u8* p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 vk_sc_le64(const u8* p)
{
    return (u64)vk_sc_le32(p) | ((u64)vk_sc_le32(p + 4) << 32);
}

static void vk_sc_put_le64(u8* p, u64 v)
{
    for (u32 i = 0; i < 8u; i++) p[i] = (u8)(v >> (8u * i));
}

static void vk_sc_pc_header(u8* out, size_t n, u64 hash)
{
    memset(out, 0, VK_SC_PC_HEADER);
    memcpy(out, VK_SC_PC_MAGIC, 8);
    out[8] = 1;                                         /* format 1 */
    vk_sc_put_le64(out + 16, (u64)n);
    vk_sc_put_le64(out + 24, hash);
}

/* The driver data inside a pipelines.bin image, or NULL and *why. The second
 * half reads the VkPipelineCacheHeaderVersionOne the driver wrote first:
 * header size, version 1, vendor, device, pipelineCacheUUID. */
static const u8* vk_sc_pc_unwrap(const u8* file, size_t size, u32 vendor, u32 device,
                                 const u8* uuid, size_t* n, const char** why)
{
    *n = 0;
    if (size < VK_SC_PC_HEADER || memcmp(file, VK_SC_PC_MAGIC, 8) != 0 ||
        vk_sc_le32(file + 8) != 1u) {
        *why = "ignored, not a pipeline cache file"; return NULL;
    }
    const u64 len = vk_sc_le64(file + 16);
    if (len != (u64)(size - VK_SC_PC_HEADER)) { *why = "ignored, cut short"; return NULL; }
    const u8* data = file + VK_SC_PC_HEADER;
    if (vk_sc_blob_hash(data, (size_t)len) != vk_sc_le64(file + 24)) {
        *why = "ignored, damaged (hash mismatch)"; return NULL;
    }
    if (len < 32u || vk_sc_le32(data) < 32u || vk_sc_le32(data) > len ||
        vk_sc_le32(data + 4) != 1u) {
        *why = "ignored, no driver header"; return NULL;
    }
    if (vk_sc_le32(data + 8) != vendor || vk_sc_le32(data + 12) != device ||
        memcmp(data + 16, uuid, 16) != 0) {
        *why = "ignored, made by another GPU or driver"; return NULL;
    }
    *n = (size_t)len;
    return data;
}
/* -- end of the pure helpers -- */

/* Two shaders shaped like the decompilers' output, translated once per run:
 * their SPIR-V is the translator fingerprint. The vertex one exercises the Y
 * flip, the fragment one the texture/sampler binding shifts and the
 * fragcoord preamble. */
static const char kVkScCanaryVS[] =
    "cbuffer VPConst : register(b0) { float4 vc[4]; };\n"
    "struct VSInput { float4 a0:ATTR0; float4 a8:ATTR8; };\n"
    "struct VSOutput { float4 pos:SV_Position; float4 tc0:TEXCOORD0; };\n"
    "VSOutput main(VSInput i) {\n"
    "    VSOutput o;\n"
    "    o.pos = float4(dot(i.a0, vc[0]), dot(i.a0, vc[1]), dot(i.a0, vc[2]), dot(i.a0, vc[3]));\n"
    "    o.tc0 = i.a8;\n"
    "    return o;\n"
    "}\n";
static const char kVkScCanaryFS[] =
    "Texture2D    rsx_tex[16] : register(t0);\n"
    "SamplerState rsx_samp[16] : register(s0);\n"
    "cbuffer PSConstants : register(b1) { float4 pc[2]; };\n"
    "struct PSInput { float4 wpos:SV_Position; float4 tc0:TEXCOORD0; };\n"
    "float4 main(PSInput i) : SV_Target0 {\n"
    "#ifdef RSX_FRAGCOORD_W_IS_RCP\n"
    "    float w = 1.0 / i.wpos.w;\n"
    "#else\n"
    "    float w = i.wpos.w;\n"
    "#endif\n"
    "    return rsx_tex[2].Sample(rsx_samp[2], i.tc0.xy) * pc[0] * w;\n"
    "}\n";

static struct {
    int             on;                  /* the directory is usable                 */
    int             fp_done;             /* fingerprint taken (or given up)         */
    int             stats_all;           /* PS3RECOMP_VK_SHADER_CACHE_STATS         */
    u32             frag_rcp;            /* PS3RECOMP_FRAGCOORD_W, as the translator reads it */
    u32             pc_new;              /* pipelines created since the last save   */
    u32             warned;              /* 1 a write failed, 2 unstorable SPIR-V   */
    u64             fp;                  /* translator fingerprint, 0 if none       */
    VkPipelineCache pc;
    u64             pc_hash, pc_size;    /* what pipelines.bin holds                */
    u64             pc_last_new, pc_last_save;   /* ps3_ft_now()                    */
    unsigned long long hits, misses, rejected, stored, spv_ns, fp_ns;
    unsigned long long pipes, pipe_ns, saves, save_ns, stats_at;
    char            dir[VK_SC_PATH];
} s_sc;

static void vk_sc_fingerprint(u32* words, u32 max_words)
{
    s_sc.fp_done = 1;
    const u64 t0 = ps3_ft_now();
    u64 h = VK_SC_SEED_A;
    for (int s = 0; s < 2; s++) {
        char log[512];
        u32 n = 0;
        if (rsx_hlsl_to_spirv(s ? kVkScCanaryFS : kVkScCanaryVS,
                              s ? RSX_SHADER_STAGE_FRAGMENT : RSX_SHADER_STAGE_VERTEX,
                              words, max_words, &n, log, sizeof log) || !n) {
            VK_LOG("shader cache: the %s canary does not translate (%s) -- keyed on "
                   VK_SC_VERSION " alone\n", s ? "fragment" : "vertex", log);
            return;
        }
        h = vk_fnv1a64(words, (size_t)n * 4u, h);
    }
    s_sc.fp = h;
    s_sc.fp_ns = ps3_ft_now() - t0;
    VK_LOG("shader cache: translator fingerprint %016llx (%.1f ms)\n",
           (unsigned long long)h, (double)s_sc.fp_ns / 1e6);
}

/* rsx_hlsl_to_spirv through the disk cache: the same arguments and result,
 * and *from_disk = 1 when the SPIR-V came from a file and glslang never ran. */
/* The fragment decompiler declares its units either as one array
 * ("Texture2D    rsx_tex[16] : register(t0);", "SamplerState rsx_samp[16] :
 * register(s0);", used as rsx_tex[N] / rsx_samp[N] with literal N) or, when a
 * unit is a cube or a volume, one by one ("rsx_texN : register(tN)"). The
 * guest set layout has one binding per unit, which only the second form
 * matches: rewrite the first into it. Returns a malloc'd copy, or NULL when
 * there is nothing to rewrite. */
static char* vk_hlsl_unarray(const char* hlsl)
{
    static const char tdecl[] = "Texture2D    rsx_tex[16] : register(t0);\n";
    static const char sdecl[] = "SamplerState rsx_samp[16] : register(s0);\n";
    if (!hlsl || (!strstr(hlsl, tdecl) && !strstr(hlsl, sdecl))) return NULL;
    const size_t len = strlen(hlsl);
    char* out = (char*)malloc(len + 4096);
    if (!out) return NULL;
    size_t o = 0;
    for (const char* q = hlsl; *q; ) {
        if (!strncmp(q, tdecl, sizeof tdecl - 1)) {
            for (u32 u = 0; u < 16; u++) o += (size_t)sprintf(out + o, "Texture2D   rsx_tex%u : register(t%u);\n", u, u);
            q += sizeof tdecl - 1; continue;
        }
        if (!strncmp(q, sdecl, sizeof sdecl - 1)) {
            for (u32 u = 0; u < 16; u++) o += (size_t)sprintf(out + o, "SamplerState rsx_samp%u : register(s%u);\n", u, u);
            q += sizeof sdecl - 1; continue;
        }
        const size_t nl = !strncmp(q, "rsx_tex[", 8) ? 8 : !strncmp(q, "rsx_samp[", 9) ? 9 : 0;
        if (nl && q[nl] >= '0' && q[nl] <= '9') {
            const char* d = q + nl; u32 v = 0;
            while (*d >= '0' && *d <= '9') v = v * 10u + (u32)(*d++ - '0');
            if (*d == ']' && v < 16u) {
                o += (size_t)sprintf(out + o, "%s%u", nl == 8 ? "rsx_tex" : "rsx_samp", v);
                q = d + 1; continue;
            }
        }
        if (o + 64 >= len + 4096) { free(out); return NULL; }
        out[o++] = *q++;
    }
    out[o] = 0;
    return out;
}

static int vk_sc_hlsl_to_spirv_raw(const char* hlsl, int stage, u32* words, u32 max_words,
                                   u32* out_words, char* log, u32 log_size, int* from_disk);
static int vk_sc_hlsl_to_spirv(const char* hlsl, int stage, u32* words, u32 max_words,
                               u32* out_words, char* log, u32 log_size, int* from_disk)
{
    char* un = vk_hlsl_unarray(hlsl);
    const int rc = vk_sc_hlsl_to_spirv_raw(un ? un : hlsl, stage, words, max_words, out_words,
                                           log, log_size, from_disk);
    free(un);
    return rc;
}
/* ---- the session's SPIR-V in memory + a background writer for new .spv files ----
 * Cold-cache runs (2026-11-08, pl-c1-cold): every frame over 50 ms was a NEW
 * fragment shader on the RSX thread -- 455 of them in 150-380 s cost 3.9 s,
 * single ones 100-830 ms -- while glslang itself totalled ~1 s over the whole
 * run: the rest was writing the new <key>.spv (temp file + MoveFileEx, which an
 * on-access virus scan can hold for a long time). Now a new shader's SPIR-V is
 * kept in memory (a repeat in this session needs neither the disk nor glslang;
 * the engine asks again for the same text under another render state) and the
 * file is written by a background thread. PS3RECOMP_VK_SC_ASYNC=0: written on
 * the RSX thread and read back from disk, as before. PS3_FTRACE: kind 16 who 6
 * = glslang alone (a = stage, b = 1 ok), who 7 = one .spv write (a = bytes,
 * b = 1 written by the background thread). */
typedef struct vk_sc_mem_ent { vk_sc_key k; u32 n; u32* w; } vk_sc_mem_ent;
static struct { vk_sc_mem_ent* e; u32 cap, cnt; } s_scm;      /* RSX thread only */
typedef struct vk_sc_wjob { struct vk_sc_wjob* next; char path[VK_SC_PATH]; size_t bytes; u8 data[]; } vk_sc_wjob;
static struct {
    int on;                            /* -1 unread */
    vk_sc_wjob *head, *tail;
    volatile int pending, running;
    unsigned long long write_ns, writes;
#ifdef _WIN32
    SRWLOCK lock; CONDITION_VARIABLE cv;
#else
    pthread_mutex_t lock; pthread_cond_t cv;
#endif
} s_scw = { -1
#ifndef _WIN32
    , NULL, NULL, 0, 0, 0, 0, PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER
#endif
};
static int vk_sc_async_on(void)
{
    if (s_scw.on < 0) { const char* e = getenv("PS3RECOMP_VK_SC_ASYNC"); s_scw.on = !(e && *e == '0'); }
    return s_scw.on;
}
static u32 vk_sc_mem_slot(vk_sc_key k) { return (u32)(k.a ^ (k.b >> 7)) & (s_scm.cap - 1u); }
static const vk_sc_mem_ent* vk_sc_mem_get(vk_sc_key k)
{
    if (!s_scm.cap) return NULL;
    for (u32 i = vk_sc_mem_slot(k);; i = (i + 1u) & (s_scm.cap - 1u)) {
        const vk_sc_mem_ent* e = &s_scm.e[i];
        if (!e->w) return NULL;
        if (e->k.a == k.a && e->k.b == k.b) return e;
    }
}
static void vk_sc_mem_put(vk_sc_key k, const u32* words, u32 n)
{
    if (vk_sc_mem_get(k)) return;
    if ((s_scm.cnt + 1u) * 2u > s_scm.cap) {           /* grow: load factor <= 1/2 */
        const u32 ncap = s_scm.cap ? s_scm.cap * 2u : 1024u;
        vk_sc_mem_ent* ne = (vk_sc_mem_ent*)calloc(ncap, sizeof *ne);
        if (!ne) return;
        vk_sc_mem_ent* old = s_scm.e; const u32 ocap = s_scm.cap;
        s_scm.e = ne; s_scm.cap = ncap;
        for (u32 i = 0; i < ocap; i++) if (old[i].w) {
            u32 j = vk_sc_mem_slot(old[i].k);
            while (s_scm.e[j].w) j = (j + 1u) & (ncap - 1u);
            s_scm.e[j] = old[i];
        }
        free(old);
    }
    u32* w = (u32*)malloc((size_t)n * 4u);
    if (!w) return;
    memcpy(w, words, (size_t)n * 4u);
    u32 j = vk_sc_mem_slot(k);
    while (s_scm.e[j].w) j = (j + 1u) & (s_scm.cap - 1u);
    s_scm.e[j].k = k; s_scm.e[j].n = n; s_scm.e[j].w = w;
    s_scm.cnt++;
}
static void vk_sc_wlock(void)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_scw.lock);
#else
    pthread_mutex_lock(&s_scw.lock);
#endif
}
static void vk_sc_wunlock(void)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s_scw.lock);
#else
    pthread_mutex_unlock(&s_scw.lock);
#endif
}
#ifdef _WIN32
static DWORD WINAPI vk_sc_writer(LPVOID unused)
#else
static void* vk_sc_writer(void* unused)
#endif
{
    (void)unused;
    for (;;) {
        vk_sc_wlock();
        while (!s_scw.head) {
#ifdef _WIN32
            SleepConditionVariableSRW(&s_scw.cv, &s_scw.lock, INFINITE, 0);
#else
            pthread_cond_wait(&s_scw.cv, &s_scw.lock);
#endif
        }
        vk_sc_wjob* j = s_scw.head;
        s_scw.head = j->next;
        if (!s_scw.head) s_scw.tail = NULL;
        vk_sc_wunlock();
        const u64 t0 = ps3_ft_now();
        const int ok = vk_sc_write_file(j->path, NULL, 0, j->data, j->bytes) == 0;
        const u64 t1 = ps3_ft_now();
        if (PS3_FT_ON()) ps3_ft_span(PS3_FT_COMPILE, 7, (u32)j->bytes, 1u, t0, t1);
        __atomic_add_fetch(&s_scw.write_ns, t1 - t0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&s_scw.writes, 1ull, __ATOMIC_RELAXED);
        if (!ok && !(s_sc.warned & 1u)) { VK_LOG("shader cache: cannot write %s\n", j->path); s_sc.warned |= 1u; }
        free(j);
        __atomic_sub_fetch(&s_scw.pending, 1, __ATOMIC_ACQ_REL);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}
/* The .spv writer thread: at cache open (vk_sc_open), else at the first write. 0 = running. */
static int vk_sc_writer_start(void)
{
    if (!s_scw.running) {
#ifdef _WIN32
        InitializeSRWLock(&s_scw.lock); InitializeConditionVariable(&s_scw.cv);
        HANDLE h = CreateThread(NULL, 0, vk_sc_writer, NULL, 0, NULL);
        if (!h) return -1;
        SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(h);
#else
        pthread_t t;
        if (pthread_create(&t, NULL, vk_sc_writer, NULL) != 0) return -1;
        pthread_detach(t);
#endif
        s_scw.running = 1;
    }
    return 0;
}
/* Queue one .spv write; 0 queued, -1 not (the caller writes it itself). */
static int vk_sc_write_async(const char* path, const u32* words, size_t bytes)
{
    if (vk_sc_writer_start() != 0) return -1;
    vk_sc_wjob* j = (vk_sc_wjob*)malloc(sizeof *j + bytes);
    if (!j) return -1;
    j->next = NULL; j->bytes = bytes;
    snprintf(j->path, sizeof j->path, "%s", path);
    memcpy(j->data, words, bytes);
    __atomic_add_fetch(&s_scw.pending, 1, __ATOMIC_ACQ_REL);
    vk_sc_wlock();
    if (s_scw.tail) s_scw.tail->next = j; else s_scw.head = j;
    s_scw.tail = j;
#ifdef _WIN32
    WakeConditionVariable(&s_scw.cv);
#else
    pthread_cond_signal(&s_scw.cv);
#endif
    vk_sc_wunlock();
    return 0;
}
/* At shutdown: let queued .spv writes finish (at most ~2 s). */
static void vk_sc_write_flush(void)
{
    for (int i = 0; i < 2000 && __atomic_load_n(&s_scw.pending, __ATOMIC_ACQUIRE) > 0; i++) {
#ifdef _WIN32
        Sleep(1);
#else
        sched_yield();
#endif
    }
}

/* (stutter) The disk cache's two halves, split out of vk_sc_hlsl_to_spirv_raw so
 * the pipeline workers (vk_pipe_async.inc) can translate a miss off this thread.
 * vk_sc_probe: `text` (what glslang sees) keyed, then looked up in the session's
 * memory, the prewarm's preload (vk_pw_spv_get) and the disk -- 1 a hit (words,
 * *out_words), 0 a miss (*key is the key to store under), -1 not cached (the
 * cache is off or a path does not fit: nothing counted). Hits, misses and
 * rejects are counted exactly as before. */
static int vk_pw_spv_get(vk_sc_key k, u32* words, u32 max_words, u32* out_words);

/* (dips) PS3RECOMP_VK_SC_PRELOAD=1 (default; 0 = off): every <key>.spv of the cache directory read into
 * memory once, on a background thread started when the cache opens.
 *
 * Why (work/maps/dips.md, the scripted fight, 2026-11-27): a pipeline the prewarm's recipes do not name
 * reaches vk_sc_probe on the draw thread, and its .spv came off the disk there -- fopen + fread of a
 * file per shader, 1,219 fragment programs in one run at 8 ms each on average (356 of them 10-50 ms:
 * the thread blocked in NtCreateFile / NtReadFile with almost no CPU, a cold file on a hard disk or the
 * virus scanner looking at each open). Frames of 20-63 ms with 3-6k draws, in the fight's first second.
 *
 * The table is built by the preload thread alone and published once, complete (s_scp.ready, release);
 * after that it is never written, so the draw thread reads it with no lock. Before it is ready a probe
 * goes to the disk exactly as before. Same words either way (each file passes vk_sc_spirv_ok here as it
 * would in the probe; one that does not is left out and the probe sees it as before). Memory: the
 * cache's .spv total, ~110 MB for a long-played cache. */
#define VK_SCP_BUF_WORDS (256u * 1024u)   /* = VK_SPV_WORDS (defined further down) */
#ifndef _WIN32
#include <dirent.h>
#endif
typedef struct { vk_sc_key k; u32 n; u32* w; } vk_scp_ent;
static struct { vk_scp_ent* e; u32 cap, cnt; u64 bytes, ms; int ready; } s_scp;
static int vk_scp_hex16(const char* s, u64* out)
{
    u64 v = 0;
    for (int i = 0; i < 16; i++) {
        const char c = s[i];
        const int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
        if (d < 0) return -1;
        v = (v << 4) | (u64)d;
    }
    *out = v;
    return 0;
}
static u32 vk_scp_slot(vk_sc_key k, u32 cap) { return (u32)(k.a ^ (k.b >> 7)) & (cap - 1u); }
static const vk_scp_ent* vk_scp_get(vk_sc_key k)
{
    if (!__atomic_load_n(&s_scp.ready, __ATOMIC_ACQUIRE) || !s_scp.cap) return NULL;
    for (u32 i = vk_scp_slot(k, s_scp.cap);; i = (i + 1u) & (s_scp.cap - 1u)) {
        const vk_scp_ent* e = &s_scp.e[i];
        if (!e->w) return NULL;
        if (e->k.a == k.a && e->k.b == k.b) return e;
    }
}
typedef struct { char dir[VK_SC_PATH]; } vk_scp_arg;
static void vk_scp_add(vk_scp_ent* tab, u32 cap, const char* dir, const char* name, u32* buf, size_t bufcap,
                       u32* cnt, u64* bytes)
{
    vk_sc_key k;
    char path[VK_SC_PATH];
    size_t got = 0;
    if (strlen(name) != 36u || strcmp(name + 32, ".spv") != 0) return;
    if (vk_scp_hex16(name, &k.a) || vk_scp_hex16(name + 16, &k.b)) return;
    if (*cnt * 2u >= cap || vk_sc_join(path, sizeof path, dir, name) != 0) return;
    if (vk_sc_read_into(path, buf, bufcap, &got) != 0 || !vk_sc_spirv_ok(buf, got)) return;
    u32* w = (u32*)malloc(got);
    if (!w) return;
    memcpy(w, buf, got);
    u32 i = vk_scp_slot(k, cap);
    while (tab[i].w && !(tab[i].k.a == k.a && tab[i].k.b == k.b)) i = (i + 1u) & (cap - 1u);
    if (tab[i].w) { free(w); return; }
    tab[i].k = k; tab[i].n = (u32)(got / 4u); tab[i].w = w;
    (*cnt)++; *bytes += got;
}
#ifdef _WIN32
static DWORD WINAPI vk_scp_main(LPVOID p)
#else
static void* vk_scp_main(void* p)
#endif
{
    vk_scp_arg* a = (vk_scp_arg*)p;
    const u64 t0 = ps3_ft_now();
    u32 n = 0;
    /* count first: the table is sized once (load <= 1/2) and never grows */
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    char pat[VK_SC_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (vk_sc_join(pat, sizeof pat, a->dir, "*.spv") == 0 && (h = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do n++; while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR* dd = opendir(a->dir);
    if (dd) { struct dirent* de; while ((de = readdir(dd)) != NULL) n += strstr(de->d_name, ".spv") != NULL; closedir(dd); }
#endif
    u32 cap = 1024u;
    while (cap < n * 2u + 2u) cap *= 2u;
    vk_scp_ent* tab = n ? (vk_scp_ent*)calloc(cap, sizeof *tab) : NULL;
    u32* buf = (u32*)malloc((size_t)VK_SCP_BUF_WORDS * 4u);
    u32 cnt = 0; u64 bytes = 0;
    if (tab && buf) {
#ifdef _WIN32
        if ((h = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
            do vk_scp_add(tab, cap, a->dir, fd.cFileName, buf, (size_t)VK_SCP_BUF_WORDS * 4u, &cnt, &bytes);
            while (FindNextFileA(h, &fd));
            FindClose(h);
        }
#else
        if ((dd = opendir(a->dir)) != NULL) {
            struct dirent* de;
            while ((de = readdir(dd)) != NULL) vk_scp_add(tab, cap, a->dir, de->d_name, buf, (size_t)VK_SCP_BUF_WORDS * 4u, &cnt, &bytes);
            closedir(dd);
        }
#endif
    }
    free(buf);
    if (tab && cnt) {
        s_scp.e = tab; s_scp.cap = cap; s_scp.cnt = cnt; s_scp.bytes = bytes;
        s_scp.ms = (ps3_ft_now() - t0) / 1000000u;
        __atomic_store_n(&s_scp.ready, 1, __ATOMIC_RELEASE);
        VK_LOG("shader cache: %u .spv preloaded into memory (%.1f MB, %llu ms, PS3RECOMP_VK_SC_PRELOAD)\n",
               cnt, bytes / 1048576.0, (unsigned long long)s_scp.ms);
    } else free(tab);
    free(a);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}
static void vk_scp_start(const char* dir)
{
    static int started;
    const char* e = getenv("PS3RECOMP_VK_SC_PRELOAD");
    if (started || (e && *e == '0') || !dir || !dir[0]) return;
    started = 1;
    vk_scp_arg* a = (vk_scp_arg*)calloc(1, sizeof *a);
    if (!a) return;
    snprintf(a->dir, sizeof a->dir, "%s", dir);
#ifdef _WIN32
    HANDLE t = CreateThread(NULL, 1u << 20, vk_scp_main, a, 0, NULL);
    if (t) CloseHandle(t); else free(a);
#else
    pthread_t t;
    if (pthread_create(&t, NULL, vk_scp_main, a) == 0) pthread_detach(t); else free(a);
#endif
}

static void vk_pa_frame(void);     /* (stutter) vk_pipe_async.inc */
static void vk_pa_stats(void);
static void vk_pa_stop(void);
static void vk_pw_save(void);
static int vk_sc_probe(const char* text, int stage, u32* words, u32 max_words, u32* out_words,
                       vk_sc_key* key)
{
    char path[VK_SC_PATH];
    key->a = key->b = 0;
    if (!(s_sc.on && text && words && out_words)) return -1;
    if (!s_sc.fp_done) vk_sc_fingerprint(words, max_words);
    *key = vk_sc_spv_key(VK_SC_VERSION, s_sc.fp, s_sc.frag_rcp, stage, text);
    if (vk_sc_spv_path(path, sizeof path, s_sc.dir, *key) != 0) return -1;
    const int async = vk_sc_async_on();
    if (async) {
        const vk_sc_mem_ent* m = vk_sc_mem_get(*key);
        if (m && m->n <= max_words) {
            memcpy(words, m->w, (size_t)m->n * 4u);
            *out_words = m->n;
            s_sc.hits++;
            return 1;
        }
    }
    if (vk_pw_spv_get(*key, words, max_words, out_words)) {   /* (stutter) read by the prewarm */
        s_sc.hits++;
        if (async) vk_sc_mem_put(*key, words, *out_words);
        return 1;
    }
    {   /* (dips) the background preload (vk_scp_main): the same file's words, already in memory */
        const vk_scp_ent* pe = vk_scp_get(*key);
        if (pe && pe->n <= max_words) {
            memcpy(words, pe->w, (size_t)pe->n * 4u);
            *out_words = pe->n;
            s_sc.hits++;
            return 1;
        }
    }
    size_t got = 0;
    const int rd = vk_sc_read_into(path, words, (size_t)max_words * 4u, &got);
    if (rd == 0 && vk_sc_spirv_ok(words, got)) {
        *out_words = (u32)(got / 4u);
        s_sc.hits++;
        if (async) vk_sc_mem_put(*key, words, *out_words);
        return 1;
    }
    s_sc.misses++;
    if (rd == 0 && ++s_sc.rejected <= 4u)
        VK_LOG("shader cache: %s is not valid SPIR-V -- translating again\n", path);
    return 0;
}
/* vk_sc_store: what glslang wrote for a probe's miss, into the session's memory
 * and (by the background writer, or here) its <key>.spv. */
static void vk_sc_store(vk_sc_key key, const u32* words, u32 n)
{
    char path[VK_SC_PATH];
    if (!s_sc.on || vk_sc_spv_path(path, sizeof path, s_sc.dir, key) != 0) return;
    const int async = vk_sc_async_on();
    const size_t bytes = (size_t)n * 4u;
    int wrote = -1;
    if (vk_sc_spirv_ok(words, bytes) && async) {
        vk_sc_mem_put(key, words, n);
        wrote = vk_sc_write_async(path, words, bytes);
    }
    if (wrote != 0 && vk_sc_spirv_ok(words, bytes)) {
        const u64 w0 = ps3_ft_now();
        wrote = vk_sc_write_file(path, NULL, 0, words, bytes);
        const u64 w1 = ps3_ft_now();
        s_scw.write_ns += w1 - w0; s_scw.writes++;
        if (PS3_FT_ON()) ps3_ft_span(PS3_FT_COMPILE, 7, (u32)bytes, 0u, w0, w1);
    }
    if (!vk_sc_spirv_ok(words, bytes)) {
        if (!(s_sc.warned & 2u)) VK_LOG("shader cache: glslang wrote SPIR-V the cache's check refuses -- not stored\n");
        s_sc.warned |= 2u;
    } else if (wrote == 0) {
        s_sc.stored++;
    } else {
        if (!(s_sc.warned & 1u)) VK_LOG("shader cache: cannot write %s\n", path);
        s_sc.warned |= 1u;
    }
}
/* The probe, glslang on a miss, the store; *key / *keyed: the key the SPIR-V is
 * cached under (keyed = 0: not cached). */
static int vk_sc_hlsl_to_spirv_key(const char* hlsl, int stage, u32* words, u32 max_words,
                                   u32* out_words, char* log, u32 log_size, int* from_disk,
                                   vk_sc_key* key, int* keyed)
{
    *from_disk = 0;
    const int pr = vk_sc_probe(hlsl, stage, words, max_words, out_words, key);
    if (keyed) *keyed = pr >= 0;
    if (pr == 1) { *from_disk = 1; return 0; }
    const u64 t0 = ps3_ft_now();
    const int rc = rsx_hlsl_to_spirv(hlsl, stage, words, max_words, out_words, log, log_size);
    const u64 t1 = ps3_ft_now();
    s_sc.spv_ns += t1 - t0;
    if (PS3_FT_ON()) ps3_ft_span(PS3_FT_COMPILE, 6, (u32)stage, rc == 0 ? 1u : 0u, t0, t1);
    if (pr == 0 && rc == 0) vk_sc_store(*key, words, *out_words);
    return rc;
}
static int vk_sc_hlsl_to_spirv_raw(const char* hlsl, int stage, u32* words, u32 max_words,
                                   u32* out_words, char* log, u32 log_size, int* from_disk)
{
    vk_sc_key key;
    return vk_sc_hlsl_to_spirv_key(hlsl, stage, words, max_words, out_words, log, log_size,
                                   from_disk, &key, NULL);
}

static void vk_sc_stats(const char* when)
{
    VK_LOG("shader cache: %llu hits, %llu misses; pipelines: %llu created "
           "(%s; glslang %.0f ms, vkCreateGraphicsPipelines %.0f ms, "
           "%llu stored, %llu rejected; pipelines.bin %llu KB, %llu saves %.0f ms; "
           ".spv writes %llu, %.0f ms%s)\n",
           s_sc.hits, s_sc.misses, s_sc.pipes, when,
           (double)s_sc.spv_ns / 1e6, (double)s_sc.pipe_ns / 1e6, s_sc.stored, s_sc.rejected,
           (unsigned long long)(s_sc.pc_size / 1024u), s_sc.saves, (double)s_sc.save_ns / 1e6,
           s_scw.writes, (double)s_scw.write_ns / 1e6, s_scw.running ? " in the background" : "");
    s_sc.stats_at = s_sc.hits + s_sc.misses + s_sc.pipes;
    vk_pa_stats();                             /* (stutter) waits, skips, prewarm, textures */
}

/* why: 0 periodic, 1 idle, 2 shutdown (the trace's b). The caller resets pc_new and
 * pc_last_save: this also runs on the background saver (vk_sc_save_async). */
static void vk_sc_save_pipelines(u32 why)
{
    if (!s_sc.pc) return;
    const u64 t0 = ps3_ft_now();
    u32 kb = 0;
    size_t n = 0;
    u8* data = NULL;
    if (pvkGetPipelineCacheData(s_vk.device, s_sc.pc, &n, NULL) == VK_SUCCESS && n)
        data = (u8*)malloc(n);
    if (data && pvkGetPipelineCacheData(s_vk.device, s_sc.pc, &n, data) == VK_SUCCESS) {
        const u64 h = vk_sc_blob_hash(data, n);
        if (h != s_sc.pc_hash || (u64)n != s_sc.pc_size) {
            u8 head[VK_SC_PC_HEADER];
            char path[VK_SC_PATH];
            vk_sc_pc_header(head, n, h);
            if (vk_sc_join(path, sizeof path, s_sc.dir, "pipelines.bin") == 0 &&
                vk_sc_write_file(path, head, sizeof head, data, n) == 0) {
                s_sc.pc_hash = h;
                s_sc.pc_size = (u64)n;
                kb = (u32)(n / 1024u) + 1u;
                s_sc.saves++;
            } else {
                if (!(s_sc.warned & 1u))
                    VK_LOG("shader cache: cannot write %s%cpipelines.bin\n", s_sc.dir, VK_SC_SEP);
                s_sc.warned |= 1u;
            }
        }
    }
    free(data);
    const u64 t1 = ps3_ft_now();
    s_sc.save_ns += t1 - t0;
    if (PS3_FT_ON()) ps3_ft_span(PS3_FT_COMPILE, 5, kb, why, t0, t1);
    vk_pw_save();                              /* (stutter) the recipes, when they changed */
}

/* Saves run on a background thread: reading the driver's cache data
 * (vkGetPipelineCacheData, ~55-120 MB for inFAMOUS 2), hashing it and writing it took
 * 20-76 ms of the RSX thread each time -- 21 times a run, the largest hitch source
 * once the cache was warm. The pipeline cache is internally synchronised (created
 * without EXTERNALLY_SYNCHRONIZED), so reading it while pipelines are created is
 * legal.
 * ONE saver thread for the whole run, started when the cache opens (vk_sv_start); the
 * RSX thread only posts a request (freezes.md 5.1: with a new thread per save, the RSX
 * thread once sat 1013 ms inside CreateThread at a present, its labels unwritten, the
 * light kicker and with it the main thread waiting). Requests coalesce: one posted while
 * a save runs is done right after it (none lost); the recipe save (vk_pw_save) uses the
 * same thread. No thread (it could not be created): the saves run inline, as before. */
static struct {
    int running;                 /* the saver exists */
    int pc_req, pc_why;          /* a pipelines.bin save asked for (and its why) */
    int pw_req;                  /* a recipes save asked for */
    volatile int busy;           /* requests pending or a save running (vk_sc_save_wait) */
#ifdef _WIN32
    SRWLOCK lock; CONDITION_VARIABLE cv;
#else
    pthread_mutex_t lock; pthread_cond_t cv;
#endif
} s_sv;
static void vk_sv_lock(void)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_sv.lock);
#else
    pthread_mutex_lock(&s_sv.lock);
#endif
}
static void vk_sv_unlock(void)
{
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s_sv.lock);
#else
    pthread_mutex_unlock(&s_sv.lock);
#endif
}
#ifdef _WIN32
static DWORD WINAPI vk_sv_main(LPVOID unused)
#else
static void* vk_sv_main(void* unused)
#endif
{
    (void)unused;
    for (;;) {
        vk_sv_lock();
        while (!s_sv.pc_req && !s_sv.pw_req) {
            __atomic_store_n(&s_sv.busy, 0, __ATOMIC_RELEASE);
#ifdef _WIN32
            SleepConditionVariableSRW(&s_sv.cv, &s_sv.lock, INFINITE, 0);
#else
            pthread_cond_wait(&s_sv.cv, &s_sv.lock);
#endif
        }
        const int pc = s_sv.pc_req, why = s_sv.pc_why, pw = s_sv.pw_req;
        s_sv.pc_req = 0; s_sv.pw_req = 0;
        vk_sv_unlock();
        if (pc) vk_sc_save_pipelines((u32)why);   /* (it saves the recipes too) */
        else if (pw) vk_pw_save();
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}
/* At cache open (vk_sc_open), on the thread that opens it: once per run. */
static void vk_sv_start(void)
{
    if (s_sv.running) return;
#ifdef _WIN32
    InitializeSRWLock(&s_sv.lock); InitializeConditionVariable(&s_sv.cv);
    HANDLE h = CreateThread(NULL, 0, vk_sv_main, NULL, 0, NULL);
    if (!h) return;
    CloseHandle(h);
#else
    pthread_mutex_init(&s_sv.lock, NULL); pthread_cond_init(&s_sv.cv, NULL);
    pthread_t t;
    if (pthread_create(&t, NULL, vk_sv_main, NULL) != 0) return;
    pthread_detach(t);
#endif
    s_sv.running = 1;
}
/* what: 1 pipelines.bin (why), 2 the recipes; 0 = no saver (the caller saves inline) */
static int vk_sv_post(int what, u32 why)
{
    if (!s_sv.running) return 0;
    vk_sv_lock();
    if (what == 1) { s_sv.pc_req = 1; s_sv.pc_why = (int)why; } else s_sv.pw_req = 1;
    __atomic_store_n(&s_sv.busy, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    WakeConditionVariable(&s_sv.cv);
#else
    pthread_cond_signal(&s_sv.cv);
#endif
    vk_sv_unlock();
    return 1;
}
static void vk_sc_save_async(u32 why)
{
    s_sc.pc_new = 0;
    s_sc.pc_last_save = ps3_ft_now();
    if (vk_sv_post(1, why)) return;
    vk_sc_save_pipelines(why);                 /* no saver: as before */
}
/* Until no save is asked for or running (shutdown, before the cache goes). */
static void vk_sc_save_wait(void)
{
    if (!s_sv.running) return;
    for (;;) {
        vk_sv_lock();
        const int idle = !s_sv.pc_req && !s_sv.pw_req && !__atomic_load_n(&s_sv.busy, __ATOMIC_ACQUIRE);
        vk_sv_unlock();
        if (idle) return;
#ifdef _WIN32
        Sleep(1);
#else
        sched_yield();
#endif
    }
}

static void vk_sc_maybe_stats(const char* when)
{
    if (s_sc.stats_all || s_sc.hits + s_sc.misses + s_sc.pipes - s_sc.stats_at >= VK_SC_STATS_EVERY)
        vk_sc_stats(when);
}

/* Every vkCreateGraphicsPipelines: one pipeline, through the cache, timed;
 * `site` is the trace's b (0 engine, 1 guest, 2 fallback, 3 pass). */
/* (perf60) PS3RECOMP_VK_PIPE_TEST_COLD_MS=<n> (test aid, default 0 = nothing): every
 * pipeline creation -- here and on the pipeline workers -- first sleeps n ms, as a
 * driver whose own disk cache has never seen the pipeline does (10-50 ms measured
 * on players' first sessions). The driver's cache cannot be emptied for one test
 * run, so this is how the smoothness of a first session is measured on a PC that
 * has played before. */
static int s_pipe_cold_ms = -1;
static void vk_pipe_test_cold(void)
{
    int v = __atomic_load_n(&s_pipe_cold_ms, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char* e = getenv("PS3RECOMP_VK_PIPE_TEST_COLD_MS");
        v = e ? atoi(e) : 0;
        if (v < 0) v = 0;
        if (v > 1000) v = 1000;
        __atomic_store_n(&s_pipe_cold_ms, v, __ATOMIC_RELAXED);
        if (v) fprintf(stderr, "[RSX vulkan] PS3RECOMP_VK_PIPE_TEST_COLD_MS=%d: every pipeline creation sleeps %d ms first (test)\n", v, v);
    }
    if (__builtin_expect(v > 0, 0)) {
#ifdef _WIN32
        Sleep((DWORD)v);
#else
        usleep((useconds_t)v * 1000u);
#endif
    }
}

static VkResult vk_sc_create_pipeline(const VkGraphicsPipelineCreateInfo* gci,
                                      VkPipeline* out, u32 site)
{
    const u64 t0 = ps3_ft_now();
    vk_pipe_test_cold();
    const VkResult r = pvkCreateGraphicsPipelines(s_vk.device, s_sc.pc, 1, gci, NULL, out);
    const u64 t1 = ps3_ft_now();
    if (PS3_FT_ON()) ps3_ft_span(PS3_FT_COMPILE, 3, r == VK_SUCCESS ? 1u : 0u, site, t0, t1);
    s_sc.pipes++;
    s_sc.pipe_ns += t1 - t0;
    /* Only a pipeline the driver had to build counts towards a save: one found in
     * the cache comes back in ~0.1 ms, a real build takes 5-50 ms. With a warm cache
     * every run used to re-save (and re-read) the whole file after each 64 pipelines
     * it merely looked up. */
    if (r == VK_SUCCESS && s_sc.pc && t1 - t0 > 1000000ull) {
        s_sc.pc_new++;
        s_sc.pc_last_new = t1;
        if (s_sc.pc_new >= VK_SC_SAVE_EVERY && t1 - s_sc.pc_last_save >= VK_SC_SAVE_GAP_NS) {
            vk_sc_save_async(0);
            vk_sc_maybe_stats("periodic");
        }
    }
    return r;
}

/* At each present: the tail of a burst of new pipelines, once it has ended. */
static void vk_sc_tick(void)
{
    vk_pa_frame();                             /* (stutter) vk_pipe_async.inc */
    if (!s_sc.pc_new || ps3_ft_now() - s_sc.pc_last_new < VK_SC_IDLE_NS) return;
    vk_sc_save_async(1);
    vk_sc_maybe_stats("idle");
}

/* After device creation: choose and create the directory, and create the
 * pipeline cache from pipelines.bin when it belongs to this device. */
static u64 s_sc_t_open;                      /* (shader064) when the disk caches were opened */
static void vk_sc_open(const char* title)
{
    memset(&s_sc, 0, sizeof s_sc);
    const char* fw = getenv("PS3RECOMP_FRAGCOORD_W");    /* read as rsx_shader_spirv.cpp does */
    s_sc.frag_rcp = (fw && *fw == 'w') ? 0u : 1u;
    const char* st = getenv("PS3RECOMP_VK_SHADER_CACHE_STATS");
    s_sc.stats_all = (st && *st && *st != '0') ? 1 : 0;
    const char* env = getenv("PS3RECOMP_VK_SHADER_CACHE");
    if (env && strcmp(env, "0") == 0) {
        VK_LOG("shader cache: off (PS3RECOMP_VK_SHADER_CACHE=0)\n");
        return;
    }
    if (vk_sc_choose_dir(env, title, s_sc.dir, sizeof s_sc.dir) || vk_sc_make_dirs(s_sc.dir)) {
        VK_LOG("shader cache: off -- no usable directory (%s); set PS3RECOMP_VK_SHADER_CACHE=<dir>\n",
               s_sc.dir[0] ? s_sc.dir : "no LOCALAPPDATA/HOME");
        s_sc.dir[0] = 0;
        return;
    }
    s_sc.on = 1;

    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    char path[VK_SC_PATH];
    size_t size = 0, n = 0;
    u8* file = vk_sc_join(path, sizeof path, s_sc.dir, "pipelines.bin") == 0
             ? vk_sc_read_all(path, &size) : NULL;
    const char* why = "none yet";
    /* (shader064) PS3RECOMP_VK_PC_COMPACT_MB=<n> (default 256; 0 = never): nothing in pipelines.bin is ever
     * evicted, so it only grows (123-141 MB after two weeks of play here, read and re-hashed at every save).
     * Past n MB, and only when there are recipes to rebuild from, it is not loaded: the driver starts an
     * empty cache, the prewarm builds the recipes still in use into it, and the next save replaces the
     * file -- pipelines nobody asked for in PS3RECOMP_VK_PIPE_KEEP_DAYS days are what goes. */
    static char why_compact[160];
    { const char* e = getenv("PS3RECOMP_VK_PC_COMPACT_MB");
      const long mb = (e && *e) ? atol(e) : 256L;
      char rp[VK_SC_PATH];
      FILE* rf = (file && mb > 0 && size > (size_t)mb * 1048576u &&
                  vk_sc_join(rp, sizeof rp, s_sc.dir, "pipelines.rcp") == 0) ? fopen(rp, "rb") : NULL;
      long rsz = 0;
      if (rf) { if (fseek(rf, 0, SEEK_END) == 0) rsz = ftell(rf); fclose(rf); }
      if (rsz > 48) {
          snprintf(why_compact, sizeof why_compact, "%llu MB, over PS3RECOMP_VK_PC_COMPACT_MB=%ld: started empty, "
                   "the prewarm rebuilds the recipes into it", (unsigned long long)(size / 1048576u), mb);
          why = why_compact;
          free(file);
          file = NULL;
      } }
    const u8* data = file ? vk_sc_pc_unwrap(file, size, p.vendorID, p.deviceID,
                                            p.pipelineCacheUUID, &n, &why) : NULL;
    VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                     .initialDataSize = data ? n : 0, .pInitialData = data };
    VkResult r = pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_sc.pc);
    if (r != VK_SUCCESS && data) {
        why = "ignored, refused by the driver";
        data = NULL;
        ci.initialDataSize = 0;
        ci.pInitialData = NULL;
        r = pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_sc.pc);
    }
    if (r != VK_SUCCESS) {
        s_sc.pc = VK_NULL_HANDLE;
        why = "vkCreatePipelineCache failed: pipelines not cached";
    }
    if (data) {                    /* a save of the same bytes is skipped */
        s_sc.pc_hash = vk_sc_blob_hash(data, n);
        s_sc.pc_size = (u64)n;
    }
    free(file);
    s_sc.pc_last_save = ps3_ft_now();
    s_sc_t_open = s_sc.pc_last_save;              /* (shader064) the prewarm's log times count from here */
    if (s_sc.on) vk_scp_start(s_sc.dir);           /* (dips) every .spv into memory, off this thread */
    if (s_sc.on) { vk_sv_start(); (void)vk_sc_writer_start(); }   /* (freezes 5.1) the saver and the .spv writer
                                                 * start here, not at a present or a draw */
    if (data) VK_LOG("shader cache: %s (pipelines.bin: %llu KB loaded)\n", s_sc.dir,
                     (unsigned long long)(n / 1024u));
    else      VK_LOG("shader cache: %s (pipelines.bin: %s)\n", s_sc.dir, why);
}

/* Before the device goes: the last save, the stats, the cache object. */
static void vk_sc_close(void)
{
    vk_pa_stop();                              /* (stutter) no pipeline worker uses the cache now */
    vk_sc_write_flush();                       /* queued .spv files */
    vk_sc_save_wait();                         /* a background save first */
    if (s_sc.pc && s_sc.pc_new) { s_sc.pc_new = 0; vk_sc_save_pipelines(2); }
    vk_pw_save();
    if (s_sc.hits + s_sc.misses + s_sc.pipes) vk_sc_stats(s_sc.on ? "shutdown" : "shutdown, cache off");
    if (s_sc.pc) pvkDestroyPipelineCache(s_vk.device, s_sc.pc, NULL);
    memset(&s_sc, 0, sizeof s_sc);
}

/* ---------------------------------------------------------------------------
 * Render pass, framebuffer, pipelines
 * -------------------------------------------------------------------------*/
static int vk_pick_depth_format(void)
{
    static const VkFormat candidates[] = {
        VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM
    };
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    /* The RSX's Z24S8 has a stencil the titles test (inFAMOUS 2 marks water,
     * sky and lit receivers in it); without one every stencil-tested pass
     * covers the whole target. D32_SFLOAT_S8_UINT keeps the float depth the
     * snapshots copy out. PS3RECOMP_VK_STENCIL=0: depth only (A/B). */
    { const char* e = getenv("PS3RECOMP_VK_STENCIL");
      VkFormatProperties fp;
      pvkGetPhysicalDeviceFormatProperties(s_vk.phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
      if (!(e && *e == '0') && (fp.optimalTilingFeatures & need) == need) {
          s_vk.depth_format = VK_FORMAT_D32_SFLOAT_S8_UINT;
          s_vk_ds_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
          return 0;
      } }
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if ((fp.optimalTilingFeatures & need) == need) {
            s_vk.depth_format = candidates[i]; return 0;
        }
    }
    /* TRANSFER_DST is a 1.1 format feature bit; 1.0 drivers may not report
     * it although clears work. Retry on the attachment bit alone. */
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            s_vk.depth_format = candidates[i]; return 0;
        }
    }
    VK_LOG("no usable depth format\n");
    return -1;
}

static int vk_create_render_pass(void)
{
    VkAttachmentDescription att[2] = {
        { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
        { .format = s_vk.depth_format, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
    };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 2, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    VK_CHECK(pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_vk.render_pass), "vkCreateRenderPass");

    VkImageView views[2] = { s_vk.color.view, s_vk.depth.view };
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = s_vk.render_pass, .attachmentCount = 2,
                                    .pAttachments = views, .width = s_vk.width,
                                    .height = s_vk.height, .layers = 1 };
    VK_CHECK(pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_vk.framebuffer), "vkCreateFramebuffer");
    return 0;
}

static int vk_create_shader(const uint32_t* code, size_t bytes, VkShaderModule* out)
{
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = bytes, .pCode = code };
    VK_CHECK(pvkCreateShaderModule(s_vk.device, &ci, NULL, out), "vkCreateShaderModule");
    return 0;
}

static int vk_create_pipeline_objects(void)
{
    if (vk_create_shader(rsx_vk_fallback_vert_spv, sizeof rsx_vk_fallback_vert_spv, &s_vk.vs) ||
        vk_create_shader(rsx_vk_fallback_frag_spv, sizeof rsx_vk_fallback_frag_spv, &s_vk.fs))
        return -1;

    VkDescriptorSetLayoutBinding bind = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_vk.set_layout),
             "vkCreateDescriptorSetLayout");

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_vk.desc_pool), "vkCreateDescriptorPool");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_vk.desc_pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &s_vk.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_vk.desc_set), "vkAllocateDescriptorSets");

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(int32_t) };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_vk.set_layout,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_vk.pipe_layout),
             "vkCreatePipelineLayout");

    /* Nearest + repeat: the null backend's point sample with wrapping. */
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                                .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .maxLod = 0.0f };
    VK_CHECK(pvkCreateSampler(s_vk.device, &sci, NULL, &s_vk.sampler), "vkCreateSampler");

    /* A 1x1 magenta dummy keeps the descriptor valid before any bind --
     * the same "not bound" colour the null backend's sampler returns. */
    static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
    if (vk_upload_texture(&s_vk.dummy, magenta, 1, 1)) return -1;
    vk_write_texture_descriptor();
    return 0;
}

/* NV4097 depth function is the GL enum 0x200 NEVER .. 0x207 ALWAYS, which is
 * VkCompareOp 0..7 in the same order. Anything else passes, as in the null
 * and D3D12 backends (including the 1 rsx_state_init seeds). */
static u32 vk_compare_slot(u32 gl_func)
{
    return (gl_func >= 0x200u && gl_func <= 0x207u) ? gl_func - 0x200u
                                                    : (u32)VK_COMPARE_OP_ALWAYS;
}

static VkPipeline vk_get_pipeline(int ztest, int zwrite, u32 cmp)
{
    u32 slot = ((u32)ztest * 2u + (u32)zwrite) * 8u + cmp;
    if (s_vk.pipelines[slot]) return s_vk.pipelines[slot];

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_vk.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_vk.fs, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, sizeof(vk_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, pos) },
        { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, col) },
        { 2, 0, VK_FORMAT_R32G32_SFLOAT,       offsetof(vk_vertex, uv)  },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* No culling: the null backend fills both windings. */
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_vk.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vk_sc_create_pipeline(&gci, &p, 2);
    if (r != VK_SUCCESS) { VK_LOG("vkCreateGraphicsPipelines failed (%d)\n", (int)r); return VK_NULL_HANDLE; }
    s_vk.pipelines[slot] = p;
    return p;
}

/* ---------------------------------------------------------------------------
 * Draw path
 * -------------------------------------------------------------------------*/
static void vk_cb_track_state(void* ud, const rsx_state* state)
{
    (void)ud; s_vk.state = state;
}

static int vk_push_vertex(const float pos[4], const float col[4], const float uv[4])
{
    if (s_vk.cpu_count == s_vk.cpu_cap) {
        size_t cap = s_vk.cpu_cap ? s_vk.cpu_cap * 2 : 1024;
        vk_vertex* n = (vk_vertex*)realloc(s_vk.cpu_verts, cap * sizeof *n);
        if (!n) return -1;
        s_vk.cpu_verts = n; s_vk.cpu_cap = cap;
    }
    vk_vertex* v = &s_vk.cpu_verts[s_vk.cpu_count++];
    memcpy(v->pos, pos, sizeof v->pos);
    memcpy(v->col, col, sizeof v->col);
    v->uv[0] = uv[0]; v->uv[1] = uv[1];
    return 0;
}

/* One triangle, colour from its first vertex (the null backend's flat shade). */
static void vk_emit_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    float p[3][4], uv[3][4], col[4];
    rsx_fetch_attrib(st, 0, i0, p[0]);
    rsx_fetch_attrib(st, 0, i1, p[1]);
    rsx_fetch_attrib(st, 0, i2, p[2]);
    rsx_fetch_attrib(st, 3, i0, col);
    rsx_fetch_attrib(st, 8, i0, uv[0]);
    rsx_fetch_attrib(st, 8, i1, uv[1]);
    rsx_fetch_attrib(st, 8, i2, uv[2]);
    for (int k = 0; k < 3; k++) vk_push_vertex(p[k], col, uv[k]);
}

/* Called once per expanded triangle: the fixed-function path records the
 * null backend's flat-shaded vertex, the guest path all sixteen attributes. */
typedef void (*vk_tri_fn)(const rsx_state* st, u32 i0, u32 i1, u32 i2);

/* Primitive expansion, identical to the null backend's draw_prim(). */
static void vk_expand(const rsx_state* st, u32 prim, u32 first, u32 count, vk_tri_fn emit)
{
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        for (u32 i = 0; i + 2 < count; i += 3) emit(st, first + i, first + i + 1, first + i + 2);
        break;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 i = 0; i + 2 < count; i++)
            emit(st, first + i, first + i + 1 + (i & 1), first + i + 2 - (i & 1));
        break;
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 i = 1; i + 1 < count; i++) emit(st, first, first + i, first + i + 1);
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 i = 0; i + 3 < count; i += 4) {
            emit(st, first + i, first + i + 1, first + i + 2);
            emit(st, first + i, first + i + 2, first + i + 3);
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 i = 0; i + 3 < count; i += 2) {
            emit(st, first + i, first + i + 1, first + i + 3);
            emit(st, first + i, first + i + 3, first + i + 2);
        }
        break;
    default:
        break;   /* points and lines: no coverage, as in the null backend */
    }
}

static int vk_ensure_vertex_buffer(VkDeviceSize bytes)
{
    if (s_vk.vertices.buf && s_vk.vertices.size >= bytes) return 0;
    VkDeviceSize size = s_vk.vertices.size ? s_vk.vertices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_vk.vertices);   /* idle: every submission is waited on */
    if (vk_create_host_buffer(&s_vk.vertices, size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return -1;
    if (!s_vk.vertices.coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Guest programs (stage V3)
 *
 * With the HLSL -> SPIR-V translator built and PS3RECOMP_VK_GUEST_PROGRAMS=1,
 * a draw runs the guest's own vertex and fragment programs, as the Metal
 * backend's guest path does and keyed the same way: decompiled to HLSL by the
 * shared decompilers, translated by rsx_shader_spirv.cpp, cached per program.
 * Constants use the Metal/D3D12 layout: VPConst is the 512 transform
 * constants plus the viewport epilogue, PSConstants the fragment program's
 * inline constants plus fp_alpha.
 *
 * Vertices are still fetched and expanded on the CPU through the shared
 * rsx_fetch_attrib(), now all sixteen attributes (a disabled one reads its
 * constant register, as on the hardware). Every RSX vertex format therefore
 * arrives as float4, and the pipeline has one fixed input layout: location n
 * is attribute n, which is what the vertex decompiler declares.
 *
 * A program that needs a cube map or a vertex texture falls back to the
 * fixed-function path, with a message. Not honoured on this path yet: the RSX
 * viewport and scissor (the whole target is used, as on the fallback path),
 * blending, stencil, culling, per-unit sampler state.
 * -------------------------------------------------------------------------*/
#define VK_VP_CACHE      256
#define VK_FP_CACHE      512
#define VK_GPIPE_CACHE   512
#define VK_FP_MAX_BYTES  4096u              /* bound on a fragment program, as Metal/D3D12 */
#define VK_HLSL_BYTES    (256u * 1024u)
#define VK_SPV_WORDS     (256u * 1024u)
#define VK_VPCONST_BYTES ((RSX_MAX_VERTEX_CONSTANTS + 2u) * 16u)
#define VK_GUEST_ATTRS   16u
#define VK_GUEST_FLOATS  (VK_GUEST_ATTRS * 4u)   /* per vertex */

typedef struct { u32 hash; VkShaderModule mod; } vk_vp_entry;
typedef struct { u64 key; VkShaderModule mod; u32 nconst; } vk_fp_entry;
typedef struct { int vs, fs; u32 depth_key; VkPipeline pipe; } vk_gpipe_entry;

static struct {
    int                   on;
    char*                 hlsl;
    u32*                  spv;
    char                  log[4096];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    vk_buffer             ubo;              /* VPConst at 0, PSConstants at ps_off */
    VkDeviceSize          ps_off;
    VkDeviceSize          max_ubo_range;
    vk_buffer             vertices;
    float*                cpu;
    size_t                cpu_cap, cpu_count;   /* in vertices */
    vk_vp_entry           vp[VK_VP_CACHE];     u32 vp_count;
    vk_fp_entry           fp[VK_FP_CACHE];     u32 fp_count;
    vk_gpipe_entry        pipes[VK_GPIPE_CACHE]; u32 pipe_count;
    rsx_fp_constant_block consts;
    u32                   draws, last_draws;
    u32                   warned;
} s_g;

int rsx_vulkan_backend_guest_programs(void)
{
    const char* v = getenv("PS3RECOMP_VK_GUEST_PROGRAMS");
    return rsx_hlsl_to_spirv_available() && v && v[0] && v[0] != '0';
}

static u32 vk_fnv1a32(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static u64 vk_fnv1a64(const void* d, size_t n, u64 h)
{
    const u8* p = (const u8*)d;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* Built from the registers, as the Metal and D3D12 backends do. */
static u32 vk_cube_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->textures[u];
        const u32 w = (t->image_rect >> 16) & 0xFFFFu, h = t->image_rect & 0xFFFFu;
        if ((t->control0 & 0x80000000u) && (t->format & 4u) && w && w == h) m |= 1u << u;
    }
    return m;
}

static u32 vk_vtex_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        if (st->vertex_textures[u].control0 & 0x80000000u) m |= 1u << u;
    return m;
}

static VkShaderModule vk_guest_module(const char* what, int stage)
{
    const uint64_t ft0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    u32 n = 0;
    int disk = 0;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vk_sc_hlsl_to_spirv(s_g.hlsl, stage, s_g.spv, VK_SPV_WORDS, &n,
                            s_g.log, sizeof s_g.log, &disk) != 0) {
        VK_LOG("%s: %s\n", what, s_g.log);
    } else {
        VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                        .codeSize = (size_t)n * 4u, .pCode = s_g.spv };
        if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) {
            VK_LOG("%s: vkCreateShaderModule failed\n", what);
            m = VK_NULL_HANDLE;
        }
    }
    if (ft0) ps3_ft_span(PS3_FT_COMPILE, stage == RSX_SHADER_STAGE_VERTEX ? 1u : 2u,
                         m ? 1u : 0u, disk ? 1u : 0u, ft0, ps3_ft_now());
    return m;
}

/* The vertex program, keyed on its own bytes to its end bit (as Metal). */
static int vk_vp_slot(const rsx_state* st)
{
    if (st->vp_ucode_bytes < 16) return -1;
    u32 vstart = st->transform_program_start * 16u;
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* uc = st->vp_ucode + vstart;
    const u32 avail = st->vp_ucode_bytes - vstart;
    const u32 instrs = rsx_vp_program_size_instrs(uc, avail);
    const u32 len = instrs ? instrs * 16u : avail;
    const u32 hash = vk_fnv1a32(uc, len);
    for (u32 i = 0; i < s_g.vp_count; i++)
        if (s_g.vp[i].hash == hash) return s_g.vp[i].mod ? (int)i : -1;
    if (s_g.vp_count >= VK_VP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "vertex program %08X", hash);
    VkShaderModule m = VK_NULL_HANDLE;
    const int ni = rsx_vp_decompile_ex(uc, len, 0, s_g.hlsl, VK_HLSL_BYTES);
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_VERTEX);
    if (s_g.vp_count < 32)
        VK_LOG("%s: %d instrs -> %s\n", what, ni, m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.vp_count++;
    s_g.vp[slot].hash = hash;
    s_g.vp[slot].mod  = m;
    return m ? slot : -1;
}

/* The fragment program, resolved and keyed as the Metal backend's
 * fp_slot_for: structure (inline constants live in PSConstants), export
 * width, and the alpha test patched into the source. No cube units here --
 * the caller has already sent those to the fixed-function path. */
static int vk_fp_slot(const rsx_state* st, const u8** uc)
{
    if (!vm_base || st->shader_program == 0) return -1;
    const u32 off = cellGcmResolveLocated((st->shader_program & 3u) == 1u,
                                          st->shader_program & ~3u);
    if (off == 0xFFFFFFFFu) return -1;
    *uc = vm_base + off;
    u64 key = rsx_fp_structural_hash(*uc, VK_FP_MAX_BYTES, 1469598103934665603ull);
    if (!key) return -1;                       /* malformed or unterminated */
    const u32 ctrl     = st->shader_control;
    const u32 ctrl_key = ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
    const u32 alpha_en = (st->alpha_test_enable && st->alpha_func != 0x0207u) ? 1u : 0u;
    const u32 alpha_fn = alpha_en ? st->alpha_func : 0u;
    key = vk_fnv1a64(&ctrl_key, sizeof ctrl_key, key);
    key = vk_fnv1a64(&alpha_en, sizeof alpha_en, key);
    key = vk_fnv1a64(&alpha_fn, sizeof alpha_fn, key);
    for (u32 i = 0; i < s_g.fp_count; i++)
        if (s_g.fp[i].key == key) return s_g.fp[i].mod ? (int)i : -1;
    if (s_g.fp_count >= VK_FP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "fragment program %016llX", (unsigned long long)key);
    VkShaderModule m = VK_NULL_HANDLE;
    u32 nconst = 0;
    int ni = rsx_fp_decompile_buffered_ex(*uc, VK_FP_MAX_BYTES, ctrl, 0,
                                          s_g.hlsl, VK_HLSL_BYTES, &nconst);
    if (ni > 0 && alpha_en &&
        rsx_fp_apply_alpha_test_buffered(s_g.hlsl, VK_HLSL_BYTES, st->alpha_func) < 0)
        ni = -1;
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_FRAGMENT);
    if (s_g.fp_count < 32)
        VK_LOG("%s: %d instrs, %u constants -> %s\n", what, ni, nconst,
               m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.fp_count++;
    s_g.fp[slot].key    = key;
    s_g.fp[slot].mod    = m;
    s_g.fp[slot].nconst = nconst;
    return m ? slot : -1;
}

static VkPipeline vk_guest_pipeline(int vs, int fs, int ztest, int zwrite, u32 cmp)
{
    const u32 dkey = (u32)ztest | ((u32)zwrite << 1) | (cmp << 2);
    for (u32 i = 0; i < s_g.pipe_count; i++)
        if (s_g.pipes[i].vs == vs && s_g.pipes[i].fs == fs && s_g.pipes[i].depth_key == dkey)
            return s_g.pipes[i].pipe;
    if (s_g.pipe_count >= VK_GPIPE_CACHE) return VK_NULL_HANDLE;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_g.vp[vs].mod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_g.fp[fs].mod, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, VK_GUEST_FLOATS * 4u, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) {
        va[a].location = a;
        va[a].binding  = 0;
        va[a].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[a].offset   = a * 16u;
    }
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = VK_GUEST_ATTRS, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_g.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vk_sc_create_pipeline(&gci, &p, 1);
    if (r != VK_SUCCESS) {
        VK_LOG("guest pipeline: vkCreateGraphicsPipelines failed (%d)\n", (int)r);
        return VK_NULL_HANDLE;
    }
    vk_gpipe_entry* e = &s_g.pipes[s_g.pipe_count++];
    e->vs = vs; e->fs = fs; e->depth_key = dkey; e->pipe = p;
    return p;
}

/* One vertex: all sixteen attributes as float4, attribute n at float 4n. */
static int vk_guest_push(const rsx_state* st, u32 idx)
{
    if (s_g.cpu_count == s_g.cpu_cap) {
        size_t cap = s_g.cpu_cap ? s_g.cpu_cap * 2 : 1024;
        float* n = (float*)realloc(s_g.cpu, cap * VK_GUEST_FLOATS * sizeof(float));
        if (!n) return -1;
        s_g.cpu = n; s_g.cpu_cap = cap;
    }
    float* v = s_g.cpu + s_g.cpu_count * VK_GUEST_FLOATS;
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) rsx_fetch_attrib(st, (int)a, idx, v + a * 4u);
    s_g.cpu_count++;
    return 0;
}

static void vk_guest_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    vk_guest_push(st, i0);
    vk_guest_push(st, i1);
    vk_guest_push(st, i2);
}

static int vk_guest_init(void)
{
    if (!rsx_vulkan_backend_guest_programs()) return 0;
    s_g.hlsl = (char*)malloc(VK_HLSL_BYTES);
    s_g.spv  = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
    if (!s_g.hlsl || !s_g.spv) { VK_LOG("guest programs: out of memory\n"); return -1; }

    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_g.max_ubo_range = p.limits.maxUniformBufferRange;
    VkDeviceSize align = p.limits.minUniformBufferOffsetAlignment;
    if (align == 0) align = 256;
    s_g.ps_off = (VK_VPCONST_BYTES + align - 1u) / align * align;
    if (VK_VPCONST_BYTES > s_g.max_ubo_range) {
        VK_LOG("guest programs: maxUniformBufferRange %llu < VPConst\n",
               (unsigned long long)s_g.max_ubo_range);
        return -1;
    }

    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    /* One binding per texture unit and per sampler (register(tN) -> 16+N,
     * register(sN) -> 48+N), never one 16-element array: a program that
     * declares a TextureCube or Texture3D gets every unit declared on its own,
     * and with an array layout its units 1..15 named bindings the layout did
     * not have -- the driver read them as zero (the deferred composite saw no
     * normals, light, AO or sun mask; the cutscene's final pass, no scene).
     * vk_hlsl_unarray gives the array-declared programs the same form. The
     * descriptor writes fill all 16 in one go: consecutive bindings of one
     * type and stage set take the overflow. */
    VkDescriptorSetLayoutBinding b[2 + 2 * RSX_MAX_TEXTURES] = {
        /* dynamic: the offsets of a draw's constant window are given at bind
         * time, so one set serves every draw with the same textures and
         * samplers (vk_eng_batch_set) */
        { RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL },
        { RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, NULL },
    };
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        b[2 + u] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + u,
                                                   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                   VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
        b[2 + RSX_MAX_TEXTURES + u] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING + u,
                                                   VK_DESCRIPTOR_TYPE_SAMPLER, 1,
                                                   VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    }
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2 + 2 * RSX_MAX_TEXTURES, .pBindings = b };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_g.set_layout),
             "vkCreateDescriptorSetLayout(guest)");
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_g.pool),
             "vkCreateDescriptorPool(guest)");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_g.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_g.set), "vkAllocateDescriptorSets(guest)");
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_g.pipe_layout),
             "vkCreatePipelineLayout(guest)");
    if (vk_create_host_buffer(&s_g.ubo,
                              s_g.ps_off + (RSX_FP_MAX_INLINE_CONSTANTS + 1u) * 16u,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_g.ubo.coherent) {
        VK_LOG("guest programs: no host-coherent uniform memory\n");
        return -1;
    }
    s_g.on = 1;
    VK_LOG("guest programs: on (HLSL -> SPIR-V through glslang)\n");
    return 0;
}

static void vk_guest_shutdown(void)
{
    if (s_vk.device) {
        for (u32 i = 0; i < s_g.pipe_count; i++)
            if (s_g.pipes[i].pipe) pvkDestroyPipeline(s_vk.device, s_g.pipes[i].pipe, NULL);
        for (u32 i = 0; i < s_g.vp_count; i++)
            if (s_g.vp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.vp[i].mod, NULL);
        for (u32 i = 0; i < s_g.fp_count; i++)
            if (s_g.fp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.fp[i].mod, NULL);
        if (s_g.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_g.pipe_layout, NULL);
        if (s_g.pool)        pvkDestroyDescriptorPool(s_vk.device, s_g.pool, NULL);
        if (s_g.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_g.set_layout, NULL);
        vk_destroy_buffer(&s_g.ubo);
        vk_destroy_buffer(&s_g.vertices);
    }
    free(s_g.hlsl);
    free(s_g.spv);
    free(s_g.cpu);
    memset(&s_g, 0, sizeof s_g);
}

static int vk_ensure_buffer(vk_buffer* b, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= bytes) return 0;
    VkDeviceSize size = b->size ? b->size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(b);                 /* idle: every submission is waited on */
    if (vk_create_host_buffer(b, size, usage)) return -1;
    if (!b->coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}


/* Returns 1 when the draw went through the guest programs (or had nothing to
 * draw), 0 when the caller must use the fixed-function path instead. */
static int vk_guest_draw(const rsx_state* st, u32 prim, u32 first, u32 count)
{
    if (!s_g.on) return 0;
    if (vk_cube_mask(st) || vk_vtex_mask(st)) {
        if (!(s_g.warned & 1u)) {
            VK_LOG("guest programs: cube maps and vertex textures are not supported "
                   "yet; those draws use the fixed-function path\n");
            s_g.warned |= 1u;
        }
        return 0;
    }
    const int vs = vk_vp_slot(st);
    if (vs < 0) return 0;
    const u8* fp_uc = NULL;
    const int fs = vk_fp_slot(st, &fp_uc);
    if (fs < 0) return 0;
    /* The constant count must be what the program was compiled against. */
    if (rsx_fp_collect_constants(fp_uc, VK_FP_MAX_BYTES, &s_g.consts) < 0 ||
        s_g.consts.count != s_g.fp[fs].nconst)
        return 0;
    const u32 nslots = s_g.consts.count ? s_g.consts.count : 1u;
    const u32 fp_len = (nslots + 1u) * 16u;
    if (fp_len > s_g.max_ubo_range) return 0;

    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_guest_pipeline(vs, fs, ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return 0;

    s_g.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_guest_tri);
    if (!s_g.cpu_count) return 1;
    const VkDeviceSize bytes = (VkDeviceSize)s_g.cpu_count * VK_GUEST_FLOATS * sizeof(float);
    if (vk_ensure_buffer(&s_g.vertices, bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return 0;
    memcpy(s_g.vertices.ptr, s_g.cpu, (size_t)bytes);

    /* VPConst: the 512 transform constants, then the viewport epilogue as the
     * Metal and D3D12 backends write it -- x/y identity, and z remapped from
     * GL clip space to [0, 1] when the guest programmed a z scale. */
    u8* vpc = (u8*)s_g.ubo.ptr;
    memcpy(vpc, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16u);
    float* vpx = (float*)(vpc + RSX_MAX_VERTEX_CONSTANTS * 16u);
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (st->viewport_scale[2] != 0.0f) { vpx[2] = st->viewport_scale[2]; vpx[6] = st->viewport_offset[2]; }
    else                                { vpx[2] = 1.0f;                  vpx[6] = 0.0f; }
    /* PSConstants: inline constants as host-order bit patterns, then fp_alpha. */
    u8* fpc = (u8*)s_g.ubo.ptr + s_g.ps_off;
    memset(fpc, 0, fp_len);
    if (s_g.consts.count) memcpy(fpc, s_g.consts.values, s_g.consts.count * 16u);
    float* alpha = (float*)(fpc + nslots * 16u);
    alpha[0] = rsx_fp_alpha_ref(st->alpha_ref, st->surface_format & 0x1Fu);

    /* Descriptors: rewritten per draw, which is safe because every submission
     * is waited on before the next one is recorded. */
    VkDescriptorBufferInfo bi[2] = {
        { s_g.ubo.buf, 0, VK_VPCONST_BYTES },
        { s_g.ubo.buf, 0, fp_len },          /* at s_g.ps_off: the dynamic offset */
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         s_vk.tex_ready[u] ? s_vk.tex[u].view : s_vk.dummy.view,
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ s_vk.tex_sampler[u] ? s_vk.tex_sampler[u] : s_vk.sampler,
                                         VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[4] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si },
    };
    pvkUpdateDescriptorSets(s_vk.device, 4, w, 0, NULL);

    if (vk_begin()) return 0;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vpt = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vpt);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    { const u32 dyn[2] = { 0u, (u32)s_g.ps_off };
      pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout,
                               0, 1, &s_g.set, 2, dyn); }
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_g.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_g.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    if (vk_submit_and_wait()) return 0;
    s_g.draws++;
    return 1;
}

static void vk_draw(u32 prim, u32 first, u32 count)
{
    const rsx_state* st = s_vk.state;
    if (!st || !s_vk.device || count < 3) return;
    if (vk_guest_draw(st, prim, first, count)) return;

    s_vk.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_emit_tri);
    if (!s_vk.cpu_count) return;

    const VkDeviceSize bytes = (VkDeviceSize)s_vk.cpu_count * sizeof(vk_vertex);
    if (vk_ensure_vertex_buffer(bytes)) return;
    memcpy(s_vk.vertices.ptr, s_vk.cpu_verts, (size_t)bytes);

    /* Depth writes need the test enabled, as on the hardware and in both
     * reference backends. */
    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_get_pipeline(ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return;
    const int32_t textured = (s_vk.tex_ready[0] && st->vertex_attribs[8].enabled) ? 1 : 0;

    if (vk_begin()) return;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    /* Whole target, as the null backend's ndc_to_px maps it. */
    VkViewport vp = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_vk.pipe_layout,
                             0, 1, &s_vk.desc_set, 0, NULL);
    pvkCmdPushConstants(s_vk.cmd, s_vk.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                        0, sizeof textured, &textured);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_vk.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_vk.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_submit_and_wait();
}

static void vk_cb_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    vk_draw(primitive, first, count);
}

static void vk_cb_draw_indexed(void* ud, u32 primitive, u32 offset, u32 count)
{
    /* Not read yet, as in the null backend: the harness geometry is
     * non-indexed. Real titles need this; it lands with the index fetch. */
    (void)ud; (void)primitive; (void)offset; (void)count;
}

/* ---------------------------------------------------------------------------
 * Clear and present
 * -------------------------------------------------------------------------*/
static void vk_cb_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud; (void)stencil;                       /* no stencil buffer yet */
    s_vk.clear_argb = color;
    /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 the colour channels
     * (all or nothing, as in the null backend). */
    const int do_color = (flags & 0xF0u) != 0;
    const int do_depth = (flags & 0x01u) != 0;
    if (!s_vk.device || (!do_color && !do_depth)) return;

    if (vk_begin()) return;
    if (do_color) {
        VkClearColorValue v;
        v.float32[0] = (float)((color >> 16) & 0xFFu) / 255.0f;   /* R */
        v.float32[1] = (float)((color >>  8) & 0xFFu) / 255.0f;   /* G */
        v.float32[2] = (float)( color        & 0xFFu) / 255.0f;   /* B */
        v.float32[3] = (float)((color >> 24) & 0xFFu) / 255.0f;   /* A */
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    }
    if (do_depth) {
        VkClearDepthStencilValue d = { depth, 0 };
        VkImageSubresourceRange r = { VK_DS_ASPECT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.depth.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    }
    vk_submit_and_wait();
}

/* ---------------------------------------------------------------------------
 * Optional window: PS3RECOMP_VK_WINDOW=1
 *
 * An SDL3 window with a Vulkan swapchain. Rendering still targets the
 * offscreen image, so readback and every test are unchanged; a present then
 * also blits that image into the next swapchain image. Any failure on this
 * path drops back to headless with a message instead of failing the run.
 * -------------------------------------------------------------------------*/
static int vk_env_on(const char* name)
{
    const char* v = getenv(name);
    return v && v[0] && v[0] != '0';
}

static void vk_window_drop(const char* why)
{
    vk_fgp_flush();                              /* (fx3) frame generation's pending presents first */
    if (why) VK_LOG("window disabled, continuing headless: %s\n", why);
    if (s_vk.device && pvkDeviceWaitIdle) {
        pvkDeviceWaitIdle(s_vk.device);
        vk_overlay_shutdown();               /* [overlay] its views of the swapchain images first */
        for (u32 i = 0; i < 8; i++)
            if (s_vk.sc_done[i]) {
                pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
                s_vk.sc_done[i] = VK_NULL_HANDLE;
            }
        for (u32 k = 0; k < VK_FIF_MAX; k++)
            if (s_fif_acq[k]) { pvkDestroySemaphore(s_vk.device, s_fif_acq[k], NULL); s_fif_acq[k] = VK_NULL_HANDLE; }
        if (s_vk.swapchain && pvkDestroySwapchainKHR)
            pvkDestroySwapchainKHR(s_vk.device, s_vk.swapchain, NULL);
    }
    if (s_vk.surface && s_vk.instance && pvkDestroySurfaceKHR)
        pvkDestroySurfaceKHR(s_vk.instance, s_vk.surface, NULL);
    if (s_vk.window) {
        SDL_DestroyWindow(s_vk.window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    s_vk.window = NULL;
    s_vk.surface = VK_NULL_HANDLE;
    s_vk.swapchain = VK_NULL_HANDLE;
    s_vk.sem_acquire = VK_NULL_HANDLE;
    s_vk.sc_count = 0;
    s_vk.windowed = 0;
}

/* PS3RECOMP_VK_CAPTURE_FRIENDLY=1 (F2 > Display; GitHub #51, Lossless Scaling / OBS): "fullscreen" is a
 * borderless window over the screen, one pixel short of its height, instead of SDL's fullscreen window.
 * A window that covers its whole monitor can be promoted by Windows to an independent-flip / fullscreen-
 * optimised swapchain that bypasses the desktop compositor, and capture tools (Windows Graphics Capture, DXGI
 * duplication) then may get no frames from it; one pixel short, DWM keeps composing it. */
static int s_borderless_full;
static int s_cap_win_x = SDL_WINDOWPOS_CENTERED, s_cap_win_y = SDL_WINDOWPOS_CENTERED, s_cap_win_w, s_cap_win_h;
static void vk_window_borderless(int on)
{
    if (!s_vk.window) return;
    if (on) {
        if (!s_borderless_full && !(SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_FULLSCREEN)) {
            SDL_GetWindowPosition(s_vk.window, &s_cap_win_x, &s_cap_win_y);
            SDL_GetWindowSize(s_vk.window, &s_cap_win_w, &s_cap_win_h);
        }
        SDL_Rect r;
        SDL_DisplayID di = SDL_GetDisplayForWindow(s_vk.window);
        if (!di) di = SDL_GetPrimaryDisplay();
        if (!SDL_GetDisplayBounds(di, &r)) return;
        SDL_SetWindowFullscreen(s_vk.window, false);
        SDL_SetWindowBordered(s_vk.window, false);
        SDL_SetWindowPosition(s_vk.window, r.x, r.y);
        SDL_SetWindowSize(s_vk.window, r.w, r.h > 1 ? r.h - 1 : r.h);
        s_borderless_full = 1;
    } else if (s_borderless_full) {
        SDL_SetWindowBordered(s_vk.window, true);
        if (s_cap_win_w > 0 && s_cap_win_h > 0) SDL_SetWindowSize(s_vk.window, s_cap_win_w, s_cap_win_h);
        SDL_SetWindowPosition(s_vk.window, s_cap_win_x, s_cap_win_y);
        s_borderless_full = 0;
    }
}

static void vk_window_open(const char* title)
{
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        VK_LOG("window disabled, continuing headless: SDL video init failed: %s\n", SDL_GetError());
        return;
    }
    /* RESIZABLE: a window that can be dragged to any size (GitHub #51: stuck at the guest's size); the
     * swapchain follows (vk_swapchain_lost on out-of-date), the picture is fitted by its own shape. */
    SDL_WindowFlags flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE;   /* (SDL3: shown unless SDL_WINDOW_HIDDEN) */
    const int cap_full = vk_env_on("PS3RECOMP_VK_FULLSCREEN") && vk_env_on("PS3RECOMP_VK_CAPTURE_FRIENDLY");
    /* SDL3's fullscreen with no display mode chosen is the desktop's (SDL2's FULLSCREEN_DESKTOP) */
    if (vk_env_on("PS3RECOMP_VK_FULLSCREEN") && !cap_full) flags |= SDL_WINDOW_FULLSCREEN;
    /* [wide] PS3RECOMP_VK_WINDOW_SIZE=<w>x<h>: the window's size (unset: the
     * guest's, as before); with a wide picture and no size, the picture's
     * shape at the guest's height, shrunk to fit the screen */
    int win_w = (int)s_vk.width, win_h = (int)s_vk.height;
    const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    { const char* ws = getenv("PS3RECOMP_VK_WINDOW_SIZE");
      unsigned a = 0, b = 0;
      char* e = NULL;
      if (ws && *ws) {
          a = (unsigned)strtoul(ws, &e, 10);
          if (e && (*e == 'x' || *e == 'X')) b = (unsigned)strtoul(e + 1, &e, 10);
          if (a >= 64u && b >= 64u && a <= 16384u && b <= 16384u && e && !*e) { win_w = (int)a; win_h = (int)b; }
          else VK_LOG("PS3RECOMP_VK_WINDOW_SIZE=%s: expected <w>x<h>; %ux%u\n", ws, s_vk.width, s_vk.height);
      } else {
          if (s_wide.on) win_w = (int)s_wide.cw;
#ifdef _WIN32
          /* SDL3 makes the process per-monitor DPI aware (SDL2 left it unaware, and Windows stretched the
           * window): sizes are pixels now. The default window keeps the size on screen it had at 125-300 %
           * display scaling, now sharp. (SDL_WINDOWS_DPI_AWARENESS=unaware: SDL2's way.) */
          const float cs = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
          if (cs > 1.01f && cs <= 4.0f) { win_w = (int)(win_w * cs + 0.5f); win_h = (int)(win_h * cs + 0.5f); }
#endif
          /* a window wider or taller than 90 % of the screen (a wide picture, a scaled one) is shrunk to fit */
          if (dm && dm->w > 0 && dm->h > 0 && win_w > dm->w * 9 / 10) {
              win_h = (int)((double)win_h * (dm->w * 9 / 10) / win_w + 0.5);
              win_w = dm->w * 9 / 10;
          }
          if (dm && dm->w > 0 && dm->h > 0 && win_h > dm->h * 9 / 10) {
              win_w = (int)((double)win_w * (dm->h * 9 / 10) / win_h + 0.5);
              win_h = dm->h * 9 / 10;
          }
      } }
    { SDL_PropertiesID props = SDL_CreateProperties();   /* SDL3: a centred window needs the position said */
      SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title && title[0] ? title : "ps3recomp");
      SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED);
      SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED);
      SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, win_w);
      SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, win_h);
      SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, (Sint64)flags);
      s_vk.window = props ? SDL_CreateWindowWithProperties(props) : NULL;
      SDL_DestroyProperties(props); }
    s_vk.windowed = 1;          /* so vk_window_drop also shuts SDL video down */
    if (!s_vk.window) {
        char why[256];
        snprintf(why, sizeof why, "SDL_CreateWindow failed: %s", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    s_cap_win_w = win_w; s_cap_win_h = win_h;
    if (cap_full) vk_window_borderless(1);   /* PS3RECOMP_VK_CAPTURE_FRIENDLY: see vk_window_borderless */
#ifdef _WIN32
    /* Keep the display and the PC awake while the game runs, as the D3D12 and
     * null backends do. SDL's screen-saver suspend alone did not: on 2026-11-09
     * the display went to sleep during game runs, and a player on a controller
     * gives Windows no input at all (pad input does not reset the idle timer),
     * so the screen could turn off mid-game. PS3RECOMP_KEEP_AWAKE=0 = SDL's only. */
    { const char* ka = getenv("PS3RECOMP_KEEP_AWAKE");
      if (!ka || ka[0] != '0')
          SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED); }
#endif
    Uint32 n = 0;
    const char* const* exts = SDL_Vulkan_GetInstanceExtensions(&n);   /* SDL's own strings, while video is up */
    if (!exts || n == 0 || n > 16) {
        char why[256];
        snprintf(why, sizeof why, "no Vulkan surface extensions (%s)", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    for (Uint32 i = 0; i < n; i++) s_vk.inst_exts[i] = exts[i];
    s_vk.inst_ext_count = n;
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: SDL video driver '%s', %u surface extension(s)\n",
           SDL_GetCurrentVideoDriver(), n);
}

/* Minimized: the surface has no area, so there is no swapchain to make. That
 * used to drop the window for good (the run went on headless: a black window
 * after the player minimized the game once). Now presenting pauses -- each
 * frame is submitted as a headless one and paced by the frame cap -- and the
 * swapchain is rebuilt as soon as the window has an area again. */
static int s_sc_minimized;
#define VK_SC_NO_AREA 1

/* ---- (rsx5, round 3) hitch causes around the present -----------------------
 * The swapchain acquire and present are timed on whichever thread makes them
 * (the recording worker with PS3RECOMP_VK_PRESENT_ASYNC): the longest of each
 * since the last HITCH line (acq= / qp=), and a [present] line for a call over
 * 50 ms. The acquire used to wait for ever (UINT64_MAX); PS3RECOMP_VK_ACQUIRE_MS
 * (default 100, 0 = for ever as before) bounds it -- past it the frame is
 * submitted without being shown, as a minimized window's are. */
static struct { volatile unsigned long long acq_max, qp_max; u32 n_slow, n_skip; } s_pt;
static const char* vk_disp_name(void);
static void vk_pt_note(int present, u64 ns)
{
    volatile unsigned long long* m = present ? &s_pt.qp_max : &s_pt.acq_max;
    if (ns > *m) *m = ns;                    /* a gauge: a lost race only loses a sample */
    if (ns > 50000000ull) {
        const u32 n = __atomic_add_fetch(&s_pt.n_slow, 1u, __ATOMIC_RELAXED);
        if (n <= 10u || (n & (n - 1u)) == 0u)
            vk_aio_printf(VK_AIO_ERR, "[RSX vulkan] [present] %s took %.1f ms (#%u over 50 ms; display %s)\n",
                          present ? "vkQueuePresentKHR" : "vkAcquireNextImageKHR", ns / 1e6, n, vk_disp_name());
    }
}
static u64 vk_acquire_timeout(void)
{
    static u64 t;
    if (!t) {
        const char* e = getenv("PS3RECOMP_VK_ACQUIRE_MS");
        const long v = (e && *e) ? atol(e) : 100;
        t = v <= 0 ? UINT64_MAX : (u64)v * 1000000ull;
    }
    return t;
}
/* an acquire that timed out: this frame is not shown */
static void vk_pt_skip(VkResult r)
{
    const u32 n = __atomic_add_fetch(&s_pt.n_skip, 1u, __ATOMIC_RELAXED);
    if (n <= 3u || (n & (n - 1u)) == 0u)
        vk_aio_printf(VK_AIO_ERR, "[RSX vulkan] [present] no swapchain image within %llu ms (VkResult %d, #%u;"
                      " display %s): the frame is not shown (PS3RECOMP_VK_ACQUIRE_MS)\n",
                      (unsigned long long)(vk_acquire_timeout() / 1000000ull), (int)r, n, vk_disp_name());
}

/* The display's power state (GUID_CONSOLE_DISPLAY_STATE): [display] lines, a
 * DISPLAY line in the play log at each change and disp= on HITCH lines -- so a
 * night test can say whether its hitches came with the screen asleep.
 * PS3RECOMP_DISPLAY_WATCH=0: not watched. */
#ifdef _WIN32
static volatile LONG s_disp = -1, s_disp_changed;
static volatile ULONGLONG s_disp_off_ms;          /* GetTickCount64 when it went off */
static const char* vk_disp_name(void)
{
    const LONG d = s_disp;
    return d == 0 ? "off" : d == 1 ? "on" : d == 2 ? "dimmed" : "unknown";
}
static ULONG CALLBACK vk_disp_cb(PVOID ctx, ULONG type, PVOID setting)
{
    (void)ctx;
    if (type != PBT_POWERSETTINGCHANGE || !setting) return 0;
    const unsigned char* p = (const unsigned char*)setting;   /* POWERBROADCAST_SETTING: GUID, DWORD size, data */
    DWORD len = 0, v = 0;
    memcpy(&len, p + 16, 4);
    if (len < 4) return 0;
    memcpy(&v, p + 20, 4);
    if (InterlockedExchange(&s_disp, (LONG)v) != (LONG)v) {
        if (v == 0) s_disp_off_ms = GetTickCount64();
        InterlockedExchange(&s_disp_changed, 1);
        vk_aio_printf(VK_AIO_ERR, "[RSX vulkan] [display] %s\n", vk_disp_name());
    }
    return 0;
}
static void vk_disp_watch(void)
{
    const char* e = getenv("PS3RECOMP_DISPLAY_WATCH");
    if (e && e[0] == '0') return;
    HMODULE m = LoadLibraryA("powrprof.dll");
    typedef DWORD (WINAPI* reg_fn)(const GUID*, DWORD, HANDLE, void**);
    reg_fn reg = m ? (reg_fn)(void*)GetProcAddress(m, "PowerSettingRegisterNotification") : NULL;
    if (!reg) return;
    /* DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS: the callback (fired once now, then on each change) */
    static struct { ULONG (CALLBACK* cb)(PVOID, ULONG, PVOID); PVOID ctx; } params = { vk_disp_cb, NULL };
    static const GUID display_state = { 0x6FE69556, 0x704A, 0x47A0, { 0x8F, 0x24, 0xC2, 0x8D, 0x93, 0x6F, 0xDA, 0x47 } };
    void* h = NULL;
    if (reg(&display_state, 2u /* DEVICE_NOTIFY_CALLBACK */, (HANDLE)&params, &h) != ERROR_SUCCESS)
        VK_LOG("display state not watched (PowerSettingRegisterNotification failed)\n");
}
#else
static const char* vk_disp_name(void) { return "unknown"; }
static void vk_disp_watch(void) {}
#endif
/* With the display off (for 2 s: not a flicker), a frame is not presented. The
 * night tests of 2026-11-10 (display asleep) caught vkQueuePresentKHR itself
 * blocking 250-500 ms, and the RSX thread's texture creates waiting on the same
 * driver lock meanwhile -- the "0.0 MB re-uploads that took 450 ms". Nobody can
 * see the frame; it is still drawn, post-processed and submitted, only the
 * swapchain is not fed, and presents resume with the first frame after the
 * display comes back on. PS3RECOMP_VK_PRESENT_DARK=1: present anyway, as before. */
static int vk_display_dark(void)
{
#ifdef _WIN32
    static int keep = -1;
    if (keep < 0) { const char* e = getenv("PS3RECOMP_VK_PRESENT_DARK"); keep = (e && e[0] == '1') ? 1 : 0; }
    if (keep || s_disp != 0) return 0;
    return GetTickCount64() - s_disp_off_ms >= 2000u;
#else
    return 0;
#endif
}
static void vk_dark_note(int dark)
{
    static int was;
    if (dark == was) return;
    was = dark;
    vk_aio_printf(VK_AIO_ERR, dark ? "[RSX vulkan] [present] the display is off: frames are drawn but not presented"
                                     " (PS3RECOMP_VK_PRESENT_DARK=1 presents anyway)\n"
                                   : "[RSX vulkan] [present] the display is on: presenting again\n");
}

/* The RSX thread's longest single backend call of the frame among the ones that
 * can block in the driver (texture create/upload/release, a completed batch's
 * frees): slow=<what>:<ms> on the HITCH line. Its log writes: io=. */
static struct { const char* what; u64 ns; } s_slow;
static u64 s_io_ns;
static void vk_slow_note(const char* what, u64 t0)
{
    const u64 d = ps3_ft_now() - t0;
    if (d > s_slow.ns) { s_slow.ns = d; s_slow.what = what; }
}

/* ---- Screenshots from the game's own image: PS3RECOMP_SHOT_REQ=<file> ------
 * A window capture (PrintWindow, tools/window_shot.ps1) comes back black while
 * the display sleeps: a night test's waitimg timed out and every picture check
 * flagged -- and hammering a sleeping display with captures stalled the game.
 * Here a test writes the PNG path it wants into <file>; the log writer (vk_aio,
 * every 50 ms) takes the request; the next present copies the image the window
 * gets -- the swapchain image after the blit and the overlay, what PrintWindow
 * returned; the display image when there is no swapchain -- into a host buffer;
 * once that frame's fence has passed the log writer encodes the PNG and renames
 * it into place. <file>.ready (made at start) says this game serves requests. */
enum { SHOT_IDLE, SHOT_REQ, SHOT_ARMED, SHOT_RECORDED, SHOT_READY };
static struct {
    char req[600], out[600];
    volatile int state;
    vk_buffer buf;
    VkFence fence;
    u32 w, h;
    int bgra, disp_bgra, sc_bgra, can_read_sc;
    unsigned long long n;
    int half;                    /* this request: a half-size picture (a clip frame) */
} s_shot;
/* (night 2026-12-01) clips: a request "clip <frames> <every_ms> <path prefix>" makes <prefix>_00.png ..
 * half-size pictures, one every <every_ms> (the writer's 50 ms rhythm at best): a test sees motion (a frozen
 * picture, a character that stopped animating) without a capture tool. */
static struct { int left, idx, every_ms; unsigned long long due_ms; char prefix[560]; } s_clip;
static unsigned long long vk_shot_ms(void)
{
#ifdef _WIN32
    return (unsigned long long)GetTickCount64();
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000ull + (unsigned long long)t.tv_nsec / 1000000ull;
#endif
}
typedef struct { char out[600]; unsigned char* px; u32 w, h; } vk_shot_job;
static volatile int s_shot_enc;          /* (freeze-events) PNG encoders running */
#ifdef _WIN32
static DWORD WINAPI vk_shot_encode(LPVOID p)
#else
static void* vk_shot_encode(void* p)
#endif
{
    vk_shot_job* j = (vk_shot_job*)p;
    /* (freeze-events) PS3RECOMP_SHOT_ENC (default 1): the encoders take turns, one at a time -- a 16-frame clip
     * started 16 PNG encoders (stb, ~40-100 ms of CPU each) in two seconds, on the same cores as the game's main and
     * pool threads. 0 = as before (each at once). =2: one at a time at the lowest priority -- NOT the default: on the
     * suite's 6-CPU mask main then sat 50-220 ms off-CPU outside every timed wait during clips (frz2 fly; an encoder
     * preempted while holding a lock main needs, the process heap's most likely: stb mallocs all the time). */
    static int serial = -1;
    if (serial < 0) { const char* e = getenv("PS3RECOMP_SHOT_ENC"); serial = !(e && e[0] == '0') ? (e && e[0] == '2' ? 2 : 1) : 0; }
#ifdef _WIN32
    static SRWLOCK enc_lock = SRWLOCK_INIT;
    if (serial == 2) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    if (serial) AcquireSRWLockExclusive(&enc_lock);
#else
    static pthread_mutex_t enc_lock = PTHREAD_MUTEX_INITIALIZER;
    if (serial) pthread_mutex_lock(&enc_lock);
#endif
    __atomic_add_fetch(&s_shot_enc, 1, __ATOMIC_RELAXED);
    char tmp[620];
    snprintf(tmp, sizeof tmp, "%s.tmp", j->out);
    remove(tmp);
    int ok = rsx_image_save_png(tmp, j->px, j->w, j->h, j->w * 4u);
#ifdef _WIN32
    if (ok) ok = MoveFileExA(tmp, j->out, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    if (ok) ok = rename(tmp, j->out) == 0;
#endif
    __atomic_sub_fetch(&s_shot_enc, 1, __ATOMIC_RELAXED);
#ifdef _WIN32
    if (serial) ReleaseSRWLockExclusive(&enc_lock);
#else
    if (serial) pthread_mutex_unlock(&enc_lock);
#endif
    vk_aio_printf(VK_AIO_ERR, "[RSX vulkan] [shot] %s %ux%u%s\n", j->out, j->w, j->h, ok ? "" : " FAILED");
    free(j->px); free(j);
    return 0;
}
/* the log writer's side: take a request, encode a finished copy */
static void vk_shot_poll(void)
{
    const int st = __atomic_load_n(&s_shot.state, __ATOMIC_ACQUIRE);
    if (st == SHOT_READY) {
        const int half = s_shot.half && s_shot.w >= 2 && s_shot.h >= 2;
        const u32 w = half ? s_shot.w / 2u : s_shot.w, h = half ? s_shot.h / 2u : s_shot.h;
        const u32 sw = s_shot.w;
        const unsigned char* src = (const unsigned char*)s_shot.buf.ptr;
        unsigned char* px = (unsigned char*)malloc((size_t)w * h * 4u);
        int ok = 0;
        if (px && src) {
            const int r = s_shot.bgra ? 2 : 0, b = s_shot.bgra ? 0 : 2;
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    unsigned char* d = px + ((size_t)y * w + x) * 4u;
                    if (half) {
                        const unsigned char* s0 = src + ((size_t)(2u * y) * sw + 2u * x) * 4u;
                        const unsigned char* s1 = s0 + (size_t)sw * 4u;
                        d[0] = (unsigned char)((s0[r] + s0[4 + r] + s1[r] + s1[4 + r] + 2) >> 2);
                        d[1] = (unsigned char)((s0[1] + s0[5] + s1[1] + s1[5] + 2) >> 2);
                        d[2] = (unsigned char)((s0[b] + s0[4 + b] + s1[b] + s1[4 + b] + 2) >> 2);
                    } else {
                        const unsigned char* s = src + ((size_t)y * sw + x) * 4u;
                        d[0] = s[r]; d[1] = s[1]; d[2] = s[b];
                    }
                    d[3] = 255;
                }
            /* (night 2026-12-01) the PNG is made on a thread of its own: encoded here, on the log writer, it held
             * every log write of the game for ~200 ms (the suite's routes showed a 190-220 ms hitch at each shot) */
            vk_shot_job* j = (vk_shot_job*)malloc(sizeof *j);
            if (j) {
                snprintf(j->out, sizeof j->out, "%s", s_shot.out);
                j->px = px; j->w = w; j->h = h; px = NULL; ok = 1;
#ifdef _WIN32
                HANDLE t = CreateThread(NULL, 1u << 20, vk_shot_encode, j, 0, NULL);
                if (t) CloseHandle(t); else { px = j->px; free(j); ok = 0; }
#else
                pthread_t t;
                if (pthread_create(&t, NULL, vk_shot_encode, j) == 0) pthread_detach(t); else { px = j->px; free(j); ok = 0; }
#endif
            }
        }
        free(px);
        s_shot.n++;
        /* (GitHub #174) PS3RECOMP_HUD_SCALE_SHOTS=<p>,<p>,...: test switch, after each game-side shot the HUD scale
         * takes the list's next value (one run shows 100% / 75% / 120% in its shots) */
        { static int hn = -1; static char hl[96]; static const char* hp;
          if (hn < 0) { const char* e = getenv("PS3RECOMP_HUD_SCALE_SHOTS"); hn = e && *e; if (hn) { snprintf(hl, sizeof hl, "%s", e); hp = hl; } }
          if (hn && hp && *hp) { char v[16]; size_t k = 0;
              while (*hp && *hp != ',' && k < sizeof v - 1) v[k++] = *hp++;
              v[k] = 0; if (*hp == ',') hp++;
              ps3_setting_apply("PS3RECOMP_HUD_SCALE", v); } }
        if (!ok) vk_aio_printf(VK_AIO_ERR, "[RSX vulkan] [shot] %s %ux%u FAILED\n", s_shot.out, w, h);
        __atomic_store_n(&s_shot.state, SHOT_IDLE, __ATOMIC_RELEASE);
        return;
    }
    if (st != SHOT_IDLE) return;
    if (s_clip.left > 0) {
        const unsigned long long now = vk_shot_ms();
        if (now < s_clip.due_ms) return;
        snprintf(s_shot.out, sizeof s_shot.out, "%s_%02d.png", s_clip.prefix, s_clip.idx);
        s_clip.idx++; s_clip.left--;
        s_clip.due_ms += (unsigned long long)s_clip.every_ms;
        if (s_clip.due_ms < now) s_clip.due_ms = now;   /* behind: the next one as soon as it can */
        s_shot.half = 1;
        __atomic_store_n(&s_shot.state, SHOT_REQ, __ATOMIC_RELEASE);
        return;
    }
    FILE* f = fopen(s_shot.req, "rb");
    if (!f) return;
    char path[600];
    size_t n = fread(path, 1, sizeof path - 1, f);
    fclose(f);
    remove(s_shot.req);
    path[n] = 0;
    char* p = path;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;   /* a BOM */
    size_t k = strlen(p);
    while (k && (p[k - 1] == '\r' || p[k - 1] == '\n' || p[k - 1] == ' ' || p[k - 1] == '\t')) p[--k] = 0;
    if (!k) return;
    { int cn = 0, ce = 0, used = 0;
      if (!strncmp(p, "clip ", 5) && sscanf(p + 5, "%d %d %n", &cn, &ce, &used) >= 2 && used > 0 && cn > 0 &&
          strlen(p + 5 + used) < sizeof s_clip.prefix) {
          snprintf(s_clip.prefix, sizeof s_clip.prefix, "%s", p + 5 + used);
          s_clip.idx = 0; s_clip.every_ms = ce < 10 ? 10 : ce; s_clip.left = cn > 300 ? 300 : cn;
          s_clip.due_ms = vk_shot_ms();
          vk_shot_poll();                         /* the first frame now */
          return;
      } }
    memcpy(s_shot.out, p, k + 1);
    s_shot.half = 0;
    __atomic_store_n(&s_shot.state, SHOT_REQ, __ATOMIC_RELEASE);
}
/* The RSX thread, before the present: a buffer for a new request */
static void vk_destroy_buffer(vk_buffer* b);
static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage);
static void vk_shot_arm(void)
{
    if (__atomic_load_n(&s_shot.state, __ATOMIC_ACQUIRE) != SHOT_REQ) return;
    const vk_image* di = vk_disp_img();
    const VkDeviceSize sc_px = (VkDeviceSize)s_vk.sc_extent.width * s_vk.sc_extent.height;
    const VkDeviceSize di_px = (VkDeviceSize)vk_disp_w() * vk_disp_h();
    const VkDeviceSize need = (sc_px > di_px ? sc_px : di_px) * 4u;
    s_shot.disp_bgra = di->fmt == VK_FORMAT_B8G8R8A8_UNORM || di->fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (s_shot.buf.size < need) {
        if (s_shot.buf.buf) { vk_tq_sync(); vk_destroy_buffer(&s_shot.buf); }   /* nothing records into it now */
        if (vk_create_host_buffer(&s_shot.buf, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            VK_LOG("[shot] no %llu KB host buffer: the request is dropped\n", (unsigned long long)(need >> 10));
            __atomic_store_n(&s_shot.state, SHOT_IDLE, __ATOMIC_RELEASE);
            return;
        }
    }
    __atomic_store_n(&s_shot.state, SHOT_ARMED, __ATOMIC_RELEASE);
}
/* The presenting thread, in the frame's command buffer: copy `img` (in layout
 * `now`, left in it) when a request is armed. */
static void vk_shot_record(VkCommandBuffer cmd, VkImage img, VkImageLayout now, u32 w, u32 h, int bgra,
                           VkFence fence)
{
    if (__atomic_load_n(&s_shot.state, __ATOMIC_ACQUIRE) != SHOT_ARMED) return;
    if (!img || !w || !h || (VkDeviceSize)w * h * 4u > s_shot.buf.size) return;   /* stays armed */
    const VkImageLayout rd = now == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL
                                                            : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = now, .newLayout = rd,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { w, h, 1 },
    };
    pvkCmdCopyImageToBuffer(cmd, img, rd, s_shot.buf.buf, 1, &region);
    VkBufferMemoryBarrier hb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_shot.buf.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = 0;
    b.oldLayout = rd; b.newLayout = now;
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 1, &hb, 1, &b);
    s_shot.w = w; s_shot.h = h; s_shot.bgra = bgra; s_shot.fence = fence;
    __atomic_store_n(&s_shot.state, SHOT_RECORDED, __ATOMIC_RELEASE);
}
/* The RSX thread, after waiting for `fence`: the copy is in the buffer */
static void vk_invalidate(vk_buffer* b);
static void vk_seq_fence_done(VkFence fence);
static void vk_shot_fence_done(VkFence fence)
{
    vk_seq_fence_done(fence);                /* (st1) PS3RECOMP_SHOT_SEQ (a call, no branch) */
    vk_fgcap_fence_done(fence);              /* (fg2) PS3RECOMP_FG_CAP (a call, no branch) */
    if (__atomic_load_n(&s_shot.state, __ATOMIC_ACQUIRE) != SHOT_RECORDED || s_shot.fence != fence) return;
    vk_invalidate(&s_shot.buf);
    __atomic_store_n(&s_shot.state, SHOT_READY, __ATOMIC_RELEASE);
    vk_aio_write(VK_AIO_ERR, "", 0, 1);       /* wake the writer: it encodes */
}
/* (glitch064) PS3RECOMP_VK_LUMALOG=<file> (diagnostic, off): one line per shown frame -- the mean R G B
 * (0..255) of a 16x9 grid of single pixels of the display image (the game's picture with its HUD, before
 * the upscale and the PC overlay), and the engine's frame number -- for tools/lumaglitch.py, which finds
 * one-frame flashes. The 144 pixels go into one of 8 host-buffer slots with the frame's own commands and
 * are read 8 presents later (2 frames in flight: long finished), so the probe never waits for the GPU. */
#define VK_LUMA_SLOTS 8u
/* (flicker, 2026-11-29) PS3RECOMP_VK_LUMALOG_CELLS: =1 adds the 144 pixels' luma to each line (tools/lumacells.py);
 * =N (32..256) samples an N x N*9/16 grid instead and also writes every frame's grid as RGB to <file>.rgb
 * (per frame: u32 present, u32 engine frame, then N*M*3 bytes) for tools/lumaframes.py (sheets of consecutive frames). */
static struct { int on, cells; u32 gw, gh, px; FILE* f; FILE* rgb; vk_buffer buf; VkBufferImageCopy* rg; u32 n;
                u32 frame[VK_LUMA_SLOTS]; u8 bgra[VK_LUMA_SLOTS]; } s_luma = { -1 };
u32 rsx_draw_engine_frame_no(void);   /* rsx_draw_engine.c */
static void vk_luma_record(VkCommandBuffer cmd, VkImage img, u32 w, u32 h, int bgra)
{
    if (__builtin_expect(s_luma.on < 0, 0)) {
        const char* e = getenv("PS3RECOMP_VK_LUMALOG");
        const char* c = getenv("PS3RECOMP_VK_LUMALOG_CELLS");
        const int cv = (c && *c) ? atoi(c) : 0;
        s_luma.on = 0;
        s_luma.cells = cv == 1;
        s_luma.gw = 16u; s_luma.gh = 9u;
        if (cv >= 32 && cv <= 256) { s_luma.gw = (u32)cv; s_luma.gh = (u32)cv * 9u / 16u; }
        s_luma.px = s_luma.gw * s_luma.gh;
        s_luma.rg = (VkBufferImageCopy*)calloc(s_luma.px, sizeof *s_luma.rg);
        if (e && *e && s_luma.rg && (s_luma.f = fopen(e, "w")) != NULL &&
            !vk_create_host_buffer(&s_luma.buf, (VkDeviceSize)VK_LUMA_SLOTS * s_luma.px * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            s_luma.on = 1;
            if (cv >= 32) {
                char rp[700];
                snprintf(rp, sizeof rp, "%s.rgb", e);
                s_luma.rgb = fopen(rp, "wb");
            }
            VK_LOG("[luma] per-frame picture brightness -> %s (%ux%u pixels%s)\n", e, s_luma.gw, s_luma.gh,
                   s_luma.rgb ? ", RGB frames to .rgb" : s_luma.cells ? ", luma per pixel" : "");
        }
    }
    if (!s_luma.on || !img || w < s_luma.gw || h < s_luma.gh) return;
    const u32 PX = s_luma.px;
    const u32 slot = s_luma.n % VK_LUMA_SLOTS;
    if (s_luma.n >= VK_LUMA_SLOTS) {             /* this slot's frame finished long ago: log it */
        vk_invalidate(&s_luma.buf);
        const u8* p = (const u8*)s_luma.buf.ptr + (size_t)slot * PX * 4u;
        const int sw = s_luma.bgra[slot];
        u64 s[3] = { 0, 0, 0 };
        for (u32 i = 0; i < PX; i++) { s[0] += p[i * 4u]; s[1] += p[i * 4u + 1u]; s[2] += p[i * 4u + 2u]; }
        const u64 r = sw ? s[2] : s[0], b = sw ? s[0] : s[2];
        const u32 pres = s_luma.n - VK_LUMA_SLOTS;
        fprintf(s_luma.f, "%u %u %.1f %.1f %.1f", pres, s_luma.frame[slot],
                r / (double)PX, s[1] / (double)PX, b / (double)PX);
        if (s_luma.cells)                        /* each pixel's luma, row by row, for tools/lumacells.py */
            for (u32 i = 0; i < PX; i++) {
                const u8* q = p + i * 4u;
                fprintf(s_luma.f, "%s%u", i ? "," : " ", (2u * q[sw ? 2 : 0] + 5u * q[1] + q[sw ? 0 : 2]) >> 3);
            }
        fputc('\n', s_luma.f);
        if (s_luma.rgb) {
            u8 tmp[256 * 3];
            const u32 hd[2] = { pres, s_luma.frame[slot] };
            fwrite(hd, sizeof hd, 1, s_luma.rgb);
            for (u32 y = 0; y < s_luma.gh; y++) {
                for (u32 x = 0; x < s_luma.gw; x++) {
                    const u8* q = p + ((size_t)y * s_luma.gw + x) * 4u;
                    tmp[x * 3u] = q[sw ? 2 : 0]; tmp[x * 3u + 1u] = q[1]; tmp[x * 3u + 2u] = q[sw ? 0 : 2];
                }
                fwrite(tmp, 3u, s_luma.gw, s_luma.rgb);
            }
        }
        if ((s_luma.n & 63u) == 0) { fflush(s_luma.f); if (s_luma.rgb) fflush(s_luma.rgb); }
    }
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy* rg = s_luma.rg;
    for (u32 y = 0, i = 0; y < s_luma.gh; y++)
        for (u32 x = 0; x < s_luma.gw; x++, i++) {
            memset(&rg[i], 0, sizeof rg[i]);
            rg[i].bufferOffset = ((VkDeviceSize)slot * PX + i) * 4u;
            rg[i].imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            rg[i].imageOffset = (VkOffset3D){ (int32_t)((2u * x + 1u) * w / (2u * s_luma.gw)),
                                              (int32_t)((2u * y + 1u) * h / (2u * s_luma.gh)), 0 };
            rg[i].imageExtent = (VkExtent3D){ 1, 1, 1 };
        }
    pvkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_GENERAL, s_luma.buf.buf, PX, rg);
    VkBufferMemoryBarrier hb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_luma.buf.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 0, NULL, 1, &hb, 1, &b);
    s_luma.frame[slot] = rsx_draw_engine_frame_no();
    s_luma.bgra[slot] = (u8)(bgra != 0);
    s_luma.n++;
}
/* Backend init: the request file, its .ready marker, the writer's poll */
static void vk_shot_init(void)
{
    const char* e = getenv("PS3RECOMP_SHOT_REQ");
    if (!e || !*e || strlen(e) >= sizeof s_shot.req - 8) return;
    snprintf(s_shot.req, sizeof s_shot.req, "%s", e);
    s_aio.poll = vk_shot_poll;               /* the writer then sleeps 50 ms at most */
    if (!vk_aio_start()) {
        s_aio.poll = NULL; s_shot.req[0] = 0;
        VK_LOG("[shot] PS3RECOMP_SHOT_REQ needs the log writer (PS3RECOMP_LOG_ASYNC=0): no game-side shots\n");
        return;
    }
    vk_aio_write(VK_AIO_ERR, "", 0, 1);      /* a writer already asleep: wake it into the 50 ms rhythm */
    char ready[620];
    snprintf(ready, sizeof ready, "%s.ready", s_shot.req);
    FILE* f = fopen(ready, "wb");
    if (f) { fputs("1\n", f); fclose(f); }
    VK_LOG("[shot] game-side screenshots: requests in %s\n", s_shot.req);
}

/* ---- (st1) PS3RECOMP_SHOT_SEQ=<dir>[,<count>[,<rise>]]: a frame-exact picture sequence -------------
 * DIAGNOSTIC for picture A/Bs of two runs (Edge on / off through a cutscene). Every presented frame's
 * display image (the game's own picture at its internal size: before postfx, the window blit and the
 * HUD) is copied in the frame's own command buffer and written as <dir>/f<n>.ppm once that frame's
 * fence has passed, n = 0, 1, ... in present order, for <count> frames (default 3000) from the trigger:
 * the <rise>-th time (default 2) the guest draws of a frame go above 2500 after 120 or more frames in a
 * row below 500 (frames of 500..2500 between keep it armed; the opening: rise 1 = the title menu,
 * rise 2 = the first cutscene after the montage).
 * <dir>/frames.tsv: one line per present from the start (present number, guest draws, sequence
 * number or -1). With the frame-stepped clock a frame's guest time is fixed, so two runs' sequences
 * align to within the trigger's frame (tools: work/bench/st1/seqcmp.py searches the offset). Four
 * host-cached copies ((rx1) up to three frames in flight; three before); the RSX thread waits for none: a frame with no free copy
 * is counted and logged. Off (unset): one load and a return in each of the four hooks. */
static struct {
    int on;                                  /* -1 unread, 0 off, 1 on */
    char dir[400];
    u32 count, rise, quiet, rises, present;
    volatile int active;                     /* the RSX thread starts it, the presenting thread reads it */
    u32 rec_n, missed;                       /* presenting thread: frames recorded so far, frames without a copy */
    u32 w, h; int bgra;
    struct { vk_buffer buf; VkFence fence; u32 w, h, n; int bgra; volatile int state; } s[4];   /* (rx1) 4: three frames in flight */
    FILE* tsv;
} s_seq = { .on = -1 };
static int vk_seq_host_cached(vk_buffer* b, VkDeviceSize size)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                               .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf) != VK_SUCCESS) return -1;
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, cac = VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                coh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, vis | cac | coh, &type) == 0) b->coherent = 1;
    else if (vk_find_memory_type(req.memoryTypeBits, vis | cac, &type) == 0) b->coherent = 0;
    else if (vk_find_memory_type(req.memoryTypeBits, vis | coh, &type) == 0) b->coherent = 1;
    else return -1;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                 .memoryTypeIndex = type };
    if (pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem) != VK_SUCCESS) return -1;
    if (pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0) != VK_SUCCESS) return -1;
    if (pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr) != VK_SUCCESS) return -1;
    b->size = size;
    return 0;
}
u32 rsx_vulkan_backend_guest_draws(void);
/* The RSX thread, after each present: the trigger (and the buffers, once) */
static __attribute__((noinline)) void vk_seq_frame(void)
{
    if (s_seq.on == 0) return;
    if (s_seq.on < 0) {
        const char* e = getenv("PS3RECOMP_SHOT_SEQ");
        s_seq.on = 0;
        if (!e || !*e) return;
        char tmp[400]; snprintf(tmp, sizeof tmp, "%s", e);
        char* c1 = strchr(tmp, ',');
        s_seq.count = 3000u; s_seq.rise = 2u;
        if (c1) { *c1 = 0; s_seq.count = (u32)strtoul(c1 + 1, NULL, 10);
                  char* c2 = strchr(c1 + 1, ','); if (c2) s_seq.rise = (u32)strtoul(c2 + 1, NULL, 10); }
        snprintf(s_seq.dir, sizeof s_seq.dir, "%s", tmp);
        char p[480]; snprintf(p, sizeof p, "%s/frames.tsv", s_seq.dir);
        s_seq.tsv = fopen(p, "w");
        if (!s_seq.tsv) { VK_LOG("[seq] cannot write %s: off\n", p); return; }
        s_seq.on = 1;
        VK_LOG("[seq] picture sequence: %u frames from rise %u -> %s\n", s_seq.count, s_seq.rise, s_seq.dir);
    }
    const u32 d = rsx_vulkan_backend_guest_draws();
    const u32 pn = s_seq.present++;
    if (!s_seq.active) {
        if (d > 2500u && s_seq.quiet >= 120u) {   /* quiet: armed by 120 frames below 500 in a row, until the rise */
            s_seq.rises++;
            VK_LOG("[seq] rise %u at present %u (%u draws, %u quiet frames before)\n", s_seq.rises, pn, d, s_seq.quiet);
            if (s_seq.rises >= s_seq.rise) {
                const vk_image* di = vk_disp_img();
                s_seq.w = vk_disp_w(); s_seq.h = vk_disp_h();
                s_seq.bgra = di->fmt == VK_FORMAT_B8G8R8A8_UNORM || di->fmt == VK_FORMAT_B8G8R8A8_SRGB;
                { u32 fw = 0, fh = 0;   /* (fx3) PS3RECOMP_FG_SEQ: frame generation's pictures (RGBA8, the shown size) */
                  if (vk_fg_seq_size(&fw, &fh)) { s_seq.w = fw; s_seq.h = fh; s_seq.bgra = 0; } }
                int ok = 1;
                for (int k = 0; k < 4 && ok; k++)
                    ok = vk_seq_host_cached(&s_seq.s[k].buf, (VkDeviceSize)s_seq.w * s_seq.h * 4u) == 0;
                if (!ok) { VK_LOG("[seq] no host buffers: off\n"); s_seq.on = 0; return; }
                VK_LOG("[seq] started: display image %ux%u (%s)\n", s_seq.w, s_seq.h, s_seq.bgra ? "BGRA" : "RGBA");
                __atomic_store_n(&s_seq.active, 1, __ATOMIC_RELEASE);
            }
        }
        if (d > 2500u) s_seq.quiet = 0;
        else if (d < 500u) s_seq.quiet++;
        else if (s_seq.quiet < 120u) s_seq.quiet = 0;   /* 500..2500 (a title fading in): keeps an armed trigger */
    }
    fprintf(s_seq.tsv, "%u\t%u\t%d\n", pn, d, s_seq.active ? (int)s_seq.rec_n : -1);
    if ((pn & 255u) == 0u) fflush(s_seq.tsv);
}
/* The presenting thread, in the frame's command buffer: copy the display image (GENERAL, left in it) */
static __attribute__((noinline)) void vk_seq_record(VkCommandBuffer cmd, VkImage img, u32 w, u32 h, VkFence fence)
{
    if (s_seq.on <= 0 || !__atomic_load_n(&s_seq.active, __ATOMIC_ACQUIRE) || s_seq.rec_n >= s_seq.count) return;
    if (!img || w != s_seq.w || h != s_seq.h) { s_seq.missed++; return; }
    int k = 0;
    while (k < 4 && __atomic_load_n(&s_seq.s[k].state, __ATOMIC_ACQUIRE) != 0) k++;
    if (k == 4) { s_seq.missed++; VK_LOG("[seq] frame %u: no free copy (missed %u)\n", s_seq.rec_n, s_seq.missed); s_seq.rec_n++; return; }
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
    pvkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_GENERAL, s_seq.s[k].buf.buf, 1, &region);
    VkBufferMemoryBarrier hb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_seq.s[k].buf.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = 0;
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 1, &hb, 1, &b);
    s_seq.s[k].fence = fence; s_seq.s[k].w = w; s_seq.s[k].h = h; s_seq.s[k].n = s_seq.rec_n++; s_seq.s[k].bgra = s_seq.bgra;
    __atomic_store_n(&s_seq.s[k].state, 1, __ATOMIC_RELEASE);
}
/* The RSX thread, after waiting for `fence`: write the copies made under it */
static __attribute__((noinline)) void vk_seq_fence_done(VkFence fence)
{
    if (s_seq.on <= 0) return;
    for (int k = 0; k < 4; k++) {
        if (__atomic_load_n(&s_seq.s[k].state, __ATOMIC_ACQUIRE) != 1 || s_seq.s[k].fence != fence) continue;
        vk_buffer* bf = &s_seq.s[k].buf;
        if (!bf->coherent) {
            VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = bf->mem, .offset = 0, .size = VK_WHOLE_SIZE };
            pvkInvalidateMappedMemoryRanges(s_vk.device, 1, &r);
        }
        const u32 w = s_seq.s[k].w, h = s_seq.s[k].h;
        static unsigned char* rgb; static size_t cap;
        const size_t need = (size_t)w * h * 3u;
        if (cap < need) { free(rgb); rgb = (unsigned char*)malloc(need); cap = rgb ? need : 0; }
        if (rgb) {
            const unsigned char* src = (const unsigned char*)bf->ptr;
            const int bg = s_seq.s[k].bgra;
            for (size_t i = 0, n = (size_t)w * h; i < n; i++) {
                const unsigned char* q = src + i * 4u;
                rgb[3 * i] = bg ? q[2] : q[0]; rgb[3 * i + 1] = q[1]; rgb[3 * i + 2] = bg ? q[0] : q[2];
            }
            char p[480]; snprintf(p, sizeof p, "%s/f%05u.ppm", s_seq.dir, s_seq.s[k].n);
            FILE* f = fopen(p, "wb");
            if (f) { fprintf(f, "P6\n%u %u\n255\n", w, h); fwrite(rgb, 1, need, f); fclose(f); }
        }
        if (s_seq.s[k].n + 1u == s_seq.count) { VK_LOG("[seq] done: %u frames, %u missed\n", s_seq.count, s_seq.missed); fflush(s_seq.tsv); }
        __atomic_store_n(&s_seq.s[k].state, 0, __ATOMIC_RELEASE);
    }
}

/* (hotfix) frame generation off for the rest of the session: the swapchain came with more images than the backend's 8
 * (another Vulkan layer, e.g. lsfg-vk, adds its own). Read by vk_fg_present.inc. */
static int s_fg_block;
static int vk_fg_sc_extra(void);   /* (fx3) vk_fg_present.inc */
static int vk_fg_fifo(void);       /* (fg2) frame generation on: FIFO */
static int vk_create_swapchain(void)
{
    vk_fgp_flush();                              /* (fx3) frame generation's pending presents go to the old one first */
    vk_fgpw_drain();                             /* (fg2) PS3RECOMP_FG_PWAIT */
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_vk.phys, s_vk.surface, &caps),
             "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        VK_LOG("swapchain images cannot be blit destinations\n"); return -1;
    }

    /* The whole list, however long. It used to be read into 64 slots and a longer list counted as a
     * failure (VK_INCOMPLETE = VkResult 5), which dropped the window: sound, no picture. That is
     * what the log of GitHub #54 shows for a Wayland surface (Hyprland, Mesa RADV; #44 the same): Mesa
     * lists a Wayland surface's formats once per colour space. An X11 surface lists a handful, which is
     * why SDL_VIDEODRIVER=x11 worked. */
    u32 nf = 0;
    VkSurfaceFormatKHR* fmts = NULL;
    for (int tries = 0; ; tries++) {
        VK_CHECK(pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, NULL),
                 "vkGetPhysicalDeviceSurfaceFormatsKHR");
        if (nf == 0) { VK_LOG("surface reports no formats\n"); return -1; }
        fmts = (VkSurfaceFormatKHR*)malloc((size_t)nf * sizeof *fmts);
        if (!fmts) { VK_LOG("surface formats: out of memory (%u)\n", nf); return -1; }
        const VkResult fr = pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, fmts);
        /* INCOMPLETE: the list grew between the two calls. Ask again; after a few tries what was read
         * is a valid part of the list and is used as it is. */
        if (fr == VK_SUCCESS || (fr == VK_INCOMPLETE && tries >= 3 && nf)) break;
        free(fmts); fmts = NULL;
        if (fr != VK_INCOMPLETE || nf == 0) {
            VK_LOG("vkGetPhysicalDeviceSurfaceFormatsKHR failed (VkResult %d)\n", (int)fr); return -1;
        }
    }
    /* UNORM, not SRGB: the offscreen target holds the guest's values as-is. Of the entries with that
     * format, the plain sRGB colour space (a long list also has the same format with HDR / wide-gamut
     * colour spaces, which need an extension this instance does not enable). */
    VkSurfaceFormatKHR fmt = fmts[0];
    if (nf == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        fmt.format = VK_FORMAT_B8G8R8A8_UNORM;
        fmt.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    } else {
        static const VkFormat pref[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
        int found = 0;
        for (int srgb_only = 1; srgb_only >= 0 && !found; srgb_only--)
            for (size_t k = 0; k < 2 && !found; k++)
                for (u32 i = 0; i < nf; i++)
                    if (fmts[i].format == pref[k] &&
                        (!srgb_only || fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)) {
                        fmt = fmts[i]; found = 1; break;
                    }
        if (!found)                           /* neither format: any entry in the sRGB colour space */
            for (u32 i = 0; i < nf; i++)
                if (fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { fmt = fmts[i]; break; }
    }
    free(fmts);
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, fmt.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        VK_LOG("swapchain format %d cannot be a blit destination\n", (int)fmt.format); return -1;
    }

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        int w = 0, hh = 0;
        SDL_GetWindowSizeInPixels(s_vk.window, &w, &hh);
        ext.width = (u32)w; ext.height = (u32)hh;
        if (ext.width  < caps.minImageExtent.width)  ext.width  = caps.minImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.width  > caps.maxImageExtent.width)  ext.width  = caps.maxImageExtent.width;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    if (!ext.width || !ext.height) return VK_SC_NO_AREA;   /* minimized: see s_sc_minimized */

    u32 count = caps.minImageCount + 1;
    /* (fx3) frame generation holds two images at once (the generated frame's and the real one's; the spec lets an
     * application count on only imageCount - minImageCount acquired at a time) while the pacing thread still holds the
     * last frame's: two more */
    count += (u32)vk_fg_sc_extra();
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;   /* (hotfix) the backend keeps at most 8 swapchain images */

    static const VkCompositeAlphaFlagBitsKHR alphas[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (size_t k = 0; k < 4; k++)
        if (caps.supportedCompositeAlpha & alphas[k]) { alpha = alphas[k]; break; }

    /* Present mode. FIFO (vsync) queues finished frames behind the display: with
     * three images and two frames in flight, up to 2-3 frames waited between the
     * game reading the controller and the picture showing it (feedback: "input lag
     * using the controller", 2026-11-07). MAILBOX shows the newest finished frame
     * at the next refresh and drops a waiting one -- no tearing, no queue -- and
     * the frame cap (vk_frame_limit) does the pacing. PS3RECOMP_VK_PRESENT=fifo |
     * mailbox | immediate; default mailbox where the driver has it, else fifo. */
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;   /* the one mode every driver has */
    {
        const char* want = getenv("PS3RECOMP_VK_PRESENT");
        VkPresentModeKHR pref = VK_PRESENT_MODE_MAILBOX_KHR;
        if (want && !strcmp(want, "fifo")) pref = VK_PRESENT_MODE_FIFO_KHR;
        else if (want && !strcmp(want, "immediate")) pref = VK_PRESENT_MODE_IMMEDIATE_KHR;
        const int fgf = vk_fg_fifo();       /* (fg2) frame generation on: FIFO, every shown frame its own refresh */
        if (fgf) pref = VK_PRESENT_MODE_FIFO_KHR;
        VkPresentModeKHR modes[8];
        u32 nm = 8;
        if (pref != VK_PRESENT_MODE_FIFO_KHR && pvkGetPhysicalDeviceSurfacePresentModesKHR &&
            pvkGetPhysicalDeviceSurfacePresentModesKHR(s_vk.phys, s_vk.surface, &nm, modes) >= 0)
            for (u32 k = 0; k < nm; k++) if (modes[k] == pref) mode = pref;
        static int said = -1;   /* [overlay] logged again when the menu changes it */
        if (said != (int)mode) { said = (int)mode;
            VK_LOG("present mode: %s%s\n", mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox (no vsync queue)"
                                         : mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : "fifo (vsync)",
                   fgf ? " -- frame generation is on (PS3RECOMP_FG_FIFO)" : ""); }
    }

    VkSwapchainKHR old = s_vk.swapchain;
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = s_vk.surface, .minImageCount = count,
        .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |   /* [overlay] it draws into them: */
                      (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                      /* (rsx5) game-side screenshots (tests only) read them back */
                      (s_shot.req[0] || vk_fgcap_wanted() ? (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) : 0u),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha,
        .presentMode = mode,
        .clipped = VK_TRUE, .oldSwapchain = old,
    };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = pvkCreateSwapchainKHR(s_vk.device, &sci, NULL, &sc);
    /* [overlay] its views of the old images go before the old swapchain does */
    vk_overlay_swapchain_changed(fmt.format, (sci.imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0);
    if (old) pvkDestroySwapchainKHR(s_vk.device, old, NULL);
    s_vk.swapchain = VK_NULL_HANDLE;
    if (r != VK_SUCCESS) { VK_LOG("vkCreateSwapchainKHR failed (VkResult %d)\n", (int)r); return -1; }
    s_vk.swapchain = sc;
    s_shot.can_read_sc = (sci.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;   /* (rsx5) */
    s_shot.sc_bgra = fmt.format == VK_FORMAT_B8G8R8A8_UNORM || fmt.format == VK_FORMAT_B8G8R8A8_SRGB;

    u32 n = 0;
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, NULL), "vkGetSwapchainImagesKHR");
    if (n > 8 && !s_fg_block && vk_fg_sc_extra() > 0) {
        /* (hotfix) frame generation's extra images plus another layer's (e.g. lsfg-vk) went past the backend's 8: frame
         * generation off for this session and the swapchain made again without its extra images, instead of no window */
        VK_LOG("[fg] the swapchain came with %u images (more than 8: another Vulkan layer, e.g. lsfg-vk, adds its own): "
               "frame generation off for this session\n", n);
        s_fg_block = 1;
        pvkDestroySwapchainKHR(s_vk.device, sc, NULL);
        s_vk.swapchain = VK_NULL_HANDLE;
        return vk_create_swapchain();
    }
    if (n == 0 || n > 8) { VK_LOG("unsupported swapchain image count %u\n", n); return -1; }
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, s_vk.sc_images), "vkGetSwapchainImagesKHR");

    for (u32 i = 0; i < 8; i++)
        if (s_vk.sc_done[i]) {
            pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
            s_vk.sc_done[i] = VK_NULL_HANDLE;
        }
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 i = 0; i < n; i++)
        VK_CHECK(pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sc_done[i]), "vkCreateSemaphore");

    s_vk.sc_extent = ext;
    s_vk.sc_count = n;
    VK_LOG("window swapchain %ux%u, %u images, format %d\n", ext.width, ext.height, n, (int)fmt.format);
    return 0;
}

static void vk_swapchain_lost(void)
{
    pvkDeviceWaitIdle(s_vk.device);
    const int r = vk_create_swapchain();
    if (r == VK_SC_NO_AREA) {
        if (!s_sc_minimized) VK_LOG("window minimized: presenting paused\n");
        s_sc_minimized = 1;
        return;
    }
    s_sc_minimized = 0;
    if (r) vk_window_drop("the swapchain could not be recreated");
}
/* 1 when a frame can go to the window: windowed, a swapchain, and -- after a
 * minimize -- the window back with an area (the swapchain rebuilt here). */
static int vk_window_ready(void)
{
    if (!s_vk.windowed || !s_vk.swapchain) return 0;
    if (!s_sc_minimized) return 1;
    static unsigned long long tries;
    if (++tries % 15u) return 0;            /* look a few times a second, not every frame */
    if (s_vk.window && (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_MINIMIZED)) return 0;
    vk_tq_sync();                           /* PS3RECOMP_VK_PRESENT_ASYNC: no present still queued */
    pvkDeviceWaitIdle(s_vk.device);
    const int r = vk_create_swapchain();
    if (r == VK_SC_NO_AREA) return 0;
    s_sc_minimized = 0;
    if (r) { vk_window_drop("the swapchain could not be recreated"); return 0; }
    VK_LOG("window restored: presenting again\n");
    return 1;
}

static void vk_fif_advance(void);

/* [overlay] Live PC settings (include/ps3emu/ps3_settings.h): the in-game menu
 * (vk_overlay.cpp) sets the variable, then these run on this, the presenting,
 * thread: the frame cap is re-read at the next present, a present mode or a
 * fullscreen change rebuilds the swapchain before the next acquire. */
static volatile int s_fps_cap_dirty, s_present_dirty;
static int vk_set_fps_cap(const char* v) { (void)v; s_fps_cap_dirty = 1; return 1; }
static int vk_set_present(const char* v) { (void)v; s_present_dirty = 1; return 1; }
static int vk_set_fullscreen(const char* v)
{
    if (!s_vk.window) return 0;
    const int on = v && v[0] && v[0] != '0';
    if (vk_env_on("PS3RECOMP_VK_CAPTURE_FRIENDLY")) {      /* a composed borderless window (GitHub #51) */
        if (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_FULLSCREEN) SDL_SetWindowFullscreen(s_vk.window, false);
        vk_window_borderless(on);
    } else {
        if (s_borderless_full) vk_window_borderless(0);    /* the mode was switched off while borderless */
        /* (no display mode set on the window: SDL3's fullscreen is the desktop's, SDL2's FULLSCREEN_DESKTOP) */
        if (!SDL_SetWindowFullscreen(s_vk.window, on != 0)) return 0;
    }
    s_present_dirty = 1;
    return 1;
}
/* the menu: PS3RECOMP_VK_CAPTURE_FRIENDLY changed while the window is full screen: switch the kind of it now */
static int vk_set_capture_friendly(const char* v)
{
    if (!s_vk.window) return 0;
    const int cap = v && v[0] && v[0] != '0';
    const int full = s_borderless_full || (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_FULLSCREEN);
    if (full) {
        if (cap) { SDL_SetWindowFullscreen(s_vk.window, false); vk_window_borderless(1); }
        else { vk_window_borderless(0); SDL_SetWindowFullscreen(s_vk.window, true); }
        s_present_dirty = 1;
    }
    return 1;
}
/* is the window "fullscreen" (SDL's, or the composed borderless one): the menu and Alt+Enter ask */
int vk_backend_window_full(void)
{
    return s_vk.window && (s_borderless_full || (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_FULLSCREEN));
}

/* PS3RECOMP_FPS_CAP=<fps> (0/unset = uncapped): present at most that many frames a
 * second, on an even beat -- each present waits for its deadline (the last one plus
 * the period; a frame that is late moves the beat instead of bunching the next ones
 * up). The RSX thread waiting here stalls the FIFO, so the guest, which waits on its
 * flips and labels, follows the beat: the game runs at the cap, not just shows it.
 * The wait is a high-resolution waitable timer to ~1 ms before the deadline and a
 * spin for the rest. */
/* (#171, fix/stutter-171b) PS3_CAP_SMOOTH (on; =0 off): the present's even beat under a frame cap.
 * With a cap, PS3_INPUT_PACE keeps the beat at the game's pad read (cellPad.c, C2) and the present follows each
 * frame's own build: a frame built X ms slower than the one before reaches the screen X ms late, then the next one
 * X ms early -- one long frame and one short one. A player's 60-cap logs (#171, i5-14600KF + RTX 5070, refresh 11/12)
 * show exactly that: single 25-30 ms frames about once a second while moving through the city (n25 1-2 a second,
 * p50 16.7, never two long frames in a row), all gone the moment he set the cap to Unlimited.
 * Here the present waits for the last present + the period - d (d = PS3_CAP_SMOOTH_DRAIN_US per second of drain,
 * default 1500, taken per frame), so after a build spike the present carries that delay and gives it back slowly:
 * the next spikes up to that size land on the beat instead of showing. Bounds: never past the next read's beat
 * minus PS3_CAP_SMOOTH_MARGIN_US (default 1500; so never a whole frame of extra lag) and only when exactly one
 * capped read came since the last present (else the frame is already a read behind: it goes at once). The read is
 * not moved, so what the game samples and when is as before; in calm play the delay drains to 0 and C2's short
 * read-to-screen time is back. A spike after a calm stretch still shows once (there is no delay to hide it in). */
static void vk_wait_until_us(unsigned long long t_us)
{
    extern unsigned long long cellPad_pace_now_us(void);
#ifdef _WIN32
    static HANDLE timer;
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    for (;;) {
        const unsigned long long now = cellPad_pace_now_us();
        if (now >= t_us) break;
        const unsigned long long left = t_us - now;
        if (left > 1500 && timer) {          /* > 1.5 ms: sleep to ~1 ms short, then spin */
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - 1000) * 10);
            if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, 100);
            else Sleep(1);
        } else {
            YieldProcessor();
        }
    }
#else
    unsigned long long now;
    while ((now = cellPad_pace_now_us()) < t_us) {
        const unsigned long long left = t_us - now;
        if (left > 1000) { struct timespec ts = { 0, (long)((left - 500) * 1000) }; nanosleep(&ts, NULL); }
    }
#endif
}
static void vk_cap_smooth(double period_s)
{
    extern volatile unsigned long long g_ps3_pace_read_us;
    extern volatile unsigned g_ps3_pace_read_n;
    extern unsigned long long cellPad_pace_now_us(void);
    static int on = -1;
    static unsigned long long drain = 1500, margin = 1500, last, st_t;
    static unsigned last_n;
    static unsigned long long st_f, st_held, st_held_us, st_max, st_behind;
    if (on < 0) {
        const char* e = getenv("PS3_CAP_SMOOTH");
        on = !(e && e[0] == '0');
        const char* d = getenv("PS3_CAP_SMOOTH_DRAIN_US"); if (d && *d) drain = strtoull(d, NULL, 10);
        const char* m = getenv("PS3_CAP_SMOOTH_MARGIN_US"); if (m && *m) margin = strtoull(m, NULL, 10);
        if (on) vk_aio_printf(VK_AIO_ERR, "[RSX vulkan] cap smoothing (#171): on -- under a frame cap the present keeps an even "
                                          "beat, carrying a build spike's delay and draining it at %llu us a second (at most up to "
                                          "the next read less %llu us; PS3_CAP_SMOOTH=0 off)\n", drain, margin);
        else vk_aio_printf(VK_AIO_ERR, "[RSX vulkan] cap smoothing: off (PS3_CAP_SMOOTH=0)\n");
    }
    unsigned long long now = cellPad_pace_now_us();
    const unsigned n = __atomic_load_n(&g_ps3_pace_read_n, __ATOMIC_ACQUIRE);
    const unsigned long long rd = __atomic_load_n(&g_ps3_pace_read_us, __ATOMIC_RELAXED);
    const unsigned adv = n - last_n;
    last_n = n;
    if (!on || period_s <= 0.0) { last = 0; return; }
    const unsigned long long per = (unsigned long long)(period_s * 1e6);
    const unsigned long long d = drain * per / 1000000ull;
    st_f++;
    if (last && adv == 1 && rd && rd <= now) {
        unsigned long long target = last + per - (d < per ? d : per);
        const unsigned long long lim = rd + per > margin ? rd + per - margin : 0;
        if (target > lim) target = lim;
        if (target > now && target - now < per) {
            const unsigned long long w = target - now;
            vk_wait_until_us(target);
            st_held++; st_held_us += w; if (w > st_max) st_max = w;
            now = cellPad_pace_now_us();
        }
    } else if (last && adv != 1) st_behind++;
    last = now;
    if (!st_t) st_t = now;
    else if (now - st_t >= 30000000ull) {
        vk_aio_printf(VK_AIO_ERR, "[RSX vulkan] cap smoothing 30 s: %llu frames, held %llu (mean %.2f ms, longest %.2f ms), "
                                  "went at once a read behind %llu\n", st_f, st_held,
                      st_held ? st_held_us / 1000.0 / st_held : 0.0, st_max / 1000.0, st_behind);
        st_f = st_held = st_held_us = st_max = st_behind = 0; st_t = now;
    }
}
static double vk_fg_cap_period(double cap_s);   /* (fg2) vk_fg_present.inc: frame generation's hold to half the display's refresh */
static void vk_frame_limit(void)
{
    static double period_s = -1.0;
    if (period_s < 0.0 || s_fps_cap_dirty) {   /* [overlay] or changed in the menu */
        const int live = s_fps_cap_dirty;
        s_fps_cap_dirty = 0;
        const char* e = getenv("PS3RECOMP_FPS_CAP");
        const double f = e ? atof(e) : 0.0;
        period_s = f > 0.0 ? 1.0 / f : 0.0;
        if (f > 0.0) fprintf(stderr, "[RSX vulkan] frame cap %.1f fps (PS3RECOMP_FPS_CAP)\n", f);
        else if (live) fprintf(stderr, "[RSX vulkan] frame cap off (PS3RECOMP_FPS_CAP)\n");
    }
    /* (fg2) frame generation on: never faster than half the display's refresh (two shown frames a game frame); held here, at
     * the frame's start, instead of in a queue of swapchain images behind the display (57 ms from submit to the screen) */
    const double fg_p = vk_fg_cap_period(period_s);
    const double period_eff = fg_p > period_s ? fg_p : period_s;
    {   /* (input064) PS3_INPUT_PACE: the beat is kept before the game's pad read instead (cellPad.c) */
        extern int ps3_input_pace_on(void);
        extern volatile unsigned g_ps3_input_pace_us;
        if (ps3_input_pace_on()) {
            __atomic_store_n(&g_ps3_input_pace_us, period_eff > 0.0 ? (unsigned)(period_eff * 1e6) : 0u, __ATOMIC_RELEASE);
            /* (cap, 2026-11-30) the backstop: the pad read keeps the beat only while the game's frame thread calls
             * it every frame; after 8 presents with no pacing there (the opening's Beast fight), the present keeps
             * it, until the pad pacing runs again */
            extern volatile unsigned g_ps3_input_paced;
            static unsigned seen, quiet;
            static int told;
            const unsigned pc = __atomic_load_n(&g_ps3_input_paced, __ATOMIC_ACQUIRE);
            if (pc != seen) { seen = pc; quiet = 0; }
            else if (quiet < 8u) quiet++;
            if (!s_sc_minimized && quiet < 8u) { vk_cap_smooth(period_eff); return; }   /* minimized: no reads to pace (the game may stop polling) */
            if (period_s > 0.0 && !s_sc_minimized && told < 4) {
                told++;
                fprintf(stderr, "[RSX vulkan] frame cap: the game's pad read is not on its frame thread here; the present keeps the cap\n");
            }
        }
    }
    if (period_eff <= 0.0) return;
#ifdef _WIN32
    static LARGE_INTEGER freq;
    static LONGLONG next;
    static HANDLE timer;
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                       TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    }
    const LONGLONG per = (LONGLONG)(period_eff * (double)freq.QuadPart);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!next || now.QuadPart - next > per) next = now.QuadPart;   /* first frame, or late: new beat */
    else next += per;
    {   /* (spoons2) the beat's wait, summed with the pad read's (cellPad.c g_ps3_pace_wait_us; inf2_frame.c) */
        extern volatile unsigned long long g_ps3_pace_wait_us;
        if (next > now.QuadPart)
            __atomic_add_fetch(&g_ps3_pace_wait_us, (unsigned long long)((next - now.QuadPart) * 1000000 / freq.QuadPart), __ATOMIC_RELAXED);
    }
    for (;;) {
        QueryPerformanceCounter(&now);
        const LONGLONG left = next - now.QuadPart;
        if (left <= 0) break;
        const LONGLONG left_100ns = left * 10000000 / freq.QuadPart;
        if (left_100ns > 15000 && timer) {                 /* > 1.5 ms: sleep to ~1 ms short */
            LARGE_INTEGER due; due.QuadPart = -(left_100ns - 10000);
            if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, INFINITE);
            else Sleep(1);
        } else {
            YieldProcessor();
        }
    }
#else
    static struct timespec next;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const long long per = (long long)(period_eff * 1e9);
    long long n = (long long)now.tv_sec * 1000000000ll + now.tv_nsec;
    long long t = (long long)next.tv_sec * 1000000000ll + next.tv_nsec;
    if (!t || n - t > per) t = n; else t += per;
    next.tv_sec = t / 1000000000ll; next.tv_nsec = t % 1000000000ll;
    {   /* (spoons2) see the Windows branch */
        extern volatile unsigned long long g_ps3_pace_wait_us;
        if (t > n) __atomic_add_fetch(&g_ps3_pace_wait_us, (unsigned long long)((t - n) / 1000), __ATOMIC_RELAXED);
    }
    if (t > n) clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
#endif
}

#ifdef _WIN32
/* PS3RECOMP_VK_RDOC_AT=<sec>[,<sec>...] (diagnostic): when RenderDoc is loaded --
 * ENABLE_VULKAN_RENDERDOC_CAPTURE=1 switches on its implicit Vulkan layer (the
 * installer registers it), or renderdoccmd capture -- ask it for a frame
 * capture at each of these times, in seconds since the process started (the
 * scripted runs' PAD_SCRIPT and screenshot clock); PS3RECOMP_VK_RDOC_TRIGGER
 * and PS3RECOMP_VK_RDOC_FILE below. RenderDoc's in-application API
 * (renderdoc_app.h, MIT): RENDERDOC_GetAPI from the loaded renderdoc.dll, API
 * 1.0.0, whose 16th entry is TriggerCapture (the next frame, present to
 * present). tools/combat_beast.ps1 -RdocAt / -RdocTrigger set all of it up,
 * tools/rdoc_inspect.py reads the captures headless. Without RenderDoc loaded,
 * or without the variables, nothing happens. */
static void vk_rdoc_poll(void)
{
    static int state = -1, n = 0, next = 0;
    static double at[16];
    static void (*trigger)(void);
    static ULONGLONG t_start;
    static const char* tfile;   /* PS3RECOMP_VK_RDOC_TRIGGER */
    static unsigned tick;
    if (state < 0) {
        state = 0;
        const char* e = getenv("PS3RECOMP_VK_RDOC_AT");
        tfile = getenv("PS3RECOMP_VK_RDOC_TRIGGER");
        if (tfile && !*tfile) tfile = NULL;
        HMODULE m = GetModuleHandleA("renderdoc.dll");
        if ((!e || !*e) && !tfile) return;
        if (!e) e = "";
        if (!m) { VK_LOG("PS3RECOMP_VK_RDOC_AT: renderdoc.dll is not loaded (run under renderdoccmd capture)\n"); return; }
        typedef int (*rdoc_get_api_fn)(int version, void** out);
        rdoc_get_api_fn get_api = (rdoc_get_api_fn)(void*)GetProcAddress(m, "RENDERDOC_GetAPI");
        void** api = NULL;
        if (!get_api || !get_api(10000 /* eRENDERDOC_API_Version_1_0_0 */, (void**)&api) || !api) {
            VK_LOG("PS3RECOMP_VK_RDOC_AT: RENDERDOC_GetAPI failed\n"); return;
        }
        trigger = (void (*)(void))api[15];
        /* PS3RECOMP_VK_RDOC_FILE=<path template>: where the captures go (entry 12,
         * SetCaptureFilePathTemplate); RenderDoc appends _frameN.rdc. */
        const char* tmpl = getenv("PS3RECOMP_VK_RDOC_FILE");
        if (tmpl && *tmpl) ((void (*)(const char*))api[11])(tmpl);
        for (const char* p = e; *p && n < 16; ) {
            char* q; const double t = strtod(p, &q);
            if (q == p) break;
            at[n++] = t; p = q; while (*p == ',' || *p == ' ') p++;
        }
        FILETIME c, x, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u);
        t_start = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime;
        state = trigger && (n > 0 || tfile);
        VK_LOG("PS3RECOMP_VK_RDOC_AT: %d capture time(s) armed%s\n", n, tfile ? ", trigger file watched" : "");
    }
    if (!state) return;
    /* PS3RECOMP_VK_RDOC_TRIGGER=<file>: a capture whenever that file appears (it is
     * deleted again), for a driver that decides by looking at the screen. */
    if (tfile && (++tick & 15u) == 0 && GetFileAttributesA(tfile) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA(tfile);
        trigger();
        VK_LOG("RenderDoc capture triggered by %s\n", tfile);
    }
    if (next >= n) return;
    FILETIME f; GetSystemTimeAsFileTime(&f);
    const double now = (double)((((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime) - t_start) / 1e7;
    if (now >= at[next]) {
        trigger();
        VK_LOG("RenderDoc capture triggered at %.1f s (asked for %.1f s)\n", now, at[next]);
        while (next < n && now >= at[next]) next++;
    }
}
#endif

/* Blit the offscreen target into the next swapchain image and present it. */
/* (input064) PS3_INPUT_PROBE (libs/input/input_probe.inc): the frame's flip walked,
 * queued, submitted and shown. "Shown" = vkWaitForPresentKHR on a waiter thread of its
 * own, fed the present ids the submitter used (VK_KHR_present_id + present_wait are
 * enabled only while the probe is on). Diagnostic only: a swapchain recreated while
 * the waiter waits on it is not guarded (its wait times out after 250 ms). */
int  ilp_on(void);
void ilp_present_queued(void);
void ilp_present_drawn(void);
unsigned long long ilp_present_peek(void);
unsigned long long ilp_present_submitted(int shown_possible);
void ilp_present_shown(unsigned long long pid, unsigned long long t);
void ilp_set_present_wait(int on);
unsigned long long ilp_now_us(void);
static PFN_vkWaitForPresentKHR s_ilp_wait_fn;
#ifdef _WIN32
#define ILP_WQ 256u
static struct { unsigned long long pid; VkSwapchainKHR sc; } s_ilp_wq[ILP_WQ];
static volatile unsigned s_ilp_wq_w, s_ilp_wq_r;
static HANDLE s_ilp_wq_sem;
static DWORD WINAPI vk_ilp_waiter(LPVOID unused)
{
    (void)unused;
    for (;;) {
        WaitForSingleObject(s_ilp_wq_sem, INFINITE);
        const unsigned r = s_ilp_wq_r;
        if (r == __atomic_load_n(&s_ilp_wq_w, __ATOMIC_ACQUIRE)) continue;
        const unsigned long long pid = s_ilp_wq[r & (ILP_WQ - 1u)].pid;
        const VkSwapchainKHR sc = s_ilp_wq[r & (ILP_WQ - 1u)].sc;
        __atomic_store_n(&s_ilp_wq_r, r + 1u, __ATOMIC_RELEASE);
        const VkResult res = s_ilp_wait_fn(s_vk.device, sc, pid, 250000000ull);
        ilp_present_shown(pid, res == VK_SUCCESS ? ilp_now_us() : 0);
    }
    return 0;
}
static void vk_ilp_wait_push(unsigned long long pid, VkSwapchainKHR sc)
{
    if (!pid || !s_ilp_wait_fn) return;
    if (!s_ilp_wq_sem) {
        s_ilp_wq_sem = CreateSemaphoreW(NULL, 0, 0x7FFFFFFF, NULL);
        HANDLE t = s_ilp_wq_sem ? CreateThread(NULL, 0, vk_ilp_waiter, NULL, 0, NULL) : NULL;
        if (t) { SetThreadPriority(t, THREAD_PRIORITY_TIME_CRITICAL); CloseHandle(t); }
    }
    const unsigned w = s_ilp_wq_w;
    if (w - __atomic_load_n(&s_ilp_wq_r, __ATOMIC_ACQUIRE) >= ILP_WQ) { ilp_present_shown(pid, 0); return; }
    s_ilp_wq[w & (ILP_WQ - 1u)].pid = pid;
    s_ilp_wq[w & (ILP_WQ - 1u)].sc = sc;
    __atomic_store_n(&s_ilp_wq_w, w + 1u, __ATOMIC_RELEASE);
    ReleaseSemaphore(s_ilp_wq_sem, 1, NULL);
}
#else
static void vk_ilp_wait_push(unsigned long long pid, VkSwapchainKHR sc) { (void)sc; if (pid) ilp_present_shown(pid, 0); }
#endif

#include "vk_fg_present.inc"   /* (fx3) frame generation's present: the generated frame, the overlay on it, the pacing thread */
static void vk_present_window_body(void);
static void vk_r5c_replay(void);
/* (freeze) outside the async-present block below: vk_present_window uses them on every path, and builds
 * without the async present (VK_TQ_NO_ASYNC_PRESENT, e.g. Linux) did not see them (v0.5.4 Linux build error) */
static int vk_pa_hold_take(void);     /* (freeze) vk_pipe_async.inc */
static int vk_pa_hold_ok;             /* (freeze) the frame being drawn ends in vk_present_async */
#ifndef VK_TQ_NO_ASYNC_PRESENT
/* PS3RECOMP_VK_PRESENT_ASYNC (rsx3, default on; =0 = the present below, on this
 * thread): the RSX thread ends the frame's pass, waits for the frame cap's beat
 * and queues one TQ_PRESENT record; the recording worker, in ring order, records
 * postfx + the blit + the HUD into the frame's command buffer, submits it and
 * presents. The RSX thread goes straight on with the next frame (the other
 * slot): it no longer waits for the worker to drain the frame, nor records the
 * postfx/overlay passes, nor pays vkQueueSubmit/vkQueuePresentKHR (and the
 * capture/overlay hooks other programs put into the present).
 *  - Order: the record is behind every command of its frame; a later submit
 *    (readback, label) drains the ring, so the queue sees the same order.
 *  - The other slot's fence is waited for only after its present was submitted
 *    (vk_tq_present_wait; vk_fif_busy / vk_fif_wait_other too).
 *  - The swapchain belongs to the worker while presents are queued; anything
 *    else that touches it drains first (vk_window_ready).
 *  - The PC menu (settings appliers may touch the window) and the GPU profiler
 *    and RenderDoc take the synchronous path. */
static int vk_present_async_ok(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_VK_PRESENT_ASYNC");
        on = !(e && e[0] == '0') && !getenv("PS3RECOMP_VK_RDOC_AT") && !getenv("PS3RECOMP_VK_RDOC_TRIGGER");
        fprintf(stderr, "[RSX vulkan] present on the recording thread: %s (PS3RECOMP_VK_PRESENT_ASYNC)\n",
                on ? "on" : "off");
    }
    return on && s_tq.running && !s_tq.direct && vk_fif_on() && s_gp.on <= 0 && !vk_overlay_menu_open();
}
/* The worker's half (also run on the RSX thread, direct, when no record fits). */
static void vk_present_finish(VkCommandBuffer cmd, VkFence fence, VkSemaphore acq,
                              VkImage cimg, VkImageView cview, u32 cw, u32 ch, int hold)
{
    vk_fg_present_begin();                      /* (fx3) the option; the pacing thread's last presents done */
    int fg_gi = -1;                             /* (fx3) the generated frame's swapchain image, -1 none */
    VkSemaphore fg_acq = VK_NULL_HANDLE;
    int sc = s_vk.windowed && s_vk.swapchain && !s_sc_minimized;
    if (hold) sc = 0;                           /* (freeze) submitted, not shown: the last picture stays */
    if (sc && s_present_dirty) {                /* [overlay] present mode / fullscreen changed live */
        s_present_dirty = 0;
        vk_swapchain_lost();
        sc = s_vk.windowed && s_vk.swapchain && !s_sc_minimized;
    }
    u32 idx = 0;
    const int dark = sc && vk_display_dark();   /* (rsx5) the display is off: not presented */
    vk_dark_note(dark);
    if (dark) sc = 0;
    if (sc) {
        const u64 ta = ps3_ft_now();         /* (rsx5) timed and bounded (vk_acquire_timeout) */
        const VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, vk_acquire_timeout(), acq, VK_NULL_HANDLE, &idx);
        vk_pt_note(0, ps3_ft_now() - ta);
        vk_fgx_acq_note(ps3_ft_now() - ta);  /* (fg2) frame generation on: the acquires' wait */
        if (r == VK_TIMEOUT || r == VK_NOT_READY) { vk_pt_skip(r); sc = 0; }
        else if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); sc = 0; }
        else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); sc = 0; }
    }
    if (sc) {
        /* [wide] the frame by its own shape in the window (the whole window at 16:9) */
        VkOffset3D fit0, fit1;
        const int fit = vk_wide_fit(cw, ch, s_vk.sc_extent.width, s_vk.sc_extent.height, &fit0, &fit1);
        VkImage pf_img = cimg;
        uint32_t pf_w = cw, pf_h = ch;
        vk_postfx_compare_frame(fit0.x, fit1.x, (int)s_vk.sc_extent.width);   /* [menu-e] the menu's compare line */
        vk_fg_hudless_pre(cmd, cimg, cview, cw, ch, (uint32_t)(fit1.x - fit0.x), (uint32_t)(fit1.y - fit0.y));   /* (fg2) */
        if (!vk_postfx_apply(cmd, cimg, cview, cw, ch, (uint32_t)(fit1.x - fit0.x), (uint32_t)(fit1.y - fit0.y),
                             &pf_img, &pf_w, &pf_h)) {
            pf_img = cimg; pf_w = cw; pf_h = ch;
        }
        fg_gi = vk_fg_record_gen(cmd, pf_img, pf_w, pf_h, fit0, fit1, fit, &fg_acq);   /* (fx3) frame generation */
        VkImageMemoryBarrier b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &b);
        if (fit) vk_wide_window_black(cmd, s_vk.sc_images[idx]);   /* [wide] the bars */
        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 }, { (int32_t)pf_w, (int32_t)pf_h, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { fit0, fit1 },
        };
        pvkCmdBlitImage(cmd, pf_img, VK_IMAGE_LAYOUT_GENERAL, s_vk.sc_images[idx],
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        g_vk_overlay_on_worker = t_tq_worker;
        vk_live_test();                      /* (test) on the overlay's thread, at the overlay's point */
        const int ov = g_vk_overlay_active &&
            vk_overlay_draw(cmd, idx, s_vk.sc_images[idx], s_vk.sc_extent, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        g_vk_overlay_on_worker = 0;
        if (!ov)
            pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                  0, 0, NULL, 0, NULL, 1, &b);
        vk_fg_finish_gen(cmd, fg_gi, ov);       /* (fx3) the same overlay on the generated frame */
        vk_fgcap_record(cmd, idx, fg_gi, fence);   /* (fg2) PS3RECOMP_FG_CAP: the images as presented */
        vk_luma_record(cmd, cimg, cw, ch, s_shot.disp_bgra);   /* (glitch064) PS3RECOMP_VK_LUMALOG */
        /* (rsx5) a test's screenshot: what the window gets */
        if (s_shot.can_read_sc)
            vk_shot_record(cmd, s_vk.sc_images[idx], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                           s_vk.sc_extent.width, s_vk.sc_extent.height, s_shot.sc_bgra, fence);
        else
            vk_shot_record(cmd, cimg, VK_IMAGE_LAYOUT_GENERAL, cw, ch, s_shot.disp_bgra, fence);
    } else if (dark) {
        /* (rsx5) the same post-processing as a shown frame; a shot reads its output */
        VkOffset3D fit0, fit1;                   /* [wide] as a shown frame */
        vk_wide_fit(cw, ch, s_vk.sc_extent.width, s_vk.sc_extent.height, &fit0, &fit1);
        VkImage pf_img = cimg;
        uint32_t pf_w = cw, pf_h = ch;
        if (vk_postfx_apply(cmd, cimg, cview, cw, ch, (uint32_t)(fit1.x - fit0.x), (uint32_t)(fit1.y - fit0.y),
                            &pf_img, &pf_w, &pf_h) && pf_img != cimg)
            vk_shot_record(cmd, pf_img, VK_IMAGE_LAYOUT_GENERAL, pf_w, pf_h, 0, fence);   /* postfx: RGBA8 */
        else
            vk_shot_record(cmd, cimg, VK_IMAGE_LAYOUT_GENERAL, cw, ch, s_shot.disp_bgra, fence);
    } else {
        vk_shot_record(cmd, cimg, VK_IMAGE_LAYOUT_GENERAL, cw, ch, s_shot.disp_bgra, fence);   /* (rsx5) not shown */
    }
    if (!vk_fg_seq_record(cmd, fg_gi, fence))   /* (fx3) PS3RECOMP_FG_SEQ: frame generation's pictures instead */
        vk_seq_record(cmd, cimg, cw, ch, fence);   /* (st1) PS3RECOMP_SHOT_SEQ (a call, no branch) */
    /* Not shown (no swapchain, minimized, acquire failed): the frame is still
     * submitted -- its targets are read by later frames. */
    if (pvkEndCommandBuffer(cmd) != VK_SUCCESS) VK_LOG("vkEndCommandBuffer failed\n");
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkCommandBuffer cbs[2]; u32 ncb = 0;       /* (edge2) the slot's Edge dispatch first */
    const u32 fslot = vk_fif_slot_of(cmd);      /* (rx1) its slot (two slots: cmd == s_fif_cmd[1]) */
    { const VkCommandBuffer ecb = vk_edge_presubmit(fslot); if (ecb) cbs[ncb++] = ecb; }
    cbs[ncb++] = cmd;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = ncb, .pCommandBuffers = cbs };
    if (sc) {
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &acq; si.pWaitDstStageMask = &wait_stage;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &s_vk.sc_done[idx];
    }
    VkSemaphore fg_w[2], fg_s[2];               /* (fx3) both swapchain images: the real frame's and the generated one's */
    VkPipelineStageFlags fg_ws[2] = { VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT };
    if (sc && fg_gi >= 0) {
        fg_w[0] = acq; fg_w[1] = fg_acq; fg_s[0] = s_vk.sc_done[idx]; fg_s[1] = s_vk.sc_done[fg_gi];
        si.waitSemaphoreCount = 2; si.pWaitSemaphores = fg_w; si.pWaitDstStageMask = fg_ws;
        si.signalSemaphoreCount = 2; si.pSignalSemaphores = fg_s;
    }
    pvkResetFences(s_vk.device, 1, &fence);
    const VkResult fg_sr = pvkQueueSubmit(s_vk.queue, 1, &si, fence);
    vk_fg_after_submit();                       /* (fx3) a frame generation context to go: after the frame that used it */
    if (fg_sr != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (window, async) failed (VkResult %d)\n", (int)fg_sr);
        /* nothing in flight: let the slot's wait find the fence signalled */
        VkSubmitInfo none = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
        pvkQueueSubmit(s_vk.queue, 1, &none, fence);
        (void)ilp_present_submitted(0);      /* (input064) PS3_INPUT_PROBE */
        return;
    }
    if (__builtin_expect(s_fs.on, 0)) vk_fs_submitted(fence, fslot);   /* (rx1) PS3RECOMP_VK_FIF_STATS */
    if (!sc) { (void)ilp_present_submitted(0); return; }   /* (input064) the probe: not shown */
    if (fg_gi >= 0) {                           /* (fx3) both presents are the pacing thread's */
        vk_fgp_queue(fence, (u32)fg_gi, idx);
        (void)ilp_present_submitted(0);         /* (input064) the probe does not follow frame generation's presents */
        return;
    }
    if (vk_fgp_running()) {                     /* (fx3) once frame generation ran, every present is the pacing thread's */
        vk_fgp_queue(VK_NULL_HANDLE, VK_FGP_ALONE, idx);
        (void)ilp_present_submitted(0);
        return;
    }
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
    };
    /* (input064) PS3_INPUT_PROBE: the frame's present id, to wait for its display */
    uint64_t ilp_pid = s_ilp_wait_fn ? ilp_present_peek() : 0;
    VkPresentIdKHR ilp_id = { .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &ilp_pid };
    if (ilp_pid) pi.pNext = &ilp_id;
    const VkSwapchainKHR ilp_sc = s_vk.swapchain;
    vk_fgpl_ids fgpl_id; u64 fgpl_v;
    vk_fgpl_pre(&pi, &fgpl_id, &fgpl_v);     /* (fg2) PS3RECOMP_FG_PLOG / _PWAIT */
    const u64 tp = ps3_ft_now();             /* (rsx5) */
    const VkResult r = pvkQueuePresentKHR(s_vk.queue, &pi);
    vk_pt_note(1, ps3_ft_now() - tp);
    if (s_fgpl.on > 0) vk_fgpl_post(2, s_fgx_frame, idx, tp, ps3_ft_now(), fgpl_v, r, tp, ilp_sc, tp);
    if (ilp_on()) {
        const unsigned long long got = ilp_present_submitted(r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR);
        if (got && got == ilp_pid) vk_ilp_wait_push(got, ilp_sc);
        else if (got) ilp_present_shown(got, 0);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) vk_swapchain_lost();
    else if (r != VK_SUCCESS) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
}
static void vk_present_exec(const tq_present_rec* r)
{
    vk_present_finish(r->h.cb, r->fence, r->acq, r->img, r->view, r->w, r->ht, (int)r->hold);
}
static void vk_present_async(void)
{
    if (!s_vk.windowed || !s_vk.swapchain || s_sc_minimized) return;   /* as the body: the frame stays open */
    const int was_batch = s_batch.recording;
    if (was_batch) vk_flush_note(__LINE__, s_batch.draws);
    if (vk_begin()) return;                 /* batched: ends the open pass */
#ifdef R8_CHECK
    vk_r5c_replay();                        /* (r8) R5 check: the captured draws repeated both ways */
#endif
    s_batch.recording = 0;
    vk_image* const di = vk_disp_img();     /* [res] the scaled display image when on */
    vk_barrier_image(di->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_frame_limit();                       /* the cap's beat, before the frame goes to the worker */
    ilp_present_queued();                   /* (input064) PS3_INPUT_PROBE */
    const int hold = vk_pa_hold_take();     /* (freeze) a pass of this frame had no pipeline yet */
    tq_present_rec* p = (tq_present_rec*)(void*)tq_alloc(TQ_PRESENT, sizeof(tq_present_rec), s_vk.cmd);
    if (p) {
        p->hold = (u32)hold;
        p->fence = s_vk.fence; p->acq = s_vk.sem_acquire;
        p->img = di->img; p->view = di->view; p->w = vk_disp_w(); p->ht = vk_disp_h();
        p->seq = ++s_tq_pres_sent;
        tq_commit((const u8*)p);
        tq_wake_force();                    /* the frame goes now, whatever the wake threshold */
    } else {
        vk_tq_sync();
        const int was = s_tq.direct;
        s_tq.direct = 1;
        vk_present_finish(s_vk.cmd, s_vk.fence, s_vk.sem_acquire, di->img, di->view,
                          vk_disp_w(), vk_disp_h(), hold);
        s_tq.direct = was;
    }
    s_fif_pending[s_fif_cur] = 1;           /* waited for when the slot comes round */
    /* The slot about to be reused: its present (the one before) must have been
     * submitted before its fence means anything. Its frees need no drain: the
     * queued records name only this frame's objects. */
    { const u64 back = p ? (u64)(s_fif - 1) : 0u;   /* (rx1) the slot's present: N - 1 presents back (2 slots: 1) */
      vk_tq_present_wait(s_tq_pres_sent > back ? s_tq_pres_sent - back : 0u); }
    s_tq_nodrain = 1;
    vk_fif_advance();
    s_tq_nodrain = 0;
    vk_fg_fif2_wait();                      /* (fg2) frame generation on: the CPU at most one frame ahead of the GPU */
    vk_pa_hold_ok = vk_present_async_ok();  /* (freeze) the next frame: held only if it ends here too */
    if (++s_ms_frames % 3000u == 0u && s_ms_chunks)   /* (midsub) */
        fprintf(stderr, "[RSX vulkan] mid-frame submits: %.2f chunks/frame (%llu frames)\n",
                (double)s_ms_chunks / (double)s_ms_frames, s_ms_frames);
}
/* (midsub, input-latency map C5) PS3RECOMP_VK_MIDSUBMIT=<draws> (default 256; 0 = off): the frame used to reach the
 * GPU in one submit at its present, so the GPU's whole frame ran in series after the draw engine and the worker had
 * recorded all of it. At an engine pass start (no pass open) after that many draws, the open chunk is ended and a
 * worker record submits it with no fence and no semaphores; the slot's next chunk buffer is begun and the rest of
 * the frame records into it. The frame's last chunk is the one its present submits (acquire wait, swapchain signal,
 * the slot's fence -- which covers every earlier submit on the queue). Only on the async present's path (the frame
 * ends in vk_present_async), recording threaded, GPU profiler off. */
static int s_ms_every = -1;
static void vk_ms_submit_run(const u8* a)        /* the worker's half, in ring order behind the chunk's End */
{
    VkCommandBuffer cb;
    memcpy(&cb, a, sizeof cb);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    if (pvkQueueSubmit(s_vk.queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) VK_LOG("vkQueueSubmit (mid-frame chunk) failed\n");
}
static void vk_ms_split(void)
{
    if (s_ms_every < 0) {
        const char* e = getenv("PS3RECOMP_VK_MIDSUBMIT");
        s_ms_every = e ? atoi(e) : 256;
        if (s_ms_every < 0 || !s_ms_cb[0][0]) s_ms_every = 0;
        /* (mg64) not with edge-gpu's GPU Edge: its compute pass is one command buffer per frame, submitted ahead of the
         * frame's own; a chunk submitted mid-frame would draw Edge's vertices before that pass made them (the merge's
         * missing / broken characters). Unset = off then; a value set by hand still wins. */
        { const char* g = getenv("PS3RECOMP_EDGE_GPU");
          if (!e && g && *g && *g != '0') { s_ms_every = 0; fprintf(stderr, "[RSX vulkan] mid-frame submits off: PS3RECOMP_EDGE_GPU's pass is per frame\n"); } }
        fprintf(stderr, "[RSX vulkan] mid-frame submits: %s%d draws (PS3RECOMP_VK_MIDSUBMIT)\n",
                s_ms_every ? "every " : "off ", s_ms_every);
    }
    if (!s_ms_every || !vk_pa_hold_ok || !s_batch.recording || !s_tq.running || s_tq.direct || s_gp.on > 0) return;
    if (s_batch.draws < s_ms_mark) s_ms_mark = 0;
    if (s_batch.draws - s_ms_mark < (u32)s_ms_every) return;
    const u32 slot = s_fif_cur;
    if (s_ms_n[slot] >= VK_MS_MAX) return;
    const VkCommandBuffer old = s_vk.cmd, nw = s_ms_cb[slot][s_ms_n[slot]];
    pvkEndCommandBuffer(old);                    /* a ring record */
    tq_bcall* r = (tq_bcall*)(void*)tq_alloc(TQ_BCALL, (u32)(sizeof(tq_bcall) + sizeof(VkCommandBuffer)), old);
    if (r) {
        r->run = vk_ms_submit_run;
        memcpy(r + 1, &old, sizeof old);
        tq_commit((const u8*)r);
        tq_wake_force();                         /* the chunk goes now, whatever the wake threshold */
    } else {
        vk_ms_submit_run((const u8*)&old);       /* recorded directly (PS3RECOMP_VK_BT: this is the worker) */
    }
    s_ms_n[slot]++;
    s_ms_chunks++;
    s_vk.cmd = nw;
    vk_bb_forget();                              /* (track C) a new command buffer */
    pvkResetCommandBuffer(nw, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    pvkBeginCommandBuffer(nw, &bi);
    s_ms_mark = s_batch.draws;
}
#else
static void vk_ms_split(void) {}
#endif
/* The present records through postfx's and the overlay's own entry points (and
 * RenderDoc brackets it): with threaded recording, drain the worker and record
 * directly until it is done. */
static void vk_mg_frame(void);   /* PS3RECOMP_VK_MERGE_STATS */
static void vk_dmg_frame(void);  /* (drawmerge) vk_dmerge.inc */
static void vk_dm_frame(void);   /* (draw-merge) PS3RECOMP_VK_SET_REUSE_STATS */
/* (deck) PS3_DBG_PRESENT_DELAY_US: a busy wait per present (gcm_dbg_spin); (ft1) PS3_LIVEAB's value when it sets one.
 * Its own function: vk_present_window keeps its PGO profile. */
static __attribute__((noinline)) void vk_dbg_present_delay(void)
{
    extern void gcm_dbg_spin(const char* name, int* us);
    static int us = -1;
    int lab = g_ps3_lab[PS3_LAB_PRESENT_DELAY];
    gcm_dbg_spin("PS3_DBG_PRESENT_DELAY_US", lab >= 0 ? &lab : &us);
}
static void vk_present_window(void)
{
    vk_callstats_frame();                       /* (deck) PS3RECOMP_VK_CALLSTATS */
    vk_dbg_present_delay();                     /* (deck) causal test, cellGcmSys.c */
    vk_mg_frame();
    vk_dm_frame();   /* (draw-merge) PS3RECOMP_VK_SET_REUSE_STATS */
    vk_dmg_frame();  /* (drawmerge) PS3_PC_DMERGE */
    vk_vram_frame();                            /* (lowend) PS3RECOMP_VRAM_LOG */
#ifndef VK_TQ_NO_ASYNC_PRESENT
    if (vk_present_async_ok()) { vk_present_async(); return; }
#endif
    vk_pa_hold_ok = 0;                          /* (freeze) this path shows every frame */
    (void)vk_pa_hold_take();
    if (vk_display_dark()) {                    /* (rsx5) as minimized: submitted, paced, not shown */
        vk_dark_note(1);
        vk_batch_flush();
        vk_frame_limit();
        return;
    }
    vk_tq_sync();
    const int was = s_tq.direct;
    s_tq.direct = 1;
    vk_present_window_body();
    s_tq.direct = was;
}
static void vk_present_window_body(void)
{
    vk_fg_present_begin();                  /* (fx3) the option; the pacing thread's last presents done */
    if (!s_vk.windowed || !s_vk.swapchain || s_sc_minimized) return;
    if (s_present_dirty) {                  /* [overlay] present mode / fullscreen changed live */
        s_present_dirty = 0;
        vk_swapchain_lost();
        if (!s_vk.windowed || !s_vk.swapchain || s_sc_minimized) return;
    }

    u32 idx = 0;
    const u64 ta = ps3_ft_now();             /* (rsx5) timed and bounded (vk_acquire_timeout) */
    VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, vk_acquire_timeout(),
                                        s_vk.sem_acquire, VK_NULL_HANDLE, &idx);
    vk_pt_note(0, ps3_ft_now() - ta);
    /* not shown: the frame stays open and goes with the next one, as on a failed acquire */
    if (r == VK_TIMEOUT || r == VK_NOT_READY) { vk_pt_skip(r); return; }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); return;
    }

    /* This submit is made by hand (it waits on the acquire semaphore). An open
     * batch -- the frame itself -- rides along in it instead of paying its own
     * submit and wait; either way no batch is left marked open. */
    const int was_batch = s_batch.recording;
    if (was_batch) vk_flush_note(__LINE__, s_batch.draws);
    if (vk_begin()) return;                 /* batched: ends the open pass */
#ifdef R8_CHECK
    vk_r5c_replay();                        /* (r8) R5 check: the captured draws repeated both ways */
#endif
    s_batch.recording = 0;
    vk_image* const di = vk_disp_img();     /* [res] the scaled display image when on */
    const u32 di_w = vk_disp_w(), di_h = vk_disp_h();
    vk_gprof_stamp(GP_PGAP, di_w, di_h);
    vk_gprof_note_present();
    vk_bsite_frame();   /* (night) here: the present every mode takes */
    vk_barrier_image(di->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    /* [postfx] AA + CAS (vk_postfx.c) on the frame; the window gets its output */
    VkOffset3D fit0, fit1;                       /* [wide] the frame by its own shape in the window */
    const int fit = vk_wide_fit(di_w, di_h, s_vk.sc_extent.width, s_vk.sc_extent.height, &fit0, &fit1);
    VkImage pf_img = di->img;
    uint32_t pf_w = di_w, pf_h = di_h;
    vk_postfx_compare_frame(fit0.x, fit1.x, (int)s_vk.sc_extent.width);   /* [menu-e] the menu's compare line */
    vk_fg_hudless_pre(s_vk.cmd, di->img, di->view, di_w, di_h, (uint32_t)(fit1.x - fit0.x), (uint32_t)(fit1.y - fit0.y));   /* (fg2) */
    if (!vk_postfx_apply(s_vk.cmd, di->img, di->view, di_w, di_h,
                         (uint32_t)(fit1.x - fit0.x), (uint32_t)(fit1.y - fit0.y), &pf_img, &pf_w, &pf_h)) {
        pf_img = di->img; pf_w = di_w; pf_h = di_h;
    }
    VkSemaphore fg_acq = VK_NULL_HANDLE;    /* (fx3) frame generation: the generated frame's swapchain image */
    const int fg_gi = vk_fg_record_gen(s_vk.cmd, pf_img, pf_w, pf_h, fit0, fit1, fit, &fg_acq);
#ifdef CP1_GPU_DIAG
    if (s_gp.detail) vk_gprof_stamp(GP_POST, pf_w, pf_h);   /* (cp1/gpu2) AA + CAS / FSR apart from the window blit */
#endif
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    if (fit) vk_wide_window_black(s_vk.cmd, s_vk.sc_images[idx]);   /* [wide] the bars */
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)pf_w, (int32_t)pf_h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { fit0, fit1 },
    };
    pvkCmdBlitImage(s_vk.cmd, pf_img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1, &blit, VK_FILTER_LINEAR);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vk_live_test();                          /* (test) the overlay's point on this path too */
    /* [overlay] the HUD / menu on top (vk_overlay.cpp): when it draws, its render
     * pass leaves the image in PRESENT_SRC itself */
    const int ov = g_vk_overlay_active &&
          vk_overlay_draw(s_vk.cmd, idx, s_vk.sc_images[idx], s_vk.sc_extent, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (!ov)
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                              0, 0, NULL, 0, NULL, 1, &b);
    vk_fg_finish_gen(s_vk.cmd, fg_gi, ov);   /* (fx3) the same overlay on the generated frame */
    vk_fgcap_record(s_vk.cmd, idx, fg_gi, s_vk.fence);   /* (fg2) PS3RECOMP_FG_CAP */
    vk_gprof_stamp(GP_BLIT, s_vk.sc_extent.width, s_vk.sc_extent.height);
    vk_luma_record(s_vk.cmd, di->img, di_w, di_h, s_shot.disp_bgra);   /* (glitch064) PS3RECOMP_VK_LUMALOG */
    if (s_shot.can_read_sc)                  /* (rsx5) a test's screenshot: what the window gets */
        vk_shot_record(s_vk.cmd, s_vk.sc_images[idx], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                       s_vk.sc_extent.width, s_vk.sc_extent.height, s_shot.sc_bgra, s_vk.fence);
    else
        vk_shot_record(s_vk.cmd, di->img, VK_IMAGE_LAYOUT_GENERAL, di_w, di_h, s_shot.disp_bgra, s_vk.fence);
    if (!vk_fg_seq_record(s_vk.cmd, fg_gi, s_vk.fence))   /* (fx3) PS3RECOMP_FG_SEQ */
        vk_seq_record(s_vk.cmd, di->img, di_w, di_h, s_vk.fence);   /* (st1) PS3RECOMP_SHOT_SEQ (a call, no branch) */
    if (pvkEndCommandBuffer(s_vk.cmd) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer failed\n"); return; }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkCommandBuffer cbs[2]; u32 ncb = 0;       /* (edge2) the slot's Edge dispatch first */
    { const VkCommandBuffer ecb = vk_edge_presubmit(vk_fif_on() ? s_fif_cur : 0u); if (ecb) cbs[ncb++] = ecb; }
    cbs[ncb++] = s_vk.cmd;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sem_acquire,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = ncb, .pCommandBuffers = cbs,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s_vk.sc_done[idx],
    };
    VkSemaphore fg_w[2], fg_s[2];           /* (fx3) both swapchain images */
    VkPipelineStageFlags fg_ws[2] = { VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT };
    if (fg_gi >= 0) {
        fg_w[0] = s_vk.sem_acquire; fg_w[1] = fg_acq; fg_s[0] = s_vk.sc_done[idx]; fg_s[1] = s_vk.sc_done[fg_gi];
        si.waitSemaphoreCount = 2; si.pWaitSemaphores = fg_w; si.pWaitDstStageMask = fg_ws;
        si.signalSemaphoreCount = 2; si.pSignalSemaphores = fg_s;
    }
    pvkResetFences(s_vk.device, 1, &s_vk.fence);
    const VkResult fg_sr = pvkQueueSubmit(s_vk.queue, 1, &si, s_vk.fence);
    vk_fg_after_submit();                    /* (fx3) a frame generation context to go: after the frame that used it */
    if (fg_sr != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (window) failed (VkResult %d)\n", (int)fg_sr);
        if (was_batch) vk_batch_completed();   /* nothing in flight: free it anyway */
        return;
    }
    const int fif = vk_fif_on();
    if (fif) {
        s_fif_pending[s_fif_cur] = 1;          /* waited for when the slot comes round */
        if (__builtin_expect(s_fs.on, 0)) vk_fs_submitted(s_vk.fence, s_fif_cur);   /* (rx1) PS3RECOMP_VK_FIF_STATS */
    } else {
        const uint64_t ft0 = PS3_FT_ON() ? ps3_ft_now() : 0;
        pvkWaitForFences(s_vk.device, 1, &s_vk.fence, VK_TRUE, UINT64_MAX);
        if (ft0) ps3_ft_span(PS3_FT_GPU_WAIT, 0, 1u, s_batch.draws, ft0, ps3_ft_now());
        if (was_batch) vk_batch_completed();
        vk_shot_fence_done(s_vk.fence);        /* (rsx5) */
    }

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
    };
    vk_frame_limit();
    ilp_present_queued();                    /* (input064) PS3_INPUT_PROBE */
#ifdef _WIN32
    vk_rdoc_poll();
#endif
    if (fg_gi >= 0) {                        /* (fx3) both presents are the pacing thread's */
        vk_fgp_queue(s_vk.fence, (u32)fg_gi, idx);
        (void)ilp_present_submitted(0);
        if (fif) vk_fif_advance();
        return;
    }
    if (vk_fgp_running()) {                  /* (fx3) once frame generation ran, every present is the pacing thread's */
        vk_fgp_queue(VK_NULL_HANDLE, VK_FGP_ALONE, idx);
        (void)ilp_present_submitted(0);
        if (fif) vk_fif_advance();
        return;
    }
    /* (input064) PS3_INPUT_PROBE: the frame's present id, to wait for its display */
    uint64_t ilp_pid = s_ilp_wait_fn ? ilp_present_peek() : 0;
    VkPresentIdKHR ilp_id = { .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &ilp_pid };
    if (ilp_pid) pi.pNext = &ilp_id;
    const VkSwapchainKHR ilp_sc = s_vk.swapchain;
    vk_fgpl_ids fgpl_id; u64 fgpl_v;
    vk_fgpl_pre(&pi, &fgpl_id, &fgpl_v);     /* (fg2) PS3RECOMP_FG_PLOG / _PWAIT */
    const u64 tp = ps3_ft_now();             /* (rsx5) */
    r = pvkQueuePresentKHR(s_vk.queue, &pi);
    vk_pt_note(1, ps3_ft_now() - tp);
    if (s_fgpl.on > 0) vk_fgpl_post(2, s_fgx_frame, idx, tp, ps3_ft_now(), fgpl_v, r, tp, ilp_sc, tp);
    if (ilp_on()) {
        const unsigned long long got = ilp_present_submitted(r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR);
        if (got && got == ilp_pid) vk_ilp_wait_push(got, ilp_sc);
        else if (got) ilp_present_shown(got, 0);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) vk_swapchain_lost();
    else if (r != VK_SUCCESS) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
    if (fif) vk_fif_advance();
}

static void vk_dump_ppm(const unsigned char* rgba)
{
    FILE* f = fopen(s_vk.dump_path, "wb");
    if (!f) { VK_LOG("cannot open %s for the frame dump\n", s_vk.dump_path); return; }
    fprintf(f, "P6\n%u %u\n255\n", vk_disp_w(), vk_disp_h());   /* [res] the display image's size */
    for (size_t i = 0; i < (size_t)vk_disp_w() * vk_disp_h(); i++)
        fwrite(rgba + i * 4, 1, 3, f);
    fclose(f);
}

static void vk_cb_present(void* ud, u32 buffer_id)
{
    (void)ud; (void)buffer_id;
    ilp_present_drawn();   /* (input064) PS3_INPUT_PROBE */
    if (!s_vk.device) return;

    /* Batched and nobody asked for the pixels (PS3RECOMP_VK_DUMP, or
     * PS3RECOMP_VK_READBACK=1 for the centre-pixel debug value): skip the
     * full-frame copy to the CPU and its wait; the window present below
     * submits the frame. */
    { static int rb = -1;
      if (rb < 0) rb = getenv("PS3RECOMP_VK_READBACK") ? 1 : 0;
      if (s_batch.on > 0 && !s_vk.dump_path && !rb) {
          s_vk.presented++;
          s_g.last_draws = s_g.draws;
          s_g.draws = 0;
          if (vk_window_ready()) vk_present_window();
          else {
              vk_batch_flush();
              if (s_sc_minimized) vk_frame_limit();   /* minimized: keep the game's pace */
          }
          return;
      } }

    if (vk_begin()) return;
    vk_image* const di = vk_disp_img();     /* [res] the scaled display image when on */
    vk_buffer* const rb = vk_disp_readback();
    const u32 di_w = vk_disp_w(), di_h = vk_disp_h();
    vk_barrier_image(di->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { di_w, di_h, 1 },
    };
    pvkCmdCopyImageToBuffer(s_vk.cmd, di->img, VK_IMAGE_LAYOUT_GENERAL,
                            rb->buf, 1, &region);
    VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = rb->buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &host, 0, NULL);
    if (vk_submit_and_wait()) return;

    vk_invalidate(rb);
    const unsigned char* px = (const unsigned char*)rb->ptr;
    size_t c = ((size_t)(di_h / 2) * di_w + di_w / 2) * 4;
    s_vk.last_center = ((u32)px[c] << 16) | ((u32)px[c + 1] << 8) | (u32)px[c + 2];
    s_vk.presented++;
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
    if (s_vk.dump_path) vk_dump_ppm(px);
    vk_present_window();
}

/* ---------------------------------------------------------------------------
 * Register-file draw engine backend (rsx_draw_engine.h)
 *
 * The path the Metal backend takes: the shared engine walks the register
 * file, owns surfaces, texture caching, vertex compaction and pipeline keys,
 * and drives this backend through rsx_draw_backend. Selected with
 * PS3RECOMP_RSX_ENGINE=dispatch; only one of the two paths is registered at a
 * time, since the FIFO walker feeds both and would record every draw twice.
 *
 * Every operation is still one synchronous submission, so submit_and_wait has
 * nothing left to do by the time the engine calls it -- which is exactly the
 * contract it asks for (staging is free to reuse on return).
 *
 * Stage E1: colour and depth targets, clears, present and readback.
 * Pipelines, draws and textures are the next stages; until then
 * pipeline_create reports 0, which the engine caches as "cannot build".
 * -------------------------------------------------------------------------*/
#define VK_ENG_MAX_OBJ 8192          /* the engine's texture cache is up to 4096, plus targets and views */

enum { VK_ENG_FREE = 0, VK_ENG_COLOR, VK_ENG_DEPTH, VK_ENG_TEXTURE, VK_ENG_VIEW };

typedef struct vk_eng_obj {
    u8       kind;
    VkFormat fmt;
    u32      bpp;                    /* bytes per texel, 0 for depth     */
    u32      w, h;
    vk_image im;                     /* a VIEW owns only im.view            */
    u32      block;                  /* bytes per 4x4 block, 0 = not BC     */
    u32      surface, remap, rsx_fmt;/* VIEW: what it is a view of          */
    u32      tag;                    /* E5: which cache made it, 0 = none   */
    u32      faces;                  /* TEXTURE: 6 = a cube (layers = faces) */
    u32      depth;                  /* TEXTURE: > 1 = a volume (3D image)  */
    /* [res] the size the engine knows it by; w, h above are the image's.
     * scaled: the image is vk_res_px() of gw x gh (else gw, gh == w, h). */
    u32      gw, gh;
    u8       scaled;
    /* (fx12) COLOR: made at the guest's size on the engine's word
     * (color_target_create_guest, PS3RECOMP_FX_GLOW) */
    u8       kept;
    /* [res] DEPTH, PS3RECOMP_VK_ZDIRECT: depth- and stencil-aspect views of
     * the target itself (zv.view, sv.view; 0 when not sampleable), which the
     * depth decodes and snapshots read instead of a buffer copy. COLOR:
     * serial, so the input-attachment sets (vk_fbfin_set) never name a slot
     * reused by a newer target. */
    vk_image zv, sv;
    u32      serial;
    /* [aa] PS3RECOMP_MSAA (vk_msaa.inc): a colour or depth target of the
     * guest's display size (ms_elig) gets, at its first MSAA pass, a
     * multisampled twin (ms) the passes draw into and resolve into `im` at
     * their end -- `im` stays what every reader reads. ms_ok: ms holds the
     * target's picture (a full clear, or a colour copy of `im`); a draw into
     * `im` without it (a 1x pass) clears it. ms_fb / ms_set: the colour
     * copy's framebuffer and descriptor set (vk_ms_unresolve). */
    vk_image ms;
    u8       ms_elig, ms_ok;
    u16      ms_dw, ms_dh;           /* [aa] while !ms_ok: the corner (0,0)-(dw,dh) of `im` newer than ms */
    VkFramebuffer   ms_fb;
    VkDescriptorSet ms_set;
    /* GitHub #27, PS3RECOMP_VK_LOOP_COPY: a depth snapshot / decode made
     * through the decompressing transfer copy (vk_loop_*), for the count */
    u8       loopcp;
} vk_eng_obj;
/* [res] v (guest pixels) in this object's image pixels */
static u32 vk_res_obj_px(const vk_eng_obj* o, u32 v) { return (o && o->scaled) ? (o->scaled == 2 ? vk_up_px(v) : vk_res_px(v)) : v; }
static u32 vk_res_obj_px_x(const vk_eng_obj* o, u32 v) { return (o && o->scaled) ? (o->scaled == 2 ? vk_up_px_x(v) : vk_res_px_x(v)) : v; }   /* [wide] a width */

static vk_eng_obj s_eobj[VK_ENG_MAX_OBJ];
/* (budget) PS3RECOMP_VK_VIEW_LIST (default on; PS3RECOMP_DRAWFAST bit 4096 in the in-run A/B): which surface each
 * VIEW object views (0: not a view) and how many views each surface has, kept beside s_eobj. A released colour target
 * and a surface_view miss scanned all 8,192 objects (~1 MB of s_eobj) for its views (vk_eng_release: 2.9% of the
 * exec thread's samples at m08); now 32 KB, or nothing for a surface without views. Always kept up to date; the
 * switch picks the scan. PS3RECOMP_VK_VIEW_LIST_VERIFY=1: each release also scans the objects and compares. */
static u32 s_vsurf[VK_ENG_MAX_OBJ];
static u32 s_vcount[VK_ENG_MAX_OBJ];
static u64 s_vlist_vchk, s_vlist_vdiff;
static int s_vk_vlist = -1, s_vk_vlist_verify = -1;
static inline int vk_vlist_on(void)
{
    const int lab = g_ps3_lab[PS3_LAB_DRAWFAST];
    if (__builtin_expect(lab >= 0, 0)) return (lab & 4096) != 0;
    if (__builtin_expect(s_vk_vlist < 0, 0)) { const char* e = getenv("PS3RECOMP_VK_VIEW_LIST"); s_vk_vlist = !(e && *e == '0'); }
    return s_vk_vlist;
}
/* (rsx-par) PS3RECOMP_VK_BT: bumped when slot i is released (vk_eng_release) --
 * the engine thread's surface_view memo (vk_threaded_be.h) checks its entries
 * against these while the recording worker runs the releases. */
static u32 s_eobj_sg[VK_ENG_MAX_OBJ];

/* Defined with the E2 pipeline state and the E5 passes further down. */
static void vk_eng_drop_framebuffers(void);
static void vk_eng2_shutdown(void* user);
static void vk_eng5_shutdown(void);

/* ---- [aa] MSAA state (the code: vk_msaa.inc) ----------------------------- */
#define VK_MS_FB_CACHE 32u
#define VK_MS_SETS     128u
static struct {
    int      read;                    /* PS3RECOMP_MSAA read                            */
    u32      want;                    /* asked: 1 off, 2, 4, 8                          */
    u32      n;                       /* in effect (1 = off: none of this runs)         */
    VkSampleCountFlagBits bits;
    int      exts;                    /* the render-pass-2 + depth-resolve extensions on */
    PFN_vkCreateRenderPass2KHR crp2;
    VkRenderPass rp[RSX_BE_MAX_COLOR_TARGETS + 1];   /* n colours + depth, resolves   */
    struct { u32 key[RSX_BE_MAX_COLOR_TARGETS + 1]; VkFramebuffer fb; } fb[VK_MS_FB_CACHE];
    u32      fb_count;
    vk_image scratch;                 /* depth for a pass that names none              */
    u32      scratch_w, scratch_h;
    int      scratch_ok;
    /* the colour copy im -> ms (vk_ms_unresolve) */
    VkRenderPass          urp;
    VkPipeline            upipe;
    VkPipelineLayout      upl;
    VkDescriptorSetLayout ulay;
    VkDescriptorPool      upool;
    VkShaderModule        uvs, ufs;
    VkSampler             usamp;
    u32      usets, ufailed;
    /* counters (the [aa] stats line every 10 s) */
    unsigned long long pass_ms, pass_1x, draw_ms, draw_1x, made, unres, unres_fail,
                       stale_c, stale_z, why[8];
    double   made_mb;
    u64      t_print;
} s_ms = { .want = 1u, .n = 1u, .bits = VK_SAMPLE_COUNT_1_BIT };
static void vk_ms_obj_release(vk_eng_obj* o);
static void vk_ms_clear_color(vk_eng_obj* o, const VkClearColorValue* v);
static void vk_ms_clear_depth(vk_eng_obj* o, VkImageAspectFlags a, const VkClearDepthStencilValue* d);
static void vk_ms_drop_framebuffers(void);
static VkRenderPass vk_ms_render_pass(u32 n);
static void vk_ms_shutdown(void);
/* [aa] PS3RECOMP_ZEQ_BIAS (read at the engine's init; 0 = off) */
static struct { float units; unsigned long long draws; } s_zeq;

static struct {
    u32 rt[RSX_BE_MAX_COLOR_TARGETS], nrt, depth;
} s_eng_bound;

static VkFormat vk_eng_format(rsx_be_format f, u32* bpp)
{
    switch (f) {
    case RSX_BE_FMT_R8:            *bpp = 1;  return VK_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:          *bpp = 2;  return VK_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:      *bpp = 4;  return VK_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_R16:           *bpp = 2;  return VK_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:        *bpp = 4;  return VK_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:       *bpp = 4;  return VK_FORMAT_R16G16_SFLOAT;
    case RSX_BE_FMT_R16G16B16A16F: *bpp = 8;  return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RSX_BE_FMT_R32F:          *bpp = 4;  return VK_FORMAT_R32_SFLOAT;
    case RSX_BE_FMT_R32G32B32A32F: *bpp = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RSX_BE_FMT_BC1:           *bpp = 8;  return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;  /* per block */
    case RSX_BE_FMT_BC2:           *bpp = 16; return VK_FORMAT_BC2_UNORM_BLOCK;
    case RSX_BE_FMT_BC3:           *bpp = 16; return VK_FORMAT_BC3_UNORM_BLOCK;
    default:                       *bpp = 0;  return VK_FORMAT_UNDEFINED;
    }
}

/* (perf) From a rotating cursor: with thousands of live textures a scan from 1
 * walked past every one of them for each new object. A freed handle is reused
 * only after the cursor has gone round, which also keeps a stale handle from
 * naming a new object straight away. */
static u32 vk_eng_alloc(void)
{
    static u32 cur = 1;
    for (u32 n = 1; n < VK_ENG_MAX_OBJ; n++) {
        const u32 i = cur;
        cur = cur + 1 < VK_ENG_MAX_OBJ ? cur + 1 : 1u;
        if (s_eobj[i].kind == VK_ENG_FREE) { s_eobj[i].im.r5ser = 0; return i; }   /* (r8) R5: a new object, no serial */
    }
    { static int said; if (!said++) VK_LOG("engine: object table full (%d)\n", VK_ENG_MAX_OBJ); }
    rsx_lim_event(RSX_LIM_VK_OBJ, 0, "object table full: a texture/target/copy is not made");
    return 0;
}

static vk_eng_obj* vk_eng_get(u32 handle, int kind)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return NULL;
    vk_eng_obj* o = &s_eobj[handle];
    return (o->kind == kind) ? o : NULL;
}

/* Copy `rows` rows of `w` texels from host memory into one level / layer of
 * an image that is in GENERAL (slice `z` of a 3D image's level). */
static int vk_eng_upload_rows(VkImage img, u32 layer, u32 mip, u32 w, u32 h,
                              size_t tight, u32 rows, const void* src, u32 row_bytes, u32 z)
{
    if (tight > row_bytes) tight = row_bytes;
    if (vk_batch_on()) {
        /* Batched: stage in the arena and leave the copy in the batch; it runs
         * after every draw recorded before it and before every draw after. */
        const int64_t so = vk_batch_stage((VkDeviceSize)tight * rows);
        if (so < 0) return -1;
        for (u32 y = 0; y < rows; y++)
            memcpy((u8*)s_batch.sarena.ptr + so + (size_t)y * tight,
                   (const u8*)src + (size_t)y * row_bytes, tight);
        if (vk_begin()) return -1;
        vk_barrier_all();
        vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .bufferOffset = (VkDeviceSize)so,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { 0, 0, (int32_t)z },
            .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyBufferToImage(s_vk.cmd, s_batch.sarena.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        return 0;
    }
    vk_buffer st = {0};
    if (vk_create_host_buffer(&st, (VkDeviceSize)tight * rows, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !st.coherent) { vk_destroy_buffer(&st); return -1; }
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)st.ptr + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { 0, 0, (int32_t)z },
            .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyBufferToImage(s_vk.cmd, st.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        rc = vk_submit_and_wait();
    }
    vk_destroy_buffer(&st);
    return rc;
}

static int vk_eng_upload(VkImage img, u32 layer, u32 mip, u32 w, u32 h, u32 bpp,
                         const void* src, u32 row_bytes)
{
    return vk_eng_upload_rows(img, layer, mip, w, h, (size_t)w * bpp, h, src, row_bytes, 0);
}

/* NV4097 TEXTURE_CONTROL1 crossbar as a Vulkan component mapping: the shared
 * rsx_texture_component_remap() gives, in A,R,G,B order, which uploaded
 * channel (0..3 = R,G,B,A) or constant each output takes -- the table the
 * Metal backend's swizzle_sel reads. */
static VkComponentSwizzle vk_remap_sel(u8 sel)
{
    switch (sel) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case RSX_REMAP_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_ZERO;
    }
}
static VkComponentMapping vk_remap(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    VkComponentMapping m = { vk_remap_sel(sel[1]), vk_remap_sel(sel[2]),
                             vk_remap_sel(sel[3]), vk_remap_sel(sel[0]) };
    return m;
}
/* faces 6: a cube view over the six layers; otherwise a 2D view. */
static int vk_eng_make_view(VkImage img, VkFormat fmt, u32 levels, u32 faces, VkComponentMapping map,
                            VkImageView* out)
{
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
        .viewType = faces == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .components = map,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels ? levels : 1, 0, faces == 6 ? 6u : 1u },
    };
    return pvkCreateImageView(s_vk.device, &vci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

/* [light] The Lighting page's settings this backend owns (ps3_lightfx.h):
 * read by the passes at their next run, so every one is live. */
static int vk_lfx_apply_ssao(const char* v)     { ps3_lightfx_set(PS3_LFX_SSAO, v); return 1; }
static int vk_lfx_apply_strength(const char* v) { ps3_lightfx_set(PS3_LFX_SSAO_STRENGTH, v); return 1; }
static int vk_lfx_apply_dither(const char* v)   { ps3_lightfx_set(PS3_LFX_LIGHT_DITHER, v); return 1; }
static int vk_lfx_apply_tsh(const char* v)      { ps3_lightfx_set(PS3_LFX_TONE_SHADOWS, v); return 1; }
static int vk_lfx_apply_tmid(const char* v)     { ps3_lightfx_set(PS3_LFX_TONE_MIDTONES, v); return 1; }
static int vk_lfx_apply_thi(const char* v)      { ps3_lightfx_set(PS3_LFX_TONE_HIGHLIGHTS, v); return 1; }
static int vk_lfx_apply_clarity(const char* v)  { ps3_lightfx_set(PS3_LFX_CLARITY, v); return 1; }

/* ---- [res] GPU savings (2026-11-09), read once at the engine's init --------
 * PS3RECOMP_VK_ZDIRECT (default on; 0 = the copies): the engine's depth
 *   targets are sampleable and carry depth- and stencil-aspect views; the
 *   depth-as-RGBA8 decode reads them in its one pass and the R32F depth
 *   snapshot is a pass reading the depth view -- instead of depth -> buffer ->
 *   R32F image (+ stencil -> buffer -> R8) for every decode and snapshot, the
 *   bulk of the 1080p GPU growth. Same values (rsx_vk_passes_glsl.h).
 * PS3RECOMP_VK_FBF=input|copy (default input): the engine's framebuffer fetch
 *   (decals that read the G-buffer they draw into) through Vulkan input
 *   attachments: every engine render pass declares its colour attachments as
 *   input attachments with a by-region self-dependency, the program reads the
 *   attachment of its own pixel (set 1, vk_fbfin_set), and a by-region barrier
 *   before each such draw makes the draws before it visible -- the semantics of
 *   the copy taken before each draw, without the full-target copies and the
 *   pass break each one cost. copy = vk_res_fbf_rewrite's copies (as before). */
#define VK_FBFIN_SETS 256u
static struct {
    int  init, zdirect, fbf_in;
    VkDescriptorSetLayout lay;          /* set 1: input attachments 0..3 (bindings k and 16 + k) */
    VkPipelineLayout      pl;           /* { the guest set layout, lay } */
    VkDescriptorPool      pool;
    u32  ne, serial;
    struct { u32 n, h[RSX_BE_MAX_COLOR_TARGETS], ser[RSX_BE_MAX_COLOR_TARGETS]; VkDescriptorSet set; } e[VK_FBFIN_SETS];
} s_ropt;
static void vk_loop_init(void);   /* GitHub #27: PS3RECOMP_VK_LOOP_COPY, below */
static void vk_ropt_init(void)
{
    if (s_ropt.init || !s_vk.device) return;
    s_ropt.init = 1;
    const char* z = getenv("PS3RECOMP_VK_ZDIRECT");
    s_ropt.zdirect = !(z && z[0] == '0');
    if (s_ropt.zdirect) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) s_ropt.zdirect = 0;
    }
    const char* f = getenv("PS3RECOMP_VK_FBF");
    s_ropt.fbf_in = !(f && !strcmp(f, "copy")) && s_g.on && s_g.set_layout;
    if (s_ropt.fbf_in) {
        /* glslang adds the texture register shift (RSX_SPIRV_TEXTURE_BINDING) to
         * a subpass input's explicit [[vk::binding]] (iomapper: a subpass input is
         * a texture type): both numbers are declared, the shader uses one */
        VkDescriptorSetLayoutBinding b[2 * RSX_BE_MAX_COLOR_TARGETS];
        for (u32 k = 0; k < RSX_BE_MAX_COLOR_TARGETS; k++) {
            b[2 * k]     = (VkDescriptorSetLayoutBinding){ k, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1,
                                                           VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
            b[2 * k + 1] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + k,
                                                           VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1,
                                                           VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
        }
        VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                .bindingCount = 2 * RSX_BE_MAX_COLOR_TARGETS, .pBindings = b };
        const VkDescriptorSetLayout sl[2] = { s_g.set_layout, VK_NULL_HANDLE };
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, VK_FBFIN_SETS * 2u * RSX_BE_MAX_COLOR_TARGETS };
        VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                           .maxSets = VK_FBFIN_SETS, .poolSizeCount = 1, .pPoolSizes = &ps };
        int ok = pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_ropt.lay) == VK_SUCCESS;
        if (ok) {
            VkDescriptorSetLayout sl2[2] = { sl[0], s_ropt.lay };
            VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                .setLayoutCount = 2, .pSetLayouts = sl2 };
            ok = pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_ropt.pl) == VK_SUCCESS &&
                 pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_ropt.pool) == VK_SUCCESS;
        }
        if (!ok) {
            if (s_ropt.pool) pvkDestroyDescriptorPool(s_vk.device, s_ropt.pool, NULL);
            if (s_ropt.pl)   pvkDestroyPipelineLayout(s_vk.device, s_ropt.pl, NULL);
            if (s_ropt.lay)  pvkDestroyDescriptorSetLayout(s_vk.device, s_ropt.lay, NULL);
            s_ropt.pool = VK_NULL_HANDLE; s_ropt.pl = VK_NULL_HANDLE; s_ropt.lay = VK_NULL_HANDLE;
            s_ropt.fbf_in = 0;
        }
    }
    VK_LOG("engine: depth read in place %s (PS3RECOMP_VK_ZDIRECT), framebuffer fetch through %s (PS3RECOMP_VK_FBF)\n",
           s_ropt.zdirect ? "on" : "off", s_ropt.fbf_in ? "input attachments" : "copies");
    vk_loop_init();
}

/* ---- GitHub #27: PS3RECOMP_VK_LOOP_COPY -----------------------------------
 * Black spots on cutscene faces on AMD RDNA3 (Windows driver) only. The two
 * character shadow masks (fp c70407ba5c029d1c, 25f427a67ef667f7) read the
 * depth buffer's bytes on unit 0: the engine hands them a depth-as-RGBA8
 * decode (rsx_draw_engine.c, colour-format read of a depth buffer ->
 * eng_zdepth_snapshot_rgba8_sized -> vk_eng_depth_snapshot_rgba8), and the
 * shadow map they compare with is an R32F depth snapshot. Both are separate
 * images made OUTSIDE any render pass (vk_begin ends the open pass) behind a
 * global ALL_COMMANDS write->read barrier, and no guest draw ever samples a
 * DEPTH object (vk_eng_sample_view): not a feedback loop, and synchronised.
 * What is left vendor-specific is HOW the decode reads the depth: with
 * PS3RECOMP_VK_ZDIRECT (default since 2026-11-09) it samples the live
 * D32_SFLOAT_S8_UINT attachment in place, through depth- and stencil-aspect
 * views, in VK_IMAGE_LAYOUT_GENERAL. That is legal, but it leans on the driver
 * keeping AMD's compressed depth/stencil (HTILE) readable by the texture unit
 * in GENERAL with no layout transition ever -- the area RPCS3 lists AMD
 * driver bugs in. On, every depth decode and snapshot reads the depth target
 * through vkCmdCopyImageToBuffer instead (a transfer: the driver must hand
 * out decompressed depth and stencil), after an explicit
 * attachment-write -> transfer-read barrier: the pre-ZDIRECT path, the same
 * values. Only depth reads take it; nothing else changes.
 * PS3RECOMP_VK_LOOP_COPY=1 / 0 / 2 (=2: in place, in a read-only layout, vk_loop_ro). Unset: off on every GPU
 * (2026-12-02). It was on for AMD in v0.6.4 only, never run there: in #27 the players' own copy test
 * (PS3RECOMP_VK_ZDIRECT=0, these copies) left the spots as they were, the NaN rules (PS3RECOMP_VK_NAN_PRESERVE,
 * RSX_FP_NAN_MODE) fixed them, and v0.6.3 shipped those without this. On AMD it cost ~4.5 ms of GPU a frame
 * (~50 copies; 100 -> 173 fps on the m-route with PS3RECOMP_VK_AS_VENDOR=0x1002). */
static struct { int on, ro, why; u32 vendor; u64 copies, draws; int told_first, told_end; } s_loop;
static void vk_loop_init(void)
{
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_loop.vendor = p.vendorID;
    const char* e = getenv("PS3RECOMP_VK_LOOP_COPY");
    if (e && *e) { s_loop.on = *e != '0' && *e != '2'; s_loop.ro = *e == '2'; s_loop.why = 1; }
    else         { s_loop.on = 0; s_loop.why = 0; }
    /* the copy needs a depth aspect that copies out as floats (D32 / D32S8) */
    if (s_loop.on && s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
        s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) { s_loop.on = 0; s_loop.why = 2; }
    VK_LOG("engine: depth reads through a decompressing copy %s (PS3RECOMP_VK_LOOP_COPY%s; GitHub #27)\n",
           s_loop.on ? "on" : s_loop.ro ? "off: read in place, in a read-only layout (=2)" : "off",
           s_loop.why == 1 ? " set" : s_loop.why == 2 ? ": needs a D32 depth format"
                           : " unset: off (the NaN rules fix #27)");
}
/* Explicit: depth/stencil attachment writes (and clears) before -> the
 * transfer's read of the depth target. The global barrier the copies already
 * record covers it; this names the exact stages for the driver. */
static void vk_loop_barrier(VkImage img)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_DS_ASPECT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS } };
    pvkCmdPipelineBarrier(s_vk.cmd,
                          VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                          VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
/* PS3RECOMP_VK_LOOP_COPY=2: the in-place reads (ZDIRECT) with the depth target in
 * DEPTH_STENCIL_READ_ONLY_OPTIMAL for the pass, GENERAL again after it. A layout transition is where a driver
 * must make compressed depth / stencil (AMD's HTILE) readable by the texture unit -- what the copy guarantees,
 * without the two copies a read (~0.13 ms each at 720p, ~50 a frame in the city). before: 1 = ahead of the pass. */
static void vk_loop_ro(VkImage img, int before)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = before ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT) : 0,
        .dstAccessMask = before ? VK_ACCESS_SHADER_READ_BIT
                                : (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                   VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT),
        .oldLayout = before ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
        .newLayout = before ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_DS_ASPECT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS } };
    pvkCmdPipelineBarrier(s_vk.cmd,
                          before ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                    VK_PIPELINE_STAGE_TRANSFER_BIT)
                                 : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          before ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    if (before) s_loop.copies++;
}
static void vk_loop_report(void)
{
    if (!(s_loop.on || s_loop.ro) || s_loop.told_end) return;
    s_loop.told_end = 1;
    VK_LOG("engine: PS3RECOMP_VK_LOOP_COPY this session: %llu depth copies, %llu draws read one\n",
           (unsigned long long)s_loop.copies, (unsigned long long)s_loop.draws);
}
/* A draw's units (bind_textures): count it once if one reads such a copy. */
static void vk_loop_note_draw(const u32* textures, u32 mask)
{
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        if (!((mask >> u) & 1u)) continue;
        u32 t = textures[u];
        if (!t || t >= VK_ENG_MAX_OBJ) continue;
        if (s_eobj[t].kind == VK_ENG_VIEW) t = s_eobj[t].surface;
        if (t && t < VK_ENG_MAX_OBJ && s_eobj[t].loopcp) {
            if (!s_loop.draws++ && !s_loop.told_first) {
                s_loop.told_first = 1;
                VK_LOG("engine: PS3RECOMP_VK_LOOP_COPY: first draw reading a copied depth (count at exit)\n");
            }
            return;
        }
    }
}
static void vk_ropt_shutdown(void)
{
    vk_loop_report();
    if (s_vk.device && (s_ropt.pool || s_ropt.pl || s_ropt.lay)) {
        if (pvkDeviceWaitIdle) pvkDeviceWaitIdle(s_vk.device);
        if (s_ropt.pool) pvkDestroyDescriptorPool(s_vk.device, s_ropt.pool, NULL);
        if (s_ropt.pl)   pvkDestroyPipelineLayout(s_vk.device, s_ropt.pl, NULL);
        if (s_ropt.lay)  pvkDestroyDescriptorSetLayout(s_vk.device, s_ropt.lay, NULL);
    }
    memset(&s_ropt, 0, sizeof s_ropt);
}
/* Set 1 of a draw that reads its own targets (input mode): the targets'
 * views as input attachments 0..n-1. Made once per target set and never
 * rewritten; a slot reused by a newer target has another serial, so it gets a
 * new set. A full pool: everything that may name its sets is waited for, then
 * it starts over. Called outside a render pass (it may flush). */
static VkDescriptorSet vk_fbfin_set(const u32* rt, u32 n)
{
    if (!s_ropt.pool || !n || n > RSX_BE_MAX_COLOR_TARGETS) return VK_NULL_HANDLE;
    for (u32 i = 0; i < s_ropt.ne; i++) {
        if (s_ropt.e[i].n != n) continue;
        u32 k = 0;
        while (k < n && s_ropt.e[i].h[k] == rt[k] && s_ropt.e[i].ser[k] == s_eobj[rt[k]].serial) k++;
        if (k == n) return s_ropt.e[i].set;
    }
    if (s_ropt.ne == VK_FBFIN_SETS) {
        rsx_lim_event(RSX_LIM_VK_FBFIN, 0, "input-attachment sets used up: flush, wait and reset");
        vk_batch_flush();
        vk_fif_wait_other();
        pvkResetDescriptorPool(s_vk.device, s_ropt.pool, 0);
        s_ropt.ne = 0;
    }
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_ropt.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_ropt.lay };
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorImageInfo ii[RSX_BE_MAX_COLOR_TARGETS];
    VkWriteDescriptorSet w[2 * RSX_BE_MAX_COLOR_TARGETS];
    for (u32 k = 0; k < n; k++) {
        ii[k] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, s_eobj[rt[k]].im.view, VK_IMAGE_LAYOUT_GENERAL };
        for (u32 j = 0; j < 2; j++)
            w[2 * k + j] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                                   .dstBinding = j ? RSX_SPIRV_TEXTURE_BINDING + k : k,
                                                   .descriptorCount = 1,
                                                   .descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
                                                   .pImageInfo = &ii[k] };
    }
    pvkUpdateDescriptorSets(s_vk.device, 2 * n, w, 0, NULL);
    s_ropt.e[s_ropt.ne].n = n;
    for (u32 k = 0; k < n; k++) { s_ropt.e[s_ropt.ne].h[k] = rt[k]; s_ropt.e[s_ropt.ne].ser[k] = s_eobj[rt[k]].serial; }
    s_ropt.e[s_ropt.ne++].set = set;
    return set;
}
/* ---- [res] GPU savings end ---- */

/* [res] the session's internal resolution, read once at the engine's init
 * (the vtable path never scales: vk_res_off when the engine does not start). */
static void vk_res_off(void)
{
    if (s_res.disp.img || s_res.disp.view) {
        if (s_vk.device && pvkDeviceWaitIdle) pvkDeviceWaitIdle(s_vk.device);
        vk_destroy_image_real(&s_res.disp);
    }
    if (s_res.readback.buf) vk_destroy_buffer(&s_res.readback);
    if (s_wide.black.img || s_wide.black.view) vk_destroy_image_real(&s_wide.black);   /* [wide] */
    if (s_up.dh.img || s_up.dh.view) vk_destroy_image_real(&s_up.dh);                  /* [up] */
    if (s_up.lo.img || s_up.lo.view) vk_destroy_image_real(&s_up.lo);                  /* [up] */
    s_res.on = 0; s_res.q = 12u; s_res.s = 1.0f; s_res.dw = s_res.dh = 0;
    s_res.xn = s_res.xd = 12u; s_res.sx = 1.0f;                               /* [wide] */
    s_up.on = 0; vk_postfx_split_active(0);                                   /* [up] */
    s_wide.on = s_wide.pin = s_wide.bars = 0;                                 /* [wide] */
    rsx_fp_set_wpos_live(0);                                                  /* [live] the vtable path bakes it (scale 1) */
    rsx_fp_set_wpos_scale_xy(1.0f, 1.0f);
    vk_postfx_render_scale_active(1.0f);
    vk_postfx_aspect_active(1.0f);
    { void spu_edge_vp_set(float, float); spu_edge_vp_set(1.0f, 1.0f); }   /* (edgevp) */
}
static void vk_res_init(void)
{
    if (s_res.on) return;
    s_res.gw = s_vk.width; s_res.gh = s_vk.height;
    u32 q = (u32)(vk_postfx_render_scale_wanted() * 12.0f + 0.5f);   /* twelfths, 1x..4x */
    if (q < 12u) q = 12u;
    q = vk_up_init_scale(q);                        /* [up] PS3RECOMP_UPSCALE_MODE: from the window */
    /* [wide] a wide picture scales x even at 720p; [up] the split at any scale */
    if ((q == 12u && !s_wide.on && !s_up.on) || q > 48u || !s_vk.device) {
        s_up.on = 0;
        vk_postfx_render_scale_active(1.0f);
        if (s_wide.on) vk_res_off();
        return;
    }
    s_res.q = q; s_res.s = (float)q / 12.0f; s_res.on = 1;
    if (s_wide.on) {   /* [wide] x: q/12 x (camera width / guest width), as a fraction */
        s_res.xn = q * s_wide.cw; s_res.xd = 12u * s_vk.width;
        s_res.sx = (float)((double)s_res.xn / (double)s_res.xd);
    } else {
        s_res.xn = q; s_res.xd = 12u; s_res.sx = s_res.s;
    }
    s_res.dw = vk_res_px_x(s_vk.width); s_res.dh = vk_res_px(s_vk.height);
    if (s_up.on) { s_res.dw = s_up.w; s_res.dh = s_up.h; }   /* [up] the present gets the display buffers' size */
    if (vk_create_image(&s_res.disp, VK_FORMAT_R8G8B8A8_UNORM, s_res.dw, s_res.dh,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT) ||
        vk_create_host_buffer(&s_res.readback, (VkDeviceSize)s_res.dw * s_res.dh * 4u,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT) ||
        (s_wide.on && vk_create_image(&s_wide.black, VK_FORMAT_R8G8B8A8_UNORM, 8u, 8u,       /* [wide] */
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT)) || vk_begin()) {
        VK_LOG("internal resolution x%.2f: no %ux%u display image -- 720p%s\n", (double)s_res.s, s_res.dw, s_res.dh,
               s_wide.on ? ", 16:9" : "");
        vk_res_off();
        return;
    }
    vk_barrier_image(s_res.disp.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_res.disp.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
    if (s_wide.black.img) {   /* [wide] the bars' source */
        vk_barrier_image(s_wide.black.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        pvkCmdClearColorImage(s_vk.cmd, s_wide.black.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
    }
    vk_submit_and_wait();
    rsx_fp_set_wpos_scale_xy(s_res.sx, s_res.s);   /* [wide] x apart (sx == s at 16:9) */
    vk_postfx_aspect_active(s_res.sx / s_res.s);   /* [wide] the menu's "now" line */
    if (s_wide.on)
        VK_LOG("aspect: the title's cameras see %ux%u: screen targets %.4fx wide, %.2fx high (display image %ux%u); "
               "the HUD keeps 16:9 (PS3_ASPECT_HUD_AFTER)\n",
               s_wide.cw, s_vk.height, (double)s_res.sx, (double)s_res.s, s_res.dw, s_res.dh);
    /* The decompiler's PS3_RES_SHADOW_FIX scales unnormalised shadow-map
     * coordinates for a map made at the scaled size: the maps stay at their own
     * size here (they never fit the display), so it stays off. */
    if (!getenv("PS3_RES_SHADOW_FIX")) ps3_setting_setenv("PS3_RES_SHADOW_FIX", "0");
    vk_postfx_render_scale_active(s_res.s);
    { void spu_edge_vp_set(float, float); spu_edge_vp_set(s_res.sx, s_res.s); }   /* (edgevp) Edge culls for this raster */
    VK_LOG("internal resolution x%.2f: screen targets up to %ux%u render at %u%% (display image %ux%u); "
           "shadow maps and guest textures at their own size\n",
           (double)s_res.s, s_res.gw, s_res.gh, (s_res.q * 100u + 6u) / 12u, s_res.dw, s_res.dh);
    vk_up_init_done();                              /* [up] */
}

static int vk_eng_init(void* user, u32 width, u32 height)
{
    (void)user; (void)width; (void)height;
    rsx_fp_set_wpos_live(1);                        /* [live] programs read the scale per draw (fp_alpha.w) */
    vk_res_init();                                  /* [res] */
    vk_live_init();                                 /* [live] RENDER_SCALE / UPSCALE_MODE / UPSCALER in the game */
    /* [aa] Edge Geometry (SPU) drops every triangle that covers no pixel
     * centre of the raster it is told about (edgevp): the thin segments of
     * the masts' shrouds, which is why MSAA at 1080p left them dotted while a
     * 4K internal resolution (Edge told 4K) drew them whole. With MSAA, Edge
     * is told the sample grid: n x the raster on each axis holds every
     * standard 2x/4x/8x sample position (capped at the 8x Edge takes).
     * Measured (2026-11-16): no visible change on the shrouds (nor with mesh
     * trimming off: the culling is not their cause) and +0.4 ms GPU at 4x,
     * so opt-in: PS3RECOMP_MSAA_EDGE=1; unset = the pixel raster, as before. */
    if (s_ms.n > 1u) {
        const char* e = getenv("PS3RECOMP_MSAA_EDGE");
        if (e && e[0] == '1') {
            const float bx = s_res.on ? s_res.sx : 1.0f, by = s_res.on ? s_res.s : 1.0f;
            float kx = bx * (float)s_ms.n, ky = by * (float)s_ms.n;
            if (kx > 8.0f) kx = 8.0f;
            if (ky > 8.0f) ky = 8.0f;
            { void spu_edge_vp_set(float, float); spu_edge_vp_set(kx, ky); }
            VK_LOG("[aa] Edge culls at the MSAA sample grid: x%.2f x %.2f of 720p (PS3RECOMP_MSAA_EDGE)\n",
                   (double)kx, (double)ky);
        }
    }
    vk_ropt_init();                                 /* [res] the GPU savings' switches */
    ps3_setting_register("PS3RECOMP_SSAO", vk_lfx_apply_ssao);
    ps3_setting_register("PS3RECOMP_SSAO_STRENGTH", vk_lfx_apply_strength);
    ps3_setting_register("PS3RECOMP_LIGHT_DITHER", vk_lfx_apply_dither);
    ps3_setting_register("PS3RECOMP_TONE_SHADOWS", vk_lfx_apply_tsh);
    ps3_setting_register("PS3RECOMP_TONE_MIDTONES", vk_lfx_apply_tmid);
    ps3_setting_register("PS3RECOMP_TONE_HIGHLIGHTS", vk_lfx_apply_thi);
    ps3_setting_register("PS3RECOMP_CLARITY", vk_lfx_apply_clarity);
    memset(s_eobj, 0, sizeof s_eobj);
    memset(&s_eng_bound, 0, sizeof s_eng_bound);
    vk_fd_init();                                   /* (fastdraw) PS3RECOMP_ENG_FASTDRAW / PS3RECOMP_VK_FASTDRAW */
    /* [aa] PS3RECOMP_ALPHA_AA=off|mip|cov|on (read at start; on = mip + cov):
     * the alpha test of thin cut-outs (rsx_fp_apply_alpha_aa). cov only does
     * anything in MSAA passes, so without MSAA it is not asked for and the
     * programs stay as mip alone (or nothing) makes them. */
    { const char* e = getenv("PS3RECOMP_ALPHA_AA");
      int mip = 0, cov = 0;
      if (e && *e) {
          mip = !strcmp(e, "mip") || !strcmp(e, "on") || !strcmp(e, "1");
          cov = !strcmp(e, "cov") || !strcmp(e, "on") || !strcmp(e, "1");
      }
      rsx_fp_alpha_aa_set(mip, cov && s_ms.n > 1u);
      static const char* const kPost[3] = { "off", "FXAA", "SMAA" };
      const int pa = vk_postfx_aa();
      char msa[48];
      if (s_ms.n > 1u) snprintf(msa, sizeof msa, "%ux", s_ms.n);
      else if (s_ms.want > 1u) snprintf(msa, sizeof msa, "off (%ux asked: not available)", s_ms.want);
      else snprintf(msa, sizeof msa, "off");
      VK_LOG("[aa] anti-aliasing: post AA %s (PS3RECOMP_AA), MSAA %s (PS3RECOMP_MSAA), thin cut-outs: %s%s "
             "(PS3RECOMP_ALPHA_AA=%s), internal resolution x%.2f\n",
             pa >= 0 && pa < 3 ? kPost[pa] : "?", msa,
             mip ? "mip-scaled alpha test" : "the game's alpha test",
             cov && s_ms.n > 1u ? " + alpha to coverage in MSAA passes" : cov ? " (coverage needs MSAA: not used)" : "",
             e && *e ? e : "off", (double)s_res.s); }
    /* [aa] the dotted shrouds: re-drawn geometry whose depth differs from its
     * G-buffer twin's by a few ULPs. PS3RECOMP_VP_PRECISE=1: every vertex
     * program NoContraction (rsx_vp_set_precise); PS3RECOMP_ZEQ_BIAS=<units>:
     * single-target LEQUAL re-draws that many depth units closer. Both read
     * at start, both off by default (programs and pipelines as before). */
    { const char* e = getenv("PS3RECOMP_VP_PRECISE");
      rsx_vp_set_precise(e && e[0] == '1');
      const char* z = getenv("PS3RECOMP_ZEQ_BIAS");
      s_zeq.units = z && *z ? (float)atof(z) : 0.0f;
      if (s_zeq.units < 0.0f || s_zeq.units > 4096.0f) s_zeq.units = 0.0f;
      if (rsx_vp_precise() || s_zeq.units != 0.0f)
          VK_LOG("[aa] re-drawn geometry: vertex programs %s (PS3RECOMP_VP_PRECISE), LEQUAL re-draw bias %.1f units "
                 "(PS3RECOMP_ZEQ_BIAS)\n", rsx_vp_precise() ? "precise (NoContraction)" : "as before",
                 (double)s_zeq.units); }
    { void vk_pa_start_early(void); vk_pa_start_early(); }   /* (shader064) the prewarm from here, not at the first pipeline */
    return s_vk.device ? 0 : -1;
}

/* the colour copies (vk_eng_color_snapshot): here so a release can drop its own */
#define VK_TAG_REDUCE     0xF1000000u       /* (fx12) an averaged-down colour copy */
static void vk_red_forget(void* user, u32 src);
#define VK_CSNAP_MAX      64u
#define VK_TAG_CSNAP      0xC5000000u       /* a colour copy                      */
static struct { u32 src, dst; } s_csnap[VK_CSNAP_MAX];
static u32 s_csnap_count;
static void vk_eng_release(void* user, u32 handle)
{
    (void)user;
    if (!handle || handle >= VK_ENG_MAX_OBJ || s_eobj[handle].kind == VK_ENG_FREE) return;
    vk_up_forget(handle);   /* [up] */
    s_eobj_gen++;
    __atomic_fetch_add(&s_eobj_sg[handle], 1u, __ATOMIC_RELEASE);   /* (rsx-par) */
    /* (rsx5) a released target's colour copy goes with it: its entry used to
     * stay, so recycled targets used the table up (64) and leaked a copy each */
    /* (fx12) and its averaged-down copies (vk_eng_color_reduce) */
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].tag != VK_TAG_REDUCE) vk_red_forget(user, handle);
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].tag != VK_TAG_CSNAP)
        for (u32 i = 0; i < s_csnap_count; i++)
            if (s_csnap[i].src == handle) {
                const u32 d = s_csnap[i].dst;
                s_csnap[i].src = s_csnap[i].dst = 0;
                if (d && d < VK_ENG_MAX_OBJ && s_eobj[d].kind == VK_ENG_COLOR && s_eobj[d].tag == VK_TAG_CSNAP)
                    vk_eng_release(user, d);
            }
    if (s_eobj[handle].kind == VK_ENG_COLOR) {
        if (__builtin_expect(s_vk_vlist_verify < 0, 0)) { const char* e = getenv("PS3RECOMP_VK_VIEW_LIST_VERIFY"); s_vk_vlist_verify = e && *e == '1'; }
        if (s_vk_vlist_verify) {   /* (budget) the list against the objects */
            u32 n = 0, bad = 0;
            for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) {
                const int v = s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == handle;
                n += (u32)v; bad += (u32)(v != (s_vsurf[i] == handle));
            }
            s_vlist_vchk++;
            if (bad || n != s_vcount[handle]) {
                s_vlist_vdiff++;
                if (s_vlist_vdiff <= 32u) VK_LOG("[view-list-verify] surface %u: %u views by the scan, %u counted, %u slots differ\n",
                                                 handle, n, s_vcount[handle], bad);
            }
        }
        if (vk_vlist_on()) {
            for (u32 i = 1; i < VK_ENG_MAX_OBJ && s_vcount[handle]; i++)
                if (s_vsurf[i] == handle) {
                    __atomic_fetch_add(&s_eobj_sg[i], 1u, __ATOMIC_RELEASE);   /* (rsx-par) */
                    vk_destroy_image(&s_eobj[i].im);
                    memset(&s_eobj[i], 0, sizeof s_eobj[i]);
                    s_vsurf[i] = 0; s_vcount[handle]--;
                }
        } else
        for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
            if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == handle) {
                __atomic_fetch_add(&s_eobj_sg[i], 1u, __ATOMIC_RELEASE);   /* (rsx-par) */
                vk_destroy_image(&s_eobj[i].im);
                memset(&s_eobj[i], 0, sizeof s_eobj[i]);
                if (s_vsurf[i] == handle) { s_vsurf[i] = 0; s_vcount[handle]--; }   /* (budget) the list kept */
            }
    }
    /* A depth target's snapshots are the engine's to release (E4). */
    if (s_eobj[handle].kind == VK_ENG_COLOR || s_eobj[handle].kind == VK_ENG_DEPTH)
        vk_eng_drop_framebuffers();
    /* [res] a depth target's own views (PS3RECOMP_VK_ZDIRECT): view-only
     * images, so vk_destroy_image defers them like the image itself */
    if (s_eobj[handle].zv.view) vk_destroy_image(&s_eobj[handle].zv);
    if (s_eobj[handle].sv.view) vk_destroy_image(&s_eobj[handle].sv);
    vk_ms_obj_release(&s_eobj[handle]);        /* [aa] its multisampled twin */
    vk_destroy_image(&s_eobj[handle].im);      /* idle: submissions are waited on */
    if (s_vsurf[handle]) {                     /* (budget) a view released itself: off its surface's list */
        if (s_vcount[s_vsurf[handle]]) s_vcount[s_vsurf[handle]]--;
        s_vsurf[handle] = 0;
    }
    memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
}

static void vk_tsp_stop(void);
static void vk_eng_shutdown(void* user)
{
    vk_pa_stop();                                   /* (stutter) before the pipelines go */
    vk_tsp_stop();                                  /* (#171) the spare texture blocks' thread */
    vk_batch_flush();
    vk_eng5_shutdown();
    vk_eng2_shutdown(user);
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) vk_eng_release(user, i);
    vk_ropt_shutdown();                             /* [res] */
    vk_ms_shutdown();                               /* [aa] */
    while (s_texpool_n) vk_destroy_image_real(&s_texpool[--s_texpool_n]);   /* (#171) */
    s_texpool_kb = 0;
}

static void vk_eng_submit_and_wait(void* user, u32 reason)
{
    (void)user; (void)reason;
    /* Unbatched every submission has already completed; batched, this is
     * where the engine needs the recorded work done. */
    vk_batch_flush();
}

/* [res] gw x gh in guest pixels; scaled: the image is vk_res_px() of that. */
static u32 vk_eng_color_target_make(void* user, rsx_be_format fmt, u32 gw, u32 gh, int scaled,
                                    const void* seed, u32 seed_row_bytes)
{
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    scaled = !s_res.on ? 0 : (scaled == 2 && s_up.on) ? 2 : scaled ? 1 : 0;   /* [up] 2 = a display buffer */
    const u32 w = scaled == 2 ? vk_up_px_x(gw) : scaled ? vk_res_px_x(gw) : gw;   /* [res] the image ([wide] x apart) */
    const u32 h = scaled == 2 ? vk_up_px(gh) : scaled ? vk_res_px(gh) : gh;
    /* E1: the render pass is built for R8G8B8A8, so that is the one colour
     * target format for now; FP16 HDR targets need their own pass. */
    if (vf != VK_FORMAT_R8G8B8A8_UNORM || !w || !h || gw > 4096u || gh > 4096u || w > 16384u || h > 16384u) {
        VK_LOG("engine: colour target format %d %ux%u not supported yet\n", (int)fmt, w, h);
        return 0;
    }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image(&o->im, vf, w, h,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        (s_ropt.fbf_in ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0u),   /* [res] */
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_COLOR; o->fmt = vf; o->bpp = bpp; o->w = w; o->h = h;
    o->gw = gw; o->gh = gh; o->scaled = (u8)scaled;
    o->serial = ++s_ropt.serial;                    /* [res] vk_fbfin_set's key */
    /* UNDEFINED -> GENERAL, then the guest's own bytes when the engine could
     * resolve them, else transparent black so the contents are defined. */
    if (vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue zero = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
    /* Batched, the transition and clear simply join the batch. */
    if (!s_batch.recording && vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    if (seed && seed_row_bytes && !scaled)
        vk_eng_upload(o->im.img, 0, 0, w, h, bpp, seed, seed_row_bytes);
    else if (seed && seed_row_bytes && seed_row_bytes >= gw * bpp) {
        /* [res] the guest's bytes, nearest-neighbour up to the scaled size
         * (rsx_metal_backend.m eng_color_target_create) */
        u8* up = (u8*)malloc((size_t)w * h * bpp);
        if (up) {
            for (u32 y = 0; y < h; y++) {
                u32 gy = scaled == 2 ? (u32)((u64)y * gh / h) : y * 12u / s_res.q; if (gy >= gh) gy = gh - 1u;   /* [up] */
                const u8* srow = (const u8*)seed + (size_t)gy * seed_row_bytes;
                u8* drow = up + (size_t)y * w * bpp;
                for (u32 x = 0; x < w; x++) {
                    u32 gx = scaled == 2 ? (u32)((u64)x * gw / w) : (u32)((u64)x * s_res.xd / s_res.xn); if (gx >= gw) gx = gw - 1u;   /* [wide] x * 12 / q at 16:9 */
                    memcpy(drow + (size_t)x * bpp, srow + (size_t)gx * bpp, bpp);
                }
            }
            vk_eng_upload(o->im.img, 0, 0, w, h, bpp, up, w * bpp);
            free(up);
        }
    }
    return hd;
}
static u32 vk_eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                      const void* seed, u32 seed_row_bytes)
{
    /* [res] the screen-space chain is scaled: whatever fits the display */
    const u32 hd = vk_eng_color_target_make(user, fmt, w, h, vk_res_fits(w, h), seed, seed_row_bytes);
    /* [aa] the display-size targets (the scene, the G-buffer) may be drawn multisampled */
    if (hd && s_ms.n > 1u && w == s_vk.width && h == s_vk.height) s_eobj[hd].ms_elig = 1;
    return hd;
}

/* (fx12) rsx_draw_backend.color_target_create_guest (the engine's
 * PS3RECOMP_FX_GLOW list: the game's glow and blur chain): at the guest's
 * size whatever the internal resolution, so the game's texel-step filters
 * step one texel again. Its passes draw with a depth buffer of the scaled
 * size (larger than the target: the framebuffer takes its corner). */
static u32 vk_eng_color_target_create_guest(void* user, rsx_be_format fmt, u32 w, u32 h,
                                            const void* seed, u32 seed_row_bytes)
{
    const u32 hd = vk_eng_color_target_make(user, fmt, w, h, 0, seed, seed_row_bytes);
    if (hd) s_eobj[hd].kept = 1;
    return hd;
}
#include "vk_upscale.inc"                           /* [up] PS3RECOMP_UPSCALE_MODE */

static u32 vk_eng_depth_target_create(void* user, u32 gw, u32 gh)
{
    (void)user;
    const int scaled = vk_res_fits(gw, gh);                              /* [res] as the colour targets */
    const u32 w = scaled ? vk_res_px_x(gw) : gw, h = scaled ? vk_res_px(gh) : gh;   /* [wide] x apart */
    if (!w || !h || gw > 4096u || gh > 4096u || w > 16384u || h > 16384u) return 0;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image(&o->im, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        (s_ropt.zdirect ? VK_IMAGE_USAGE_SAMPLED_BIT : 0u),           /* [res] */
                        VK_DS_ASPECT)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_DEPTH; o->fmt = s_vk.depth_format; o->w = w; o->h = h;
    o->gw = gw; o->gh = gh; o->scaled = (u8)scaled;
    if (s_ropt.zdirect) {   /* [res] the views the decodes and snapshots read (PS3RECOMP_VK_ZDIRECT) */
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = o->im.img,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_vk.depth_format,
            .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
        if (pvkCreateImageView(s_vk.device, &vci, NULL, &o->zv.view) != VK_SUCCESS) o->zv.view = VK_NULL_HANDLE;
        if (o->zv.view && (VK_DS_ASPECT & VK_IMAGE_ASPECT_STENCIL_BIT)) {
            vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            if (pvkCreateImageView(s_vk.device, &vci, NULL, &o->sv.view) != VK_SUCCESS) o->sv.view = VK_NULL_HANDLE;
        }
    }
    /* Far plane, for the reason the display depth starts there. */
    if (vk_begin()) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { VK_DS_ASPECT, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (!s_batch.recording && vk_submit_and_wait()) { vk_eng_release(user, hd); return 0; }
    if (s_ms.n > 1u && gw == s_vk.width && gh == s_vk.height) o->ms_elig = 1;   /* [aa] as the colour targets */
    return hd;
}

static void vk_eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    (void)user;
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    if (s_fdb.verify) {   /* (fastdraw) the epoch moves only for a change */
        int ch = count != s_eng_bound.nrt || depth != s_eng_bound.depth;
        for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS && !ch; i++)
            ch = s_eng_bound.rt[i] != ((i < count && surfaces) ? surfaces[i] : 0u);
        VK_FD_BUMP(ch);
    } else VK_FD_BUMP(1);
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_eng_bound.rt[i] = (i < count && surfaces) ? surfaces[i] : 0;
    s_eng_bound.nrt = count;
    s_eng_bound.depth = depth;
    vk_up_bind();   /* [up] a display buffer after its composite: its twin */
}

static void vk_eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    (void)user;
    /* The debug hook reports the last colour asked for, as Metal's does. */
    s_vk.clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) |
                      ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                      ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |
                       (u32)(rgba[2] * 255.0f + 0.5f);
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || vk_begin()) return;
    VkClearColorValue v;
    memcpy(v.float32, rgba, sizeof v.float32);
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    const int chained = s_batch.recording && !o->ms.img && vk_bb_chain_ok(o->im.img, VK_NULL_HANDLE);   /* (track C); [aa] a target with an MSAA twin keeps its barriers */
    if (!chained) {
        if (s_batch.recording) vk_barrier_all();
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    }
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    hz_stamp_after(chained, surface, 0);   /* (small spoons 8) */
    if (s_batch.recording) vk_bb_chain_add2(o->im.img, VK_NULL_HANDLE);
    if (o->ms.img) vk_ms_clear_color(o, &v);        /* [aa] and its multisampled twin */   /* its barrier + clear end the chain */
    if (!s_batch.recording) vk_submit_and_wait();   /* batched: stays in the batch */
}

static void vk_eng_clear_depth_stencil(void* user, u32 depth, u32 flags,
                                       float depth_value, u8 stencil)
{
    (void)user;
    /* [up] the game clears the scene depth right after its composite, before the next draw: the
     * composite's finish (motion vectors, FSR 2 / DLSS, the HUD's depth copy) runs first, while
     * the depth still holds the scene. Run at the next draw it read 1.0 everywhere: vectors for
     * camera turns only, so every move (walking, falling, flying) smeared. */
    if (s_up.pending && depth == s_up.cdepth) vk_up_finish_any();
    if (s_fgc.pending && depth == s_fgc.depth) vk_fgc_finish_any();   /* (fx3) frame generation's, without the split */
    vk_eng_obj* o = vk_eng_get(depth, VK_ENG_DEPTH);
    VkImageAspectFlags a = 0;
    if (flags & RSX_BE_CLEAR_DEPTH) a |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) a |= (VK_DS_ASPECT & VK_IMAGE_ASPECT_STENCIL_BIT);
    if (!o || !a || vk_begin()) return;
#ifdef RX1_DUAL
    s_dual_zw[depth & 8191u]++;   /* (gp1) the zd check's change test */
#endif
    VkClearDepthStencilValue d = { depth_value, stencil };
    VkImageSubresourceRange r = { a, 0, 1, 0, 1 };
    const int chained = s_batch.recording && !o->ms.img && vk_bb_chain_ok(o->im.img, VK_NULL_HANDLE);   /* (track C); [aa] a target with an MSAA twin keeps its barriers */
    if (!chained) {
        if (s_batch.recording) vk_barrier_all();
        vk_barrier_image(o->im.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_GENERAL);
    }
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    hz_stamp_after(chained, depth, 0);     /* (small spoons 8) */
    if (s_batch.recording) vk_bb_chain_add2(o->im.img, VK_NULL_HANDLE);
    if (o->ms.img) vk_ms_clear_depth(o, a, &d);     /* [aa] and its multisampled twin */   /* its barrier + clear end the chain */
    vk_up_clear_depth(depth, a, &d);               /* [up] and the HUD's copy of it */
    if (!s_batch.recording) vk_submit_and_wait();   /* batched: stays in the batch */
}

/* ---- PS3RECOMP_VK_RT_DUMP=<dir> [PS3RECOMP_VK_RT_DUMP_AT=<sec>] -------------
 * DIAGNOSTIC: every colour target one frame draws into, written as PPM in
 * first-draw order (rt_<order>_h<handle>_<w>x<h>.ppm, alpha as *_a.ppm) with a
 * list of draw counts (rt_list.txt) -- what a black picture is made of. The
 * frame is the first to start at least <sec> seconds (default 30) after the
 * first present; the presented surface is dumped too. */
static struct {
    int on; double at; unsigned long long t0; int phase;
    u32 rt[64], draws[64], first[64], n, seq; char dir[400];
} s_rtd = { .on = -1 };

/* Screen-sized sampled textures of the dumped frame (light buffers, AO,
 * depth-as-colour): what a composite reads, beside what the frame renders. */
static u32 s_rtd_tex[32], s_rtd_ntex;
static void vk_rtd_note_tex(const u32* tex, u32 mask)
{
    if (s_rtd.phase != 1) return;
    for (u32 u = 0; u < 16; u++) {
        if (!((mask >> u) & 1u) || !tex[u] || tex[u] >= 2048u) continue;
        const vk_eng_obj* o = &s_eobj[tex[u]];
        /* Views of surfaces and render targets, and plain 4-byte screen-sized
         * textures (light/AO buffers uploaded from guest memory); never the
         * compressed materials. */
        if (!(o->kind == VK_ENG_VIEW || o->kind == VK_ENG_COLOR ||
              (o->kind == VK_ENG_TEXTURE && o->bpp == 4 && o->w >= 640 && o->h >= 360))) continue;
        u32 k = 0;
        while (k < s_rtd_ntex && s_rtd_tex[k] != tex[u]) k++;
        if (k == s_rtd_ntex && s_rtd_ntex < 32) s_rtd_tex[s_rtd_ntex++] = tex[u];
    }
}

static void vk_rtd_note(const u32* rts, u32 n)
{
    if (s_rtd.phase != 1) return;
    for (u32 i = 0; i < n; i++) {
        u32 k = 0;
        while (k < s_rtd.n && s_rtd.rt[k] != rts[i]) k++;
        if (k == s_rtd.n) {
            if (s_rtd.n >= 64) continue;
            s_rtd.rt[k] = rts[i]; s_rtd.draws[k] = 0; s_rtd.first[k] = s_rtd.seq; s_rtd.n++;
        }
        s_rtd.draws[k]++;
    }
    s_rtd.seq++;
}

static void vk_rtd_write(u32 order, u32 h)
{
    if (!h || h >= VK_ENG_MAX_OBJ) return;
    const vk_eng_obj* o = &s_eobj[h];
    if (o->kind == VK_ENG_VIEW && o->surface && o->surface < VK_ENG_MAX_OBJ) o = &s_eobj[o->surface];
    if ((o->kind != VK_ENG_COLOR && o->kind != VK_ENG_TEXTURE) || !o->im.img || o->bpp != 4 ||
        !o->w || !o->h) return;
    vk_buffer b = {0};
    if (vk_create_host_buffer(&b, (VkDeviceSize)o->w * o->h * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        vk_destroy_buffer(&b); return;
    }
    if (vk_begin()) { vk_destroy_buffer(&b); return; }
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { o->w, o->h, 1 } };
    pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, b.buf, 1, &region);
    VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = b.buf, .offset = 0, .size = VK_WHOLE_SIZE };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &host, 0, NULL);
    if (vk_submit_and_wait()) { vk_destroy_buffer(&b); return; }
    vk_invalidate(&b);
    const u8* px = (const u8*)b.ptr;
    char path[512];
    for (int pass = 0; pass < 2; pass++) {
        snprintf(path, sizeof path, "%s/rt_%02u_h%u_%ux%u%s.ppm", s_rtd.dir, order, h, o->w, o->h,
                 pass ? "_a" : "");
        FILE* f = fopen(path, "wb");
        if (!f) continue;
        fprintf(f, "P6\n%u %u\n255\n", o->w, o->h);
        for (size_t i = 0; i < (size_t)o->w * o->h; i++) {
            const u8* q = px + i * 4;
            u8 rgb[3] = { q[0], q[1], q[2] };
            if (pass) rgb[0] = rgb[1] = rgb[2] = q[3];
            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
    }
    vk_destroy_buffer(&b);
}

/* PS3RECOMP_VK_RT_DUMP_SEQ=<n>[,<n>..]: in the dumped frame, also read the
 * targets back right after draw number n (the first-draw numbers of
 * rt_list.txt) -- what one pass itself wrote, before later draws cover it.
 * Files rt_s<n>_<k>_h<handle>_*.ppm. */
static void vk_rtd_write(u32 order, u32 h);
static void vk_rtd_after_draw(const u32* rts, u32 n)
{
    if (s_rtd.phase != 1) return;
    static int init; static u32 seqs[8]; static u32 nseq;
    if (!init) { init = 1;
        const char* e = getenv("PS3RECOMP_VK_RT_DUMP_SEQ");
        for (const char* p = e; p && *p && nseq < 8;) {
            char* q; const unsigned long v = strtoul(p, &q, 10);
            if (q == p) break;
            seqs[nseq++] = (u32)v; p = *q == ',' ? q + 1 : q;
        } }
    const u32 this_draw = s_rtd.seq - 1u;      /* vk_rtd_note already counted it */
    for (u32 i = 0; i < nseq; i++)
        if (seqs[i] == this_draw) {
            for (u32 k = 0; k < n; k++) vk_rtd_write(1000u * (this_draw + 1u) + k, rts[k]);
            VK_LOG("RT dump: targets after draw %u\n", this_draw);
        }
    /* PS3RECOMP_VK_RT_DUMP_FIRST=<handle>:<count>: the target after each of
     * the first <count> draws into it (a pass's own output, whatever its draw
     * number this run). Files rt_f<handle>_<k>_d<draw>... via order 2000000+. */
    static long fh = -2; static u32 fcount, fdone;
    if (fh == -2) { const char* e = getenv("PS3RECOMP_VK_RT_DUMP_FIRST");
                    fh = e ? strtol(e, NULL, 10) : -1;
                    const char* c = e ? strchr(e, ':') : NULL; fcount = c ? (u32)atoi(c + 1) : 3u; }
    if (fh > 0 && fdone < fcount)
        for (u32 k = 0; k < n; k++)
            if (rts[k] == (u32)fh) {
                vk_rtd_write(2000000u + fdone * 1000u + this_draw, rts[k]);
                VK_LOG("RT dump: target %ld after its draw %u (frame draw %u)\n", fh, fdone, this_draw);
                fdone++;
                break;
            }
}

/* Called at every present, before it: arms one frame, then dumps it. */
static void vk_rtd_frame(u32 presented)
{
    if (s_rtd.on < 0) {
        const char* d = getenv("PS3RECOMP_VK_RT_DUMP");
        const char* a = getenv("PS3RECOMP_VK_RT_DUMP_AT");
        s_rtd.on = (d && *d) ? 1 : 0;
        if (s_rtd.on) snprintf(s_rtd.dir, sizeof s_rtd.dir, "%s", d);
        s_rtd.at = a ? atof(a) : 30.0;
        s_rtd.t0 = SDL_GetTicks();
    }
    if (!s_rtd.on || s_rtd.phase == 2) return;
    if (s_rtd.phase == 0) {
        if ((double)(SDL_GetTicks() - s_rtd.t0) >= s_rtd.at * 1000.0) { s_rtd.phase = 1; s_rtd.n = s_rtd.seq = 0; }
        return;
    }
    s_rtd.phase = 2;
    vk_batch_flush();
    char path[512];
    snprintf(path, sizeof path, "%s/rt_list.txt", s_rtd.dir);
    FILE* f = fopen(path, "w");
    for (u32 k = 0; k < s_rtd.n; k++) {
        const vk_eng_obj* o = vk_eng_get(s_rtd.rt[k], VK_ENG_COLOR);
        if (f) fprintf(f, "%02u handle %u %ux%u draws %u first-draw %u\n", k, s_rtd.rt[k],
                       o ? o->w : 0, o ? o->h : 0, s_rtd.draws[k], s_rtd.first[k]);
        vk_rtd_write(k, s_rtd.rt[k]);
    }
    for (u32 k = 0; k < s_rtd_ntex; k++) {
        const u32 t = s_rtd_tex[k];
        const vk_eng_obj* o = &s_eobj[t];
        if (f) fprintf(f, "tex %02u handle %u kind %d %ux%u bpp %u", 40 + k, t, (int)o->kind, o->w, o->h, o->bpp);
        if (f && o->kind == VK_ENG_VIEW) fprintf(f, " (view of surface %u)", o->surface);
        if (f) fprintf(f, "\n");
        if (o->w >= 320) vk_rtd_write(40 + k, t);   /* screen-sized only: light/AO/depth buffers */
    }
    if (f) { fprintf(f, "presented handle %u, %u draws in the frame\n", presented, s_rtd.seq); fclose(f); }
    vk_rtd_write(99, presented);
    VK_LOG("RT dump: %u colour targets of one frame -> %s\n", s_rtd.n, s_rtd.dir);
}

/* The named surface becomes the frame: blit it onto the display image, then
 * the existing present does the readback, the PPM dump and the window. */
static int vk_lfx_tone(const vk_eng_obj* src);   /* [light] the Lighting page's tone pass */
/* [wide] a frame of overlay alone (s_wide.bars): black outside the display
 * image's 16:9 rectangle -- where the guest's clear showed beside the pinned
 * menu or movie. Blits of the 8x8 black image, after the write that made the
 * frame (the blit or the tone pass). */
static void vk_wide_bars(const vk_image* di, u32 w, u32 h)
{
    if (!s_wide.on || !s_wide.bars || !s_wide.black.img || !di || !di->img) return;
    u32 ox = 0u, oy = 0u;
    const int twin = s_up.on && w == s_up.w && h == s_up.h;   /* (ui1) a split session's display image: s_up's scales */
    const int axis = vk_wide_pin_rect_t(twin, s_vk.width, s_vk.height, w, h, &ox, &oy);
    const VkImageSubresourceLayers sl = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    VkImageBlit b[2];
    memset(b, 0, sizeof b);
    for (int k = 0; k < 2; k++) {
        b[k].srcSubresource = sl; b[k].dstSubresource = sl;
        b[k].srcOffsets[1].x = 1; b[k].srcOffsets[1].y = 1; b[k].srcOffsets[1].z = 1;
        b[k].dstOffsets[1].z = 1;
    }
    if (axis == 1 && ox) {                      /* left and right */
        const u32 pw = twin ? vk_up_px(s_vk.width) : vk_res_px(s_vk.width);
        if (ox + pw >= w) return;
        b[0].dstOffsets[1].x = (int32_t)ox;      b[0].dstOffsets[1].y = (int32_t)h;
        b[1].dstOffsets[0].x = (int32_t)(ox + pw);
        b[1].dstOffsets[1].x = (int32_t)w;       b[1].dstOffsets[1].y = (int32_t)h;
    } else if (axis == 2 && oy) {               /* top and bottom */
        const u32 ph = twin ? vk_up_px_x(s_vk.height) : vk_res_px_x(s_vk.height);
        if (oy + ph >= h) return;
        b[0].dstOffsets[1].x = (int32_t)w;       b[0].dstOffsets[1].y = (int32_t)oy;
        b[1].dstOffsets[0].y = (int32_t)(oy + ph);
        b[1].dstOffsets[1].x = (int32_t)w;       b[1].dstOffsets[1].y = (int32_t)h;
    } else {
        return;
    }
    vk_barrier_all();
    pvkCmdBlitImage(s_vk.cmd, s_wide.black.img, VK_IMAGE_LAYOUT_GENERAL, di->img, VK_IMAGE_LAYOUT_GENERAL,
                    2u, b, VK_FILTER_NEAREST);
}
static void vk_ms_stats(void);
static void vk_live_gate(void);   /* vk_upscale_live.inc */
static int s_fg_gate;             /* (fx3) frame generation's part of the engine's [up] gates, as last told */
static void vk_eng_present(void* user, u32 surface)
{
    (void)user;
    vk_bb_forget();   /* (track C) the present records elsewhere; start over behind it */
    if (s_fg_on_now != s_fg_gate) vk_live_gate();   /* (fx3) frame generation on / off: the composite flag and the camera */
    vk_fg_test_fs();                                /* (fx3) PS3RECOMP_FG_TEST_FS: a test's fullscreen flips */
    vk_fg_test_up();                                /* (fx3) PS3RECOMP_FG_TEST_UP: a test's upscaler changes */
    vk_rtd_frame(surface);
    vk_ms_stats();                                      /* [aa] every 10 s */
    if (s_up.on) surface = vk_up_present_surface(surface);   /* [up] the HUD twin of a split frame */
    else vk_fgc_finish_any();                           /* (fx3) frame generation's inputs, the composite the last draw */
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (o && !vk_begin()) {
        /* [res] the display image is the scaled one when on (vk_disp_img) */
        vk_image* const di = vk_disp_img();
        const u32 di_w = vk_disp_w(), di_h = vk_disp_h();
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier_image(di->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        if (vk_lfx_tone(o)) {                           /* [light] tone pass instead of the blit */
            vk_wide_bars(di, di_w, di_h);               /* [wide] an overlay-only frame */
            if (!s_batch.recording) vk_submit_and_wait();
            vk_cb_present(&s_vk, 0);
            return;
        }
        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 }, { (int32_t)o->w, (int32_t)o->h, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { 0, 0, 0 }, { (int32_t)di_w, (int32_t)di_h, 1 } },
        };
        pvkCmdBlitImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                        di->img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                        (o->w == di_w && o->h == di_h) ? VK_FILTER_NEAREST
                                                       : VK_FILTER_LINEAR);
        vk_wide_bars(di, di_w, di_h);                   /* [wide] an overlay-only frame */
        if (!s_batch.recording) vk_submit_and_wait();   /* batched: vk_cb_present submits */
    }
    vk_cb_present(&s_vk, 0);
}

static void vk_eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                            void* out, u32 out_pitch)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !out || !out_pitch || !w || !h || x + w > o->gw || y + h > o->gh) return;
    if (o->scaled) {
        /* [res] the guest asks for its own pixels: read the scaled rectangle
         * and point-sample it down -- the pixel the guest's would be (no
         * filtering: depth and packed normals must stay exact; Metal's
         * eng_readback does the same). Row r of the guest's is image row
         * floor((r + 0.5) * s), clamped to the rectangle. */
        const u32 sx0 = vk_res_obj_px_x(o, x), sy0 = vk_res_obj_px(o, y), sx1 = vk_res_obj_px_x(o, x + w), sy1 = vk_res_obj_px(o, y + h);   /* [wide] [up] */
        if (sx1 > o->w || sy1 > o->h || sx1 <= sx0 || sy1 <= sy0 || !o->bpp) return;
        const u32 bpp = o->bpp, sw = sx1 - sx0, sh = sy1 - sy0;
        const size_t stight = (size_t)sw * bpp;
        vk_buffer sst = {0};
        if (vk_create_host_buffer(&sst, (VkDeviceSize)stight * sh, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&sst); return;
        }
        if (!vk_begin()) {
            vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            VkBufferImageCopy region = {
                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .imageOffset = { (int32_t)sx0, (int32_t)sy0, 0 }, .imageExtent = { sw, sh, 1 },
            };
            pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, sst.buf, 1, &region);
            VkBufferMemoryBarrier hb = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = sst.buf, .offset = 0, .size = VK_WHOLE_SIZE,
            };
            pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                  0, 0, NULL, 1, &hb, 0, NULL);
            if (!vk_submit_and_wait()) {
                vk_invalidate(&sst);
                const u8* big = (const u8*)sst.ptr;
                for (u32 row = 0; row < h; row++) {
                    u32 r = o->scaled == 2 ? (u32)(((double)row + 0.5) * s_up.ky)                  /* [up] */
                                           : (2u * row + 1u) * s_res.q / 24u; if (r >= sh) r = sh - 1u;
                    const u8* srow = big + (size_t)r * stight;
                    u8* drow = (u8*)out + (size_t)row * out_pitch;
                    for (u32 col = 0; col < w; col++) {
                        /* [wide] floor((col + 0.5) * xn / xd): (2col+1) q / 8 at 16:9 */
                        u32 c = o->scaled == 2 ? (u32)(((double)col + 0.5) * s_up.kx)              /* [up] */
                                               : (u32)((u64)(2u * col + 1u) * s_res.xn / (2u * s_res.xd)); if (c >= sw) c = sw - 1u;
                        memcpy(drow + (size_t)col * bpp, srow + (size_t)c * bpp, bpp);
                    }
                }
            }
        }
        vk_destroy_buffer(&sst);
        return;
    }
    const size_t tight = (size_t)w * o->bpp;
    vk_buffer st = {0};
    if (vk_create_host_buffer(&st, (VkDeviceSize)tight * h, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        vk_destroy_buffer(&st); return;
    }
    if (!vk_begin()) {
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st.buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        if (!vk_submit_and_wait()) {
            vk_invalidate(&st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch, (const u8*)st.ptr + (size_t)row * tight, tight);
        }
    }
    vk_destroy_buffer(&st);
}

/* ---- E3: textures ---------------------------------------------------------
 * The engine decodes every level to host rows (rsx_texture_decode) and hands
 * them over one upload each; the crossbar is a property of the view, so it
 * becomes the image view's component mapping. Cube maps are not handled yet:
 * the pixel decompiler declares cube units as separate bindings, which the
 * shared set layout does not have, so faces == 6 reports 0 (placeholder). */
/* ---- texture memory blocks (perf, 2026-11-09) ------------------------------
 * Every texture used to get its own vkAllocateMemory: a kernel call for each of
 * the hundreds of textures a new area brings in one frame, and with the engine
 * keeping up to 4096 textures the device's allocation count would come into
 * reach (maxMemoryAllocationCount is 4096 on NVIDIA's Windows driver). A texture
 * whose image needs at most 1 MB now takes a slot in a 16 MB block: power-of-two
 * size classes from 4 KB, one class per block, so a slot's offset is a multiple
 * of its size and meets any alignment up to it (alignments are powers of two).
 * Only optimal-tiling images live in the blocks (no buffer-image granularity to
 * keep). A freed slot -- after the batches that used the image completed, as
 * before -- goes on its class's free list; blocks are kept for the session.
 * PS3RECOMP_VK_TEXSUB_MB=<n>: the blocks' total (default 1024); 0 = every
 * texture its own allocation, the old way. The idea is from
 * ThiagoFraga761/infamous2-pc's PS3RECOMP_VK_TEXSUB_MB (MIT); own code.
 * (GitHub #171, 2026-12-08: prepared ahead) Classes now go up to 8 MB (a 2048x2048 texture with its levels took its
 * own vkAllocateMemory on the draw thread), and a background thread keeps one SPARE 16 MB block ready for every
 * class in use: a class that fills its block takes the spare (no driver call in the frame) and the thread makes the
 * next one. The first texture of a memory type asks for spares of all the small classes at once. The draw thread
 * only allocates itself when no spare is there (the old way). PS3RECOMP_VK_TEXSUB_SPARE=0: no spares. */
#define VK_TS_BLOCK      (16ull << 20)
#define VK_TS_MIN_SHIFT  12u
#define VK_TS_MAX_SHIFT  23u
#define VK_TS_CLASSES    (VK_TS_MAX_SHIFT - VK_TS_MIN_SHIFT + 1u)
#define VK_TS_MAX_BLOCKS 4096u                 /* slot id = block << 12 | slot (<= 4096 slots a block) */
typedef struct { u32 cur, bump; int has; u32* fl; u32 nfl, capfl; } vk_ts_class;
static struct {
    long           cap_mb;                     /* -1 unread */
    VkDeviceMemory mem[VK_TS_MAX_BLOCKS];
    u8             btype[VK_TS_MAX_BLOCKS], bcls[VK_TS_MAX_BLOCKS];
    u32            nblocks;
    vk_ts_class    cls[32][VK_TS_CLASSES];     /* by memory type, size class */
    u32            live;
} s_ts = { .cap_mb = -1 };

/* A slot for an image with these requirements in memory type `type`: its id
 * (> 0), with the block and offset to bind; 0 = no slot (allocate on its own). */
/* ---- the spare blocks' thread (prepared ahead) ---- */
static struct {
    int            on;                         /* -1 unread, 0 off, 1 on, 2 thread failed */
    VkDeviceMemory spare[32][VK_TS_CLASSES];   /* taken with an atomic exchange */
    u8             want[32][VK_TS_CLASSES];
    u32            nspare, made, taken, missed;
    u8             seen[32];
    volatile int   quit, sig;
#ifdef _WIN32
    HANDLE         ev;
#else
    pthread_mutex_t m; pthread_cond_t cv;
#endif
} s_tsp = { .on = -1 };
#ifdef _WIN32
static DWORD WINAPI vk_tsp_main(LPVOID arg)
#else
static void* vk_tsp_main(void* arg)
#endif
{
    (void)arg;
    for (;;) {
#ifdef _WIN32
        WaitForSingleObject(s_tsp.ev, 500);
#else
        pthread_mutex_lock(&s_tsp.m);
        while (!s_tsp.sig && !s_tsp.quit) pthread_cond_wait(&s_tsp.cv, &s_tsp.m);
        s_tsp.sig = 0;
        pthread_mutex_unlock(&s_tsp.m);
#endif
        if (__atomic_load_n(&s_tsp.quit, __ATOMIC_ACQUIRE)) break;
        for (u32 t = 0; t < 32u; t++)
            for (u32 c = 0; c < VK_TS_CLASSES; c++) {
                if (!__atomic_load_n(&s_tsp.want[t][c], __ATOMIC_ACQUIRE)) continue;
                __atomic_store_n(&s_tsp.want[t][c], 0, __ATOMIC_RELEASE);
                if (__atomic_load_n(&s_tsp.spare[t][c], __ATOMIC_ACQUIRE) || __atomic_load_n(&s_tsp.quit, __ATOMIC_ACQUIRE)) continue;
                const u64 held = (u64)__atomic_load_n(&s_ts.nblocks, __ATOMIC_RELAXED) + __atomic_load_n(&s_tsp.nspare, __ATOMIC_RELAXED);
                if (s_ts.cap_mb <= 0 || held + 1u > VK_TS_MAX_BLOCKS || (held + 1u) * VK_TS_BLOCK > ((u64)s_ts.cap_mb << 20)) continue;
                VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                             .allocationSize = VK_TS_BLOCK, .memoryTypeIndex = t };
                VkDeviceMemory m = VK_NULL_HANDLE;
                if (pvkAllocateMemory(s_vk.device, &mai, NULL, &m) != VK_SUCCESS || !m) continue;
                __atomic_add_fetch(&s_tsp.nspare, 1u, __ATOMIC_RELAXED);
                __atomic_add_fetch(&s_tsp.made, 1u, __ATOMIC_RELAXED);
                __atomic_store_n(&s_tsp.spare[t][c], m, __ATOMIC_RELEASE);
            }
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}
static void vk_tsp_want(u32 type, u32 c)
{
    if (s_tsp.on != 1 || s_tsp.want[type][c] || __atomic_load_n(&s_tsp.spare[type][c], __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&s_tsp.want[type][c], 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    SetEvent(s_tsp.ev);
#else
    pthread_mutex_lock(&s_tsp.m); s_tsp.sig = 1; pthread_cond_signal(&s_tsp.cv); pthread_mutex_unlock(&s_tsp.m);
#endif
}
static void vk_tsp_start(void)
{
    const char* e = getenv("PS3RECOMP_VK_TEXSUB_SPARE");
    s_tsp.on = (e && *e == '0') ? 0 : 2;
    if (!s_tsp.on) return;
#ifdef _WIN32
    s_tsp.ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    HANDLE th = s_tsp.ev ? CreateThread(NULL, 256u << 10, vk_tsp_main, NULL, 0, NULL) : NULL;
    if (!th) return;
    SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(th);
#else
    pthread_mutex_init(&s_tsp.m, NULL);
    pthread_cond_init(&s_tsp.cv, NULL);
    pthread_t th;
    if (pthread_create(&th, NULL, vk_tsp_main, NULL) != 0) return;
    pthread_detach(th);
#endif
    s_tsp.on = 1;
}
static void vk_tsp_stop(void)
{
    if (s_tsp.on != 1) return;
    __atomic_store_n(&s_tsp.quit, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    SetEvent(s_tsp.ev);
#else
    pthread_mutex_lock(&s_tsp.m); s_tsp.quit = 1; pthread_cond_signal(&s_tsp.cv); pthread_mutex_unlock(&s_tsp.m);
#endif
    s_tsp.on = 0;
}

static u32 vk_ts_alloc(const VkMemoryRequirements* req, u32 type, VkDeviceMemory* mem, VkDeviceSize* off)
{
    if (__builtin_expect(s_ts.cap_mb < 0, 0)) {
        const char* e = getenv("PS3RECOMP_VK_TEXSUB_MB");
        s_ts.cap_mb = (e && *e) ? atol(e) : 1024;
        if (s_ts.cap_mb < 0) s_ts.cap_mb = 0;
        VK_LOG("texture memory blocks: %ld MB of 16 MB blocks (PS3RECOMP_VK_TEXSUB_MB)\n", s_ts.cap_mb);
        if (s_ts.cap_mb > 0) vk_tsp_start();
    }
    if (!s_ts.cap_mb || type >= 32u) return 0;
    if (__builtin_expect(!s_tsp.seen[type], 0)) {   /* the first texture of this type: the small classes' spares now */
        s_tsp.seen[type] = 1;
        for (u32 q = 0; q <= 8u; q++) vk_tsp_want(type, q);   /* 4 KB .. 1 MB */
    }
    const VkDeviceSize need = req->size > req->alignment ? req->size : req->alignment;
    if (!need || need > (1ull << VK_TS_MAX_SHIFT)) return 0;
    u32 c = 0;
    while ((1ull << (VK_TS_MIN_SHIFT + c)) < need) c++;
    vk_ts_class* k = &s_ts.cls[type][c];
    u32 id;
    if (k->nfl) {
        id = k->fl[--k->nfl];
    } else {
        const u32 per = (u32)(VK_TS_BLOCK >> (VK_TS_MIN_SHIFT + c));
        if (!k->has || k->bump >= per) {
            if (s_ts.nblocks >= VK_TS_MAX_BLOCKS ||
                (unsigned long long)(s_ts.nblocks + 1u) * VK_TS_BLOCK > ((unsigned long long)s_ts.cap_mb << 20))
                return 0;
            VkDeviceMemory m = s_tsp.on == 1 ? __atomic_exchange_n(&s_tsp.spare[type][c], (VkDeviceMemory)VK_NULL_HANDLE, __ATOMIC_ACQ_REL)
                                             : VK_NULL_HANDLE;
            if (m) { __atomic_sub_fetch(&s_tsp.nspare, 1u, __ATOMIC_RELAXED); s_tsp.taken++; }
            else if (s_tsp.on == 1) s_tsp.missed++;
            VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                         .allocationSize = VK_TS_BLOCK, .memoryTypeIndex = type };
            if (!m) s_alloc_n++;
            if (!m && pvkAllocateMemory(s_vk.device, &mai, NULL, &m) != VK_SUCCESS) {
                static int said; if (!said++) VK_LOG("texture memory blocks: a 16 MB block was refused; textures allocate on their own\n");
                s_ts.cap_mb = 0;
                return 0;
            }
            s_ts.mem[s_ts.nblocks] = m;
            s_ts.btype[s_ts.nblocks] = (u8)type;
            s_ts.bcls[s_ts.nblocks] = (u8)c;
            k->cur = s_ts.nblocks++;
            k->bump = 0; k->has = 1;
            vk_tsp_want(type, c);                 /* the next block of this class, made before it is needed */
        }
        id = (k->cur << 12) | k->bump++;
    }
    *mem = s_ts.mem[id >> 12];
    *off = (VkDeviceSize)(id & 0xFFFu) << (VK_TS_MIN_SHIFT + c);
    s_ts.live++;
    return id + 1u;
}
static void vk_ts_free(u32 sub)
{
    const u32 id = sub - 1u, b = id >> 12;
    if (b >= s_ts.nblocks) return;
    vk_ts_class* k = &s_ts.cls[s_ts.btype[b]][s_ts.bcls[b]];
    if (k->nfl == k->capfl) {
        const u32 nc = k->capfl ? k->capfl * 2u : 256u;
        u32* n = (u32*)realloc(k->fl, nc * sizeof *n);
        if (!n) return;                        /* the slot is lost, nothing worse */
        k->fl = n; k->capfl = nc;
    }
    k->fl[k->nfl++] = id;
    s_ts.live--;
}

static u32 vk_eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                 u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    const int bc = (fmt == RSX_BE_FMT_BC1 || fmt == RSX_BE_FMT_BC2 || fmt == RSX_BE_FMT_BC3);
    if (vf == VK_FORMAT_UNDEFINED || !w || !h || w > 4096u || h > 4096u || (bc && !s_vk.bc_ok))
        return 0;
    /* A cube: six square layers, one per face (+X -X +Y -Y +Z -Z, the RSX's
     * order and Vulkan's), sampled through a CUBE view. Without them, units a
     * program declares TextureCube had nothing to read -- inFAMOUS 2's
     * deferred composite looks its ambient and reflection up in cubes, and a
     * missing one turned the whole lit world black (NaN -> 0). */
    if (faces != 1 && (faces != 6 || w != h)) {
        static int warned_faces;
        if (!warned_faces) { VK_LOG("engine: %u-face %ux%u texture not supported\n", faces, w, h); warned_faces = 1; }
        return 0;
    }
    if (!mips) mips = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_texpool_take(&o->im, vf, w, h, mips, faces | 0x100u)) {   /* (#171) a released one of this shape */
        if (o->im.tremap != remap || o->im.trfmt != rsx_fmt) {         /* another swizzle: a new view only */
            pvkDestroyImageView(s_vk.device, o->im.view, NULL);
            o->im.view = VK_NULL_HANDLE; o->im.r5ser = 0;               /* (the kept descriptor sets named the old) */
            s_texpool_review++;
            if (vk_eng_make_view(o->im.img, vf, mips, faces, vk_remap(remap, rsx_fmt), &o->im.view)) goto fail;
            o->im.tremap = remap; o->im.trfmt = rsx_fmt;
        }
        goto ready;
    }
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .flags = faces == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
        .format = vf, .extent = { w, h, 1 }, .mipLevels = mips, .arrayLayers = faces,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    VkDeviceSize moff = 0;
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    o->im.sub = vk_ts_alloc(&req, type, &o->im.mem, &moff);
    if (!o->im.sub) {
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .allocationSize = req.size, .memoryTypeIndex = type };
        s_alloc_n++;
        if (pvkAllocateMemory(s_vk.device, &mai, NULL, &o->im.mem) != VK_SUCCESS) goto fail;
    }
    if (pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, moff) != VK_SUCCESS ||
        vk_eng_make_view(o->im.img, vf, mips, faces, vk_remap(remap, rsx_fmt), &o->im.view))
        goto fail;
    o->im.tkey = faces | 0x100u; o->im.fmt = vf; o->im.w = w; o->im.h = h; o->im.levels = mips;   /* (#171) pool key */
    o->im.tremap = remap; o->im.trfmt = rsx_fmt; o->im.tkb = (u32)((req.size + 1023u) >> 10);
    if (o->im.sub) o->im.tkb = (u32)((u64)1 << (VK_TS_MIN_SHIFT + s_ts.bcls[(o->im.sub - 1u) >> 12] - 10u));
ready:
    o->kind = VK_ENG_TEXTURE; o->fmt = vf; o->w = w; o->h = h; o->faces = faces;
    o->gw = w; o->gh = h; o->scaled = 0;                 /* [res] guest textures keep their size */
    o->bpp = bc ? 0 : bpp; o->block = bc ? bpp : 0;
    /* UNDEFINED -> GENERAL for every level before the uploads arrive
     * (batched: the transition joins the batch, ahead of those uploads). */
    if (vk_begin()) goto fail;
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    if (!s_batch.recording && vk_submit_and_wait()) goto fail;
    return hd;
fail:
    vk_destroy_image(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static void vk_eng_texture_upload(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h,
                                  const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || !src || !row_bytes || !rows || face >= (o->faces ? o->faces : 1u)) return;
    /* A BC row is a row of 4x4 blocks; the engine's `rows` already counts them. */
    const size_t tight = o->block ? (size_t)((w + 3u) / 4u) * o->block : (size_t)w * o->bpp;
    vk_eng_upload_rows(o->im.img, face, mip, w, h, tight, rows, src, row_bytes, 0);   /* face = layer */
}

/* 3D textures (SET_TEXTURE_FORMAT dimension 3, CONTROL3 depth): one 3D image
 * of `depth` slices per level, uploaded a slice at a time, sampled through a
 * 3D view (the pixel decompiler declares those units Texture3D, one binding
 * each). Without these hooks a volume was its first slice sampled in 2D: for
 * inFAMOUS 2's occlusion volumes (an 8x8x8 cone LUT) that darkened whole boxes
 * round props, as it did on Metal before its own 3D textures. */
static u32 vk_eng_texture_create_3d(void* user, rsx_be_format fmt, u32 w, u32 h,
                                    u32 depth, u32 mips, u32 remap, u32 rsx_fmt)
{
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    const int bc = (fmt == RSX_BE_FMT_BC1 || fmt == RSX_BE_FMT_BC2 || fmt == RSX_BE_FMT_BC3);
    if (vf == VK_FORMAT_UNDEFINED || bc || !w || !h || !depth || w > 2048u || h > 2048u || depth > 2048u)
        return 0;
    if (!mips) mips = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D,
        .format = vf, .extent = { w, h, depth }, .mipLevels = mips, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    if (pvkAllocateMemory(s_vk.device, &mai, NULL, &o->im.mem) != VK_SUCCESS ||
        pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, 0) != VK_SUCCESS) goto fail;
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = o->im.img,
        .viewType = VK_IMAGE_VIEW_TYPE_3D, .format = vf, .components = vk_remap(remap, rsx_fmt),
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, 1 } };
    if (pvkCreateImageView(s_vk.device, &vci, NULL, &o->im.view) != VK_SUCCESS) goto fail;
    o->kind = VK_ENG_TEXTURE; o->fmt = vf; o->w = w; o->h = h; o->faces = 1; o->depth = depth;
    o->gw = w; o->gh = h; o->scaled = 0;                 /* [res] */
    o->bpp = bpp; o->block = 0;
    if (vk_begin()) goto fail;
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    if (!s_batch.recording && vk_submit_and_wait()) goto fail;
    { static int said; if (!said++) VK_LOG("engine: 3D textures in use (first %ux%ux%u, %u level(s))\n", w, h, depth, mips); }
    return hd;
fail:
    vk_destroy_image(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static void vk_eng_texture_upload_3d(void* user, u32 texture, u32 z, u32 mip, u32 w, u32 h,
                                     const void* src, u32 row_bytes)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || o->depth < 2 || !src || !row_bytes) return;
    vk_eng_upload_rows(o->im.img, 0, mip, w, h, (size_t)w * o->bpp, h, src, row_bytes, z);
}

/* A colour target sampled with a unit's crossbar: an extra view of the same
 * image, cached by (surface, crossbar, format) and released with the target. */
static u32 vk_eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t) return 0;
    /* (rsx3) a direct-mapped memo in front of the scan over every object (~1% of
     * the RSX thread in the city): checked against the object, so a released or
     * reused slot just falls through to the scan */
    static u32 memo[256];
    const u32 ms = (surface * 0x9E3779B1u ^ remap * 0x85EBCA77u ^ rsx_format) >> 24;
    { const u32 i = memo[ms];
      if (i && i < VK_ENG_MAX_OBJ && s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == surface &&
          s_eobj[i].remap == remap && s_eobj[i].rsx_fmt == rsx_format)
          return i; }
    if (vk_vlist_on()) {   /* (budget) PS3RECOMP_VK_VIEW_LIST: only the surface's own views */
        for (u32 i = 1, left = s_vcount[surface]; i < VK_ENG_MAX_OBJ && left; i++)
            if (s_vsurf[i] == surface) {
                left--;
                if (s_eobj[i].remap == remap && s_eobj[i].rsx_fmt == rsx_format) { memo[ms] = i; return i; }
            }
    } else
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == surface &&
            s_eobj[i].remap == remap && s_eobj[i].rsx_fmt == rsx_format)
            { memo[ms] = i; return i; }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    memo[ms] = hd;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_eng_make_view(t->im.img, t->fmt, 1, 1, vk_remap(remap, rsx_format), &o->im.view)) {
        memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_VIEW; o->fmt = t->fmt; o->w = t->w; o->h = t->h;
    o->gw = t->gw; o->gh = t->gh; o->scaled = t->scaled;   /* [res] a view of the same image */
    o->surface = surface; o->remap = remap; o->rsx_fmt = rsx_format;
    if (surface < VK_ENG_MAX_OBJ) { s_vsurf[hd] = surface; s_vcount[surface]++; }   /* (budget) PS3RECOMP_VK_VIEW_LIST */
    return hd;
}
/* ---- E4: depth snapshots --------------------------------------------------
 * A depth target read as a texture, which the engine asks for only after a
 * depth-writing draw. Metal resolves it with a fullscreen pass into R32Float;
 * Vulkan can do it with two copies on the GPU, since a D32_SFLOAT depth
 * aspect copies out as 32-bit floats: depth -> buffer -> an R32_SFLOAT
 * texture. Other depth formats would need a conversion pass: they report 0.
 *
 * Every request makes a NEW texture, as Metal's does, and the engine owns it:
 * each caller (eng_zdepth_snapshot, the crop, the GPU light path's depth
 * input) releases the copy it held once a newer one arrives, and the light
 * path does so without comparing handles. One texture per depth target,
 * refilled in place, was released by that very call and the light pass then
 * read a freed (or reused) slot; it also let a later refill overwrite the
 * depth the light pass was handed, which on Metal stays as it was at the
 * blit. */

/* Copy the top-left w x h of depth target `z` into the R32_SFLOAT image `dst`
 * (which is in `dst_layout`, UNDEFINED for a fresh one) and wait. */
static int vk_eng_copy_depth(const vk_eng_obj* z, VkImage dst, VkImageLayout dst_layout, u32 w, u32 h)
{
    if (vk_batch_on()) {
        /* Batched: the depth -> buffer -> colour bounce goes through the
         * GPU-local bounce arena and stays in the batch (GPU-only, nothing to
         * wait for). It went through the host-visible staging arena: two PCIe
         * crossings, ~1.2 ms of every depth decode on an RTX 2070 Super. */
        const VkDeviceSize bytes = (VkDeviceSize)w * h * 4u;
        const int64_t so = vk_batch_gstage(bytes);
        if (so < 0 || vk_begin()) return -1;
        vk_barrier_all();
        vk_barrier_image(z->im.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_GENERAL);
        if (s_loop.on) vk_loop_barrier(z->im.img);   /* #27 */
        vk_barrier_image(dst, VK_IMAGE_ASPECT_COLOR_BIT, dst_layout);
        VkBufferImageCopy out = { .bufferOffset = (VkDeviceSize)so,
                                  .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                                  .imageExtent = { w, h, 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, s_batch.garena.buf, 1, &out);
        VkBufferMemoryBarrier bb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = s_batch.garena.buf, .offset = (VkDeviceSize)so, .size = bytes };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 1, &bb, 0, NULL);
        VkBufferImageCopy in = { .bufferOffset = (VkDeviceSize)so,
                                 .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { w, h, 1 } };
        pvkCmdCopyBufferToImage(s_vk.cmd, s_batch.garena.buf, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
        return 0;
    }
    vk_buffer st = {0};
    if (vk_create_host_buffer(&st, (VkDeviceSize)w * h * 4u,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        vk_destroy_buffer(&st); return -1;
    }
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(z->im.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_GENERAL);
        if (s_loop.on) vk_loop_barrier(z->im.img);   /* #27 */
        vk_barrier_image(dst, VK_IMAGE_ASPECT_COLOR_BIT, dst_layout);
        VkBufferImageCopy out = { .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                                  .imageExtent = { w, h, 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &out);
        VkBufferMemoryBarrier bb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st.buf, .offset = 0, .size = VK_WHOLE_SIZE };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 1, &bb, 0, NULL);
        VkBufferImageCopy in = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { w, h, 1 } };
        pvkCmdCopyBufferToImage(s_vk.cmd, st.buf, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
        rc = vk_submit_and_wait();
    }
    vk_destroy_buffer(&st);
    return rc;
}

/* Copy the top-left w x h of depth target `z`'s STENCIL aspect (one byte a
 * texel) into the R8 image `dst` (in `dst_layout`). Batched: through the
 * staging arena, in the batch; unbatched: a host buffer, waited on. */
static int vk_eng_copy_stencil(const vk_eng_obj* z, VkImage dst, VkImageLayout dst_layout, u32 w, u32 h)
{
    if (!(VK_DS_ASPECT & VK_IMAGE_ASPECT_STENCIL_BIT)) return -1;
    const VkDeviceSize bytes = ((VkDeviceSize)w * h + 3u) & ~(VkDeviceSize)3u;
    vk_buffer st = {0};
    VkBuffer buf; VkDeviceSize off = 0;
    const int batched = vk_batch_on();
    if (batched) {
        const int64_t so = vk_batch_gstage(bytes);   /* GPU-local: see vk_eng_copy_depth */
        if (so < 0) return -1;
        buf = s_batch.garena.buf; off = (VkDeviceSize)so;
    } else {
        if (vk_create_host_buffer(&st, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&st); return -1;
        }
        buf = st.buf;
    }
    if (vk_begin()) { vk_destroy_buffer(&st); return -1; }
    if (batched) vk_barrier_all();
    vk_barrier_image(z->im.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_GENERAL);
    if (s_loop.on) vk_loop_barrier(z->im.img);   /* #27 */
    vk_barrier_image(dst, VK_IMAGE_ASPECT_COLOR_BIT, dst_layout);
    VkBufferImageCopy out = { .bufferOffset = off,
                              .imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 },
                              .imageExtent = { w, h, 1 } };
    pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &out);
    VkBufferMemoryBarrier bb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buf, .offset = off, .size = bytes };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 1, &bb, 0, NULL);
    VkBufferImageCopy in = { .bufferOffset = off,
                             .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { w, h, 1 } };
    pvkCmdCopyBufferToImage(s_vk.cmd, buf, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
    int rc = 0;
    if (!batched) rc = vk_submit_and_wait();
    vk_destroy_buffer(&st);
    return rc;
}

/* [res] PS3RECOMP_VK_ZDIRECT: the snapshot as a pass (defined with the E5 passes) */
static u32 vk_eng_depth_snapshot_pass(void* user, const vk_eng_obj* z, u32 gw, u32 gh, u32 w, u32 h);
static int vk_eng_depth_copyable(void)
{
    if (s_vk.depth_format == VK_FORMAT_D32_SFLOAT ||
        s_vk.depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT) return 1;
    static int warned_fmt;
    if (!warned_fmt) { VK_LOG("engine: depth snapshots need D32_SFLOAT, this device uses %d\n",
                              (int)s_vk.depth_format); warned_fmt = 1; }
    return 0;
}

static u32 vk_eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || !vk_eng_depth_copyable()) return 0;
    if (w > z->gw) w = z->gw;                       /* [res] guest pixels, then the image's */
    if (h > z->gh) h = z->gh;
    if (!w || !h) return 0;
    const u32 gw = w, gh = h;
    w = vk_res_obj_px_x(z, gw); h = vk_res_obj_px(z, gh);   /* [wide] x apart */
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    /* [res] PS3RECOMP_VK_ZDIRECT: one pass reading the depth view instead
     * of the buffer round trip (0 when it cannot run: the copy below) */
    if (s_ropt.zdirect && z->zv.view && !s_loop.on) {   /* #27: LOOP_COPY takes the copy */
        const u32 ps = vk_eng_depth_snapshot_pass(user, z, gw, gh, w, h);
        if (ps) return ps;
    }

    const u32 snap = vk_eng_alloc();
    if (!snap) return 0;
    vk_eng_obj* t = &s_eobj[snap];
    if (vk_create_image(&t->im, VK_FORMAT_R32_SFLOAT, w, h,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&t->im); memset(t, 0, sizeof *t); return 0;
    }
    t->kind = VK_ENG_TEXTURE; t->fmt = VK_FORMAT_R32_SFLOAT; t->bpp = 4; t->w = w; t->h = h;
    t->gw = gw; t->gh = gh; t->scaled = z->scaled;   /* [res] */
    if (vk_eng_copy_depth(z, t->im.img, VK_IMAGE_LAYOUT_UNDEFINED, w, h)) {
        vk_eng_release(user, snap); return 0;
    }
    if (s_loop.on) { t->loopcp = 1; s_loop.copies++; }   /* #27 */
    return snap;
}
/* ---- E2: pipelines and draws ---------------------------------------------
 * A pipeline handle carries the two translated modules and the render state
 * the engine keyed it on. Topology is not part of that key (Metal sets it on
 * the encoder), but Vulkan 1.0 bakes it into the pipeline, so each handle
 * builds its VkPipeline per topology on first use.
 *
 * Bindings are the translator's contract (rsx_shader_spirv.h), and the set
 * layout, pipeline layout, descriptor set and constant UBO are the ones the
 * vtable guest path already creates. Vertex inputs are the engine's compact
 * layout: slot n is a float4 at n*16, at location n, as Metal reads it.
 * Known gaps, stated rather than guessed: vertex-texture units (their
 * samplers s0..s3 would alias the pixel samplers' binding), FP16 and other
 * non-RGBA8 colour targets, depth-only passes, and stencil (the depth format
 * has no stencil aspect yet, so the test is inert). */
/* As many as the engine keeps (ENG_MAX_PIPELINES): it never releases a
 * pipeline in play, and inFAMOUS 2 has used 512 by the time its first level
 * loads -- at 512 every later pipeline failed silently and the level's
 * draws were dropped ("pipeline"), leaving a black world. */
#define VK_ENG_MAX_PIPE   32768   /* (rsx5) was 8192, as the engine's table */
#define VK_ENG_TOPOLOGIES 5
#define VK_ENG_FB_CACHE   256   /* (rsx5) was 64: when full every framebuffer is dropped (the open pass ends) */

typedef struct vk_eng_pipe {
    int                 used;
    VkShaderModule      vs, fs;
    rsx_be_render_state rs;
    u32                 nslots, stride, rt_count;
    /* (edge2) PS3RECOMP_EDGE_GPU: the slots vertex binding 1 feeds (bit per slot; stride holds the rest,
     * VK_EG_STRIDE0) */
    u32                 b1slots;
    /* By topology, then depth clamp (bit 0) and depth bias (bit 1): both
     * are pipeline state in Vulkan, encoder state in the engine; bit 2 [aa]:
     * the MSAA pass's (s_ms.n samples, its render pass). */
    VkPipeline          variant[VK_ENG_TOPOLOGIES][8];
    /* Units the fragment program declares TextureCube / Texture3D: a sampled
     * image's view type has to match the declaration, bound or not. */
    u32                 cube_mask, vol_mask;
    /* FUNC_ADD_SIGNED emulation (vk_eng_sblend_hlsl): lanes that blend signed
     * (bit 0 RGB, bit 1 A), the fragment module of the negative half and its
     * pipelines (REVERSE_SUBTRACT, drawn after the positive half). */
    u32                 sblend;
    VkShaderModule      fs_neg;
    VkPipeline          variant_neg[VK_ENG_TOPOLOGIES][8];
    /* (pcr) PS3_PC_RENDER bit 32: the same pipelines with dynamic vertex input (draw_raw: the guest's own vertex
     * elements, converted by the vertex fetch) */
    VkPipeline          variant_raw[VK_ENG_TOPOLOGIES][8];
    /* [res] units that read their own target at their own pixel (the engine's
     * framebuffer fetch, vk_res_fbf_rewrite): unit u reads a copy of colour
     * attachment fbf_att[u], taken at the draw. res_wpos: the program reads
     * WPOS (divided by the scale: wrong in an unscaled target). */
    u32                 fbf_mask;
    u8                  fbf_att[16];
    u8                  res_wpos;
    /* [res] PS3RECOMP_VK_FBF=input: the program reads its targets as input
     * attachments (set 1) instead of copies (fbf_mask is then 0) */
    u8                  fbf_in;
    /* (m4) PS3_PC_GPUSKIN: the vertex program is a skinning twin (rsx_vp_apply_skin): set 1 = s_skb's buffers */
    u8                  skin;
    /* (drawmerge) PS3_PC_DMERGE (vk_dmerge.inc): the vertex program's text (kept only with the switch on), its
     * twin's module (constants by instance), the twin pipelines; dm_state -1: no twin for this pipeline */
    char*               dm_text;
    VkShaderModule      dm_vs;
    VkPipeline          variant_dm[VK_ENG_TOPOLOGIES][8];
    s8                  dm_state;
    u8                  dm_fail[VK_ENG_TOPOLOGIES];
    /* (stutter) vk_pipe_async.inc. key[]: the shader cache's keys of vs, fs and
     * fs_neg (bit i of key_ok: key[i] is one), what a recorded recipe names.
     * pa_xl: translations a pipeline worker still owes (bit i: key[i]'s stage,
     * its text in pa_text[i]); pa_fail: one failed. pa_job: 0 none, 1 queued,
     * 2 on a worker, 3 run by the backend's own thread. pa_want / pa_done: the
     * variants asked of the job and those it has tried (bit vk_pa_bit()).
     * pa_prev / pa_next: the queue (slot + 1). All under s_pa's lock but the
     * module and variant handles, which are stored with release. */
    u8                  key_ok;
    vk_sc_key           key[3];
    volatile u32        pa_xl, pa_fail, pa_job;
    char*               pa_text[3];
    volatile u64        pa_want, pa_done;
    volatile u64        pa_want2, pa_done2;   /* [aa] the same for the MSAA variants (vk_idx 4..7) */
    volatile u64        pa_want3, pa_done3;   /* (#171) the draw_raw twins (variant_raw), bit topo * 8 + vk_idx: workers only */
    u32                 pa_prev, pa_next;
    u64                 gvp, gfp;             /* (shader064) the guest VP hash / FP structural hash (recipes) */
    u8                  w32;     /* (gp2) PS3RECOMP_VK_PS_WAVE32: the fragment program is marked (32-wide waves) */
} vk_eng_pipe;
/* (edge2) PS3RECOMP_EDGE_GPU: a pipeline with vertex binding 1 (the Edge arena) has its whole vertex input in
 * its stride (the engine's eng_edge_detect makes it, rsx_vertex_layout_plan.b1mask): binding 0's stride in bits
 * 0..8, the slots from binding 1 in bits 9..24, the arena's format in bit 25 (1: three float4 slots a vertex, 0:
 * one), and each binding-1 slot's place in an arena vertex, two bits each in ascending slot order, from bit 26.
 * So a recorded recipe (vk_pipe_async.inc) rebuilds it without a field of its own. A plain stride is < 512. */
#define VK_EG_STRIDE0(st)  ((st) & 0x1FFu)
#define VK_EG_B1SLOTS(st)  (((st) >> 9) & 0xFFFFu)
static __attribute__((noinline)) void vk_eg_pipe_layout(vk_eng_pipe* P, const rsx_vertex_layout_plan* layout)
{
    (void)layout;
    P->b1slots = VK_EG_B1SLOTS(P->stride);
}

/* Bit u set for each "<kind> rsx_tex<u>" declaration in the program text. */
static u32 vk_eng_decl_mask(const char* hlsl, const char* kind)
{
    u32 m = 0;
    const size_t kl = strlen(kind);
    for (const char* p = hlsl; p && (p = strstr(p, kind)); p += kl) {
        const char* q = p + kl;
        while (*q == ' ') q++;
        if (strncmp(q, "rsx_tex", 7)) continue;
        const unsigned u = (unsigned)strtoul(q + 7, NULL, 10);
        if (u < 32) m |= 1u << u;
    }
    return m;
}

static vk_eng_pipe s_epipe[VK_ENG_MAX_PIPE];
static int vk_dmg_on(void);                      /* (drawmerge) vk_dmerge.inc */
static void vk_dmg_release(vk_eng_pipe* P);
static void vk_dmg_frame(void);
static VkPipelineLayout vk_dmg_layout(void);
#include "vk_wave32.inc"   /* (gp2) PS3RECOMP_VK_PS_WAVE32: the guest programs' fragment shaders as 32-wide waves */
/* (stutter) vk_pipe_async.inc, included after vk_eng_variant_ex */
static int  vk_pa_xlate_on(void);
static void vk_pa_queue(vk_eng_pipe* P);
static void vk_pa_forget(vk_eng_pipe* P);

static struct {
    VkRenderPass rp[RSX_BE_MAX_COLOR_TARGETS + 1];      /* by colour count */
    struct { u32 key[RSX_BE_MAX_COLOR_TARGETS + 1]; VkFramebuffer fb; } fb[VK_ENG_FB_CACHE];
    u32          fb_count;
    vk_image     scratch_depth;                          /* when no zeta is bound */
    u32          scratch_w, scratch_h;
    u32          pipeline;
    u32          vs_bytes, ps_bytes;
    /* bind_vs_constants_range, batched: the rows the program reads (pointer
     * into the engine's constant file, valid until the draw), and the tail */
    int          vs_ranged;
    const u8*    vs_rows;
    u32          vs_first, vs_count, vs_tail_off, vs_tail_bytes;
    u8           vs_tail[64];
    /* (rsx-vtx) PS3RECOMP_VK_CONST_REUSE: the rows' generation (vs_constants_gen,
     * valid while vs_gen_ok) and the version of the PS bytes in the shadow */
    u32          vs_gen, vs_gen_ok, ps_ver;
    u32          tex[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samp[RSX_BE_MAX_TEXTURES];
    u32          tex_mask;
    float        vp[4];
    u32          sc[4];
    int          have_vp, have_sc;
    u32          stencil_ref;
    int          depth_clamp;                          /* set_depth_clamp */
    float        bias_const, bias_slope;               /* set_depth_bias  */
    vk_buffer    indices;
    u32          warned;
} s_e2;
static inline u32 hz_surf(u32 t) { if (!t || t >= VK_ENG_MAX_OBJ) return 0; return s_eobj[t].kind == VK_ENG_VIEW ? s_eobj[t].surface : t; }
static inline void vk_hz_stamp_samples(void)
{
    for (u32 m = s_e2.tex_mask, u; m; m &= m - 1u) {
        u = (u32)__builtin_ctz(m);
        if (u >= RSX_MAX_TEXTURES) break;
        const u32 t = hz_surf(s_e2.tex[u]);
        if (t && t < VK_HZ_N) s_hz_rs[t] = s_hz_ep;
    }
}

#define VK_ENG_SAMP_CACHE 1024  /* [postfx] room for samplers of a live anisotropy change; (rsx5) was 256 */
static struct { u64 key; VkSampler s; } s_esamp[VK_ENG_SAMP_CACHE];
static u32 s_esamp_count;

static void vk_eng_drop_framebuffers(void)
{
    /* Recorded draws may use any of them: retire them with the batch. The
     * open pass is one of them, so it ends here (the next draw opens anew). */
    s_fdt.valid = 0;   /* (fastdraw) the token's framebuffer goes too */
    if (s_e2.fb_count && s_batch.recording) vk_batch_end_pass();
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (s_e2.fb[i].fb) vk_batch_retire_fb(s_e2.fb[i].fb);
    s_e2.fb_count = 0;
    vk_ms_drop_framebuffers();   /* [aa] the MSAA passes' too */
}

/* The render pass for `n` RGBA8 colour attachments plus depth, LOAD/STORE in
 * GENERAL like the vtable path's: clears are separate operations. */
static VkRenderPass vk_eng_render_pass(u32 n)
{
    if (n < 1 || n > RSX_BE_MAX_COLOR_TARGETS) return VK_NULL_HANDLE;
    if (s_e2.rp[n]) return s_e2.rp[n];
    if (s_ms.n > 1u) (void)vk_ms_render_pass(n);   /* [aa] its MSAA twin beside it: the pipeline workers read both */
    VkAttachmentDescription att[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkAttachmentReference   cref[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i <= n; i++) {
        att[i] = (VkAttachmentDescription){
            .format = (i < n) ? VK_FORMAT_R8G8B8A8_UNORM : s_vk.depth_format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = (i < n) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = (i < n) ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
        if (i < n) cref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkAttachmentReference dref = { n, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = n, .pColorAttachments = cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = n + 1, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    /* [res] PS3RECOMP_VK_FBF=input: the colour attachments are also input
     * attachments 0..n-1 (GENERAL, as everything here), and the subpass
     * depends on itself by region -- what lets a draw read, after a barrier,
     * what the draws before it wrote at its pixel (vk_eng_draw_ex_body). Every
     * engine pass has it, so every engine pipeline is compatible with it. */
    VkAttachmentReference iref[RSX_BE_MAX_COLOR_TARGETS];
    const VkSubpassDependency self = {
        .srcSubpass = 0, .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
        .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT };
    if (s_ropt.fbf_in) {
        for (u32 i = 0; i < n; i++) iref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_GENERAL };
        sub.inputAttachmentCount = n; sub.pInputAttachments = iref;
        rci.dependencyCount = 1; rci.pDependencies = &self;
    }
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_e2.rp[n]) != VK_SUCCESS)
        s_e2.rp[n] = VK_NULL_HANDLE;
    return s_e2.rp[n];
}

/* Tables carried from the Metal backend, itself copied from the D3D12 live
 * draw engine a title has shipped on. */
static VkBlendFactor vk_gcm_blend_factor(u32 f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp vk_gcm_blend_op(u32 e)
{
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8006: return VK_BLEND_OP_ADD;                  /* FUNC_ADD */
    default: {
        static u32 seen[8]; static u32 ns;
        u32 k = 0; while (k < ns && seen[k] != e) k++;
        if (k == ns && ns < 8) { seen[ns++] = e;
            VK_LOG("blend equation 0x%04X not mapped: drawn as FUNC_ADD\n", e); }
        return VK_BLEND_OP_ADD; }
    }
}
static VkCompareOp vk_gcm_compare(u32 f)
{
    return (f >= 0x0200u && f <= 0x0206u) ? (VkCompareOp)(f - 0x0200u) : VK_COMPARE_OP_ALWAYS;
}
static VkStencilOp vk_gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;               /* GL_KEEP 0x1E00 */
    }
}
#ifdef RX1_DUAL
/* (gp1) the zd check: can a pipeline of this state change the depth or stencil values of its depth target? Depth: the test on, writes
 * on, a compare other than NEVER (writes nothing) or EQUAL (writes the value already there); stencil: the test on, a write
 * mask, and an op of either face (as the pipeline builds them: vk_gcm_stencil_face) that is not KEEP. */
static int vk_rs_writes_ds(const rsx_be_render_state* rs)
{
    const VkCompareOp zc = vk_gcm_compare(rs->depth_func);
    if (rs->depth_test && rs->depth_write && zc != VK_COMPARE_OP_NEVER && zc != VK_COMPARE_OP_EQUAL) return 1;
    if (!rs->stencil_enable || !(rs->s_write_mask & 0xFFu)) return 0;
    if (vk_gcm_stencil_op(rs->s_fail) != VK_STENCIL_OP_KEEP || vk_gcm_stencil_op(rs->s_zfail) != VK_STENCIL_OP_KEEP ||
        vk_gcm_stencil_op(rs->s_zpass) != VK_STENCIL_OP_KEEP) return 1;
    return rs->stencil_two_sided && (vk_gcm_stencil_op(rs->bs_fail) != VK_STENCIL_OP_KEEP ||
                                     vk_gcm_stencil_op(rs->bs_zfail) != VK_STENCIL_OP_KEEP ||
                                     vk_gcm_stencil_op(rs->bs_zpass) != VK_STENCIL_OP_KEEP);
}
#endif
static VkStencilOpState vk_gcm_stencil_face(u32 func, u32 fail, u32 zfail, u32 zpass,
                                            u32 cmp_mask, u32 write_mask)
{
    VkStencilOpState s = { .failOp = vk_gcm_stencil_op(fail), .passOp = vk_gcm_stencil_op(zpass),
                           .depthFailOp = vk_gcm_stencil_op(zfail),
                           .compareOp = vk_gcm_compare(func),
                           .compareMask = cmp_mask & 0xFFu, .writeMask = write_mask & 0xFFu,
                           .reference = 0 };                /* dynamic */
    return s;
}

/* (stutter) key / key_ok |= bit: the shader cache's key of the text (what a
 * recorded recipe names). defer != NULL (PS3RECOMP_VK_PIPE_ASYNC): only a
 * cache hit becomes a module here; on a miss it returns 0 with *out still NULL
 * and *defer = the text glslang must see (malloc'd), which a pipeline worker
 * translates (vk_pa_run) -- the trace's a = 2. */
static char* vk_pa_strdup(const char* s);
static int vk_eng_translate(const char* hlsl, int stage, VkShaderModule* out,
                            vk_sc_key* key, u8* key_ok, u8 bit, char** defer)
{
    const uint64_t ft0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    u32 words = 0;
    int disk = 0, rc = -1, keyed = 0, ok;
    char* un = vk_hlsl_unarray(hlsl);
    const char* text = un ? un : hlsl;
    vk_sc_key k;
    if (defer) {
        *defer = NULL;
        const int pr = vk_sc_probe(text, stage, s_g.spv, VK_SPV_WORDS, &words, &k);
        if (pr >= 0) { *key = k; *key_ok |= bit; }
        if (pr == 1) {
            disk = 1;
            ok = words != 0;
        } else if ((*defer = un ? un : vk_pa_strdup(text)) != NULL) {
            if (ft0) ps3_ft_span(PS3_FT_COMPILE, stage == RSX_SHADER_STAGE_VERTEX ? 1u : 2u, 2u, 0u, ft0, ps3_ft_now());
            return 0;                                    /* un is the worker's now */
        } else {                                         /* no memory: translated here */
            const u64 t0 = ps3_ft_now();
            ok = rsx_hlsl_to_spirv(text, stage, s_g.spv, VK_SPV_WORDS, &words, s_g.log, sizeof s_g.log) == 0 && words;
            s_sc.spv_ns += ps3_ft_now() - t0;
            if (ok && pr == 0) vk_sc_store(k, s_g.spv, words);
        }
    } else {
        ok = vk_sc_hlsl_to_spirv_key(text, stage, s_g.spv, VK_SPV_WORDS, &words, s_g.log, sizeof s_g.log,
                                     &disk, &k, &keyed) == 0 && words;
        if (keyed) { *key = k; *key_ok |= bit; }
    }
    if (!ok) {
        VK_LOG("engine: %s translation failed: %s\n",
               stage == RSX_SHADER_STAGE_VERTEX ? "vertex" : "fragment", s_g.log);
    } else {
        VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                        .codeSize = (size_t)words * 4u, .pCode = s_g.spv };
        rc = pvkCreateShaderModule(s_vk.device, &ci, NULL, out) == VK_SUCCESS ? 0 : -1;
    }
    free(un);
    if (ft0) ps3_ft_span(PS3_FT_COMPILE, stage == RSX_SHADER_STAGE_VERTEX ? 1u : 2u,
                         rc == 0 ? 1u : 0u, disk ? 1u : 0u, ft0, ps3_ft_now());
    return rc;
}

/* NV4097_SET_BLEND_EQUATION FUNC_ADD_SIGNED (0xF006, per half: RGB [0:15],
 * A [16:31]): the destination plus the source taken as a SIGNED byte -- the
 * 8-bit value the fragment wrote, read as two's complement (128..255 are
 * -128..-1). inFAMOUS 2's heat distortion is built on it: the map is cleared to
 * 0x80 (no offset) and each distorting fragment (the Beast's FP
 * d8160c63900ef8ce, fire, explosions) writes its offset as x for x >= 0 and
 * 1 + x for x < 0, with ONE/ONE; the composite then reads the map back
 * unsigned around 0.5. Drawn as FUNC_ADD (Vulkan has no signed blend; RPCS3
 * does the same), every negative offset saturates the map at 1.0 instead --
 * half of each distortion turns into a +0.5 shift, the Beast's body tears
 * into horizontal strips. Vulkan clamps a UNORM source to [0,1] before
 * blending, so the draw is split in two: the positive half as written with
 * FUNC_ADD (dst x Fd + max(s, 0) x Fs), then the negative half again with
 * REVERSE_SUBTRACT (dst x ONE - max(-s, 0) x Fs) and only the signed lanes
 * enabled. Exact unless a lane saturates half-way; factors that read the
 * split source itself keep FUNC_ADD (vk_eng_pipeline_create says which).
 * The game sets 0xF006 for both halves (ONE/ONE; and SRC_ALPHA/ONE with
 * alpha ZERO/ONE) -- the semantics are inferred from the encoding its
 * programs write, which only adds up this way.
 * PS3RECOMP_VK_SIGNED_BLEND=1 (default): the ONE/ONE case; =2: every
 * factor combination the split can do; =0: FUNC_ADD, as before. */
static int vk_sblend_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PS3RECOMP_VK_SIGNED_BLEND"); on = e ? atoi(e) : 1; }
    return on;
}
/* The fragment program with its single-target return wrapped: neg = 0 keeps
 * the non-negative part of each signed lane, neg = 1 the magnitude of the
 * negative part. NULL when the program's return is not one this knows. */
static char* vk_eng_sblend_hlsl(const char* ps_hlsl, u32 lanes, int neg)
{
    static const char* const forms[2] = { "    return (_o == _o) ? _o : (float4)0;\n}",
                                          "    return _rsx_out;\n}" };
    const char* at = NULL; const char* form = NULL;
    for (int i = 0; i < 2 && !at; i++) { at = strstr(ps_hlsl, forms[i]); form = forms[i]; }
    const char* main_at = strstr(ps_hlsl, "float4 main(");
    if (!at || !main_at || main_at > at || strstr(ps_hlsl, "struct PSOutput")) return NULL;
    char fn[640];
    snprintf(fn, sizeof fn,
             "float4 _rsx_sblend(float4 v) {\n"
             "    float4 b = round(saturate(v) * 255.0);\n"
             "    float4 s = (b >= 128.0 ? b - 256.0 : b) / 255.0;   /* the byte, two's complement */\n"
             "    float4 r = %s;\n"
             "    return float4(%s, %s);\n"
             "}\n",
             neg ? "max(-s, (float4)0)" : "max(s, (float4)0)",
             (lanes & 1u) ? "r.xyz" : "v.xyz", (lanes & 2u) ? "r.w" : "v.w");
    const char* expr = form == forms[0] ? "(_o == _o) ? _o : (float4)0" : "_rsx_out";
    char ret[128];
    snprintf(ret, sizeof ret, "    return _rsx_sblend(%s);\n}", expr);
    const size_t n = strlen(ps_hlsl) + strlen(fn) + strlen(ret) + 1;
    char* out = (char*)malloc(n);
    if (!out) return NULL;
    size_t k = 0;
    memcpy(out + k, ps_hlsl, (size_t)(main_at - ps_hlsl)); k += (size_t)(main_at - ps_hlsl);
    memcpy(out + k, fn, strlen(fn)); k += strlen(fn);
    memcpy(out + k, main_at, (size_t)(at - main_at)); k += (size_t)(at - main_at);
    memcpy(out + k, ret, strlen(ret)); k += strlen(ret);
    strcpy(out + k, at + strlen(form));
    return out;
}

static u32 vk_eng_pipeline_create_body(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                       const rsx_be_render_state* rs, const rsx_vertex_layout_plan* layout,
                                       u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count, int defer_ok)
{
    (void)user;
    /* Same gate as Metal: no guest programs, no engine pipelines. */
    if (!s_g.on || !vs_hlsl || !ps_hlsl || !rs || !layout || !vertex_stride) return 0;
    if (rt_fmt != RSX_BE_FMT_R8G8B8A8) {
        if (!(s_e2.warned & 1u)) { VK_LOG("engine: colour format %d not supported yet\n", (int)rt_fmt); s_e2.warned |= 1u; }
        return 0;
    }
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    u32 slot = VK_ENG_MAX_PIPE;
    for (u32 i = 0; i < VK_ENG_MAX_PIPE; i++) if (!s_epipe[i].used) { slot = i; break; }
    if (slot == VK_ENG_MAX_PIPE) {
        static int said;
        if (!said++) VK_LOG("engine: all %u pipeline slots in use -- new pipelines fail, their draws are dropped\n",
                            (unsigned)VK_ENG_MAX_PIPE);
        rsx_lim_event(RSX_LIM_VK_PIPE, 0, "pipeline slots used up: the draw is dropped");
        return 0;
    }
    if (slot + 1u > g_rsx_lim[RSX_LIM_VK_PIPE].peak) { rsx_lim_cap(RSX_LIM_VK_PIPE, VK_ENG_MAX_PIPE); rsx_lim_use(RSX_LIM_VK_PIPE, slot + 1u); }
    vk_eng_pipe* P = &s_epipe[slot];
    memset(P, 0, sizeof *P);
    { extern u64 g_rsx_eng_prog_vp, g_rsx_eng_prog_fp;   /* (shader064) rsx_draw_engine.c, set before this call */
      P->gvp = g_rsx_eng_prog_vp; P->gfp = g_rsx_eng_prog_fp; }
    /* FUNC_ADD_SIGNED lanes (see vk_eng_sblend_hlsl). A lane whose source
     * factor is ZERO adds nothing and needs no split. The split changes the
     * source the factors see, so it is refused (FUNC_ADD, said a few times)
     * when a split RGB is its own factor (SRC_COLOR) or a split alpha feeds
     * any factor (SRC_ALPHA...). inFAMOUS 2 uses ONE/ONE on both halves (the
     * heat-distortion maps: checked against the game's look in the Beast
     * fight) and SRC_ALPHA/ONE with alpha ZERO/ONE (some particles: whether
     * those darken on hardware is not checked yet). PS3RECOMP_VK_SIGNED_BLEND:
     * 1 (default) = the ONE/ONE case only, 2 = every case the split can do,
     * 0 = none (FUNC_ADD everywhere, as before). */
    u32 sbl = 0;
    const int sbl_mode = vk_sblend_on();
    if (rs->blend_enable && sbl_mode) {
        int srgb = rs->eq_rgb == 0xF006u && rs->sf_rgb != 0u, sa = rs->eq_a == 0xF006u && rs->sf_a != 0u;
        if (sbl_mode == 1 && ((srgb && (rs->sf_rgb != 1u || rs->df_rgb != 1u)) ||
                              (sa && (rs->sf_a != 1u || rs->df_a != 1u)))) {
            static int said;
            if (said++ < 4) VK_LOG("engine: FUNC_ADD_SIGNED with factors 0x%X/0x%X 0x%X/0x%X: drawn as FUNC_ADD "
                                   "(PS3RECOMP_VK_SIGNED_BLEND=2 splits it)\n", rs->sf_rgb, rs->df_rgb, rs->sf_a, rs->df_a);
            srgb = sa = 0;
        }
        #define VK_SRC_COLOR_F(f) ((f) == 0x300u || (f) == 0x301u)
        #define VK_SRC_ALPHA_F(f) ((f) == 0x302u || (f) == 0x303u || (f) == 0x308u)
        const int bad = (srgb && (VK_SRC_COLOR_F(rs->sf_rgb) || VK_SRC_COLOR_F(rs->df_rgb))) ||
                        (sa && (VK_SRC_ALPHA_F(rs->sf_rgb) || VK_SRC_ALPHA_F(rs->df_rgb) ||
                                VK_SRC_ALPHA_F(rs->sf_a) || VK_SRC_ALPHA_F(rs->df_a) ||
                                VK_SRC_COLOR_F(rs->sf_a) || VK_SRC_COLOR_F(rs->df_a)));
        #undef VK_SRC_COLOR_F
        #undef VK_SRC_ALPHA_F
        if (bad) {
            static int said;
            if (said++ < 4) VK_LOG("engine: FUNC_ADD_SIGNED with factors 0x%X/0x%X 0x%X/0x%X: drawn as FUNC_ADD\n",
                                   rs->sf_rgb, rs->df_rgb, rs->sf_a, rs->df_a);
        } else {
            sbl = (srgb ? 1u : 0u) | (sa ? 2u : 0u);
        }
    }
    char* ps_pos = sbl ? vk_eng_sblend_hlsl(ps_hlsl, sbl, 0) : NULL;
    char* ps_neg = sbl ? vk_eng_sblend_hlsl(ps_hlsl, sbl, 1) : NULL;
    if (sbl && (!ps_pos || !ps_neg)) {
        static int said;
        if (!said++) VK_LOG("engine: FUNC_ADD_SIGNED on a program whose output is not a single float4: drawn as FUNC_ADD\n");
        free(ps_pos); free(ps_neg); ps_pos = ps_neg = NULL; sbl = 0;
    }
    /* (stutter) PS3RECOMP_VK_PIPE_ASYNC: a stage the shader cache does not have
     * yet is translated by a pipeline worker (vk_pa_run) and the draws wait for
     * it or skip it (vk_pa_variant). Signed-blend and framebuffer-fetch programs
     * are translated here as before: their draws never skip. */
    const int defer = defer_ok && !sbl && vk_pa_xlate_on();
    char* dt[2] = { NULL, NULL };
    if (vk_eng_translate(vs_hlsl, RSX_SHADER_STAGE_VERTEX, &P->vs, &P->key[0], &P->key_ok, 1u,
                         defer ? &dt[0] : NULL)) { free(ps_pos); free(ps_neg); return 0; }
    if (vk_eng_translate(ps_pos ? ps_pos : ps_hlsl, RSX_SHADER_STAGE_FRAGMENT, &P->fs, &P->key[1], &P->key_ok, 2u,
                         defer ? &dt[1] : NULL) ||
        (ps_neg && vk_eng_translate(ps_neg, RSX_SHADER_STAGE_FRAGMENT, &P->fs_neg, &P->key[2], &P->key_ok, 4u, NULL))) {
        if (P->fs) pvkDestroyShaderModule(s_vk.device, P->fs, NULL);
        if (P->vs) pvkDestroyShaderModule(s_vk.device, P->vs, NULL);
        free(dt[0]); free(dt[1]); memset(P, 0, sizeof *P);
        free(ps_pos); free(ps_neg); return 0;
    }
    free(ps_pos); free(ps_neg);
    P->pa_text[0] = dt[0]; P->pa_text[1] = dt[1];
    P->pa_xl = (dt[0] ? 1u : 0u) | (dt[1] ? 2u : 0u);
    P->sblend = sbl;
    if (sbl) { static int said; if (!said++) VK_LOG("engine: FUNC_ADD_SIGNED blending emulated (lanes 0x%X)\n", sbl); }
    P->rs = *rs;
    P->w32 = strstr(ps_hlsl, RSX_SPIRV_WAVE32_HLSL) ? 1u : 0u;   /* (gp2) PS3RECOMP_VK_PS_WAVE32 */
    P->nslots = layout->count;
    P->stride = vertex_stride;
    P->rt_count = rt_count;
    vk_eg_pipe_layout(P, layout);   /* (edge2) PS3RECOMP_EDGE_GPU: binding 1 (a call, no branch here) */
    P->cube_mask = vk_eng_decl_mask(ps_hlsl, "TextureCube");
    P->vol_mask  = vk_eng_decl_mask(ps_hlsl, "Texture3D");
    P->used = 1;
    if (vk_dmg_on() & 1) { const size_t n = strlen(vs_hlsl) + 1; if ((P->dm_text = (char*)malloc(n)) != NULL) memcpy(P->dm_text, vs_hlsl, n); }
    if (P->pa_xl) vk_pa_queue(P);                  /* (stutter) the deferred translations */
    return slot + 1u;
}

/* ---- [res] framebuffer fetch without input attachments ----------------------
 * With the targets scaled the engine lets a program that samples its own
 * target read the attachment itself (rsx_fp_apply_fbfetch: SubpassInput, the
 * fragment's own pixel) instead of a copy sampled at the game's 720p-grid
 * texcoord, which lands on a neighbour's texel at 1.5x (Metal: specks and
 * streaks on faces). This backend's render passes and set layout have no
 * input attachments, so the program reads a copy of that attachment, taken at
 * the draw (as the engine's copies are), at its own pixel: SubpassLoad()
 * becomes rsx_texU.Load(int3(int2(SV_Position.xy), 0)) of the unit the engine
 * left unbound for it, and vk_eng_draw_ex binds the copy there. */
static char* vk_res_replace(char* s, const char* from, const char* to, u32* count)
{
    const size_t fl = strlen(from), tl = strlen(to);
    size_t n = 0;
    for (const char* p = s; (p = strstr(p, from)) != NULL; p += fl) n++;
    if (count) *count = (u32)n;
    if (!n) return s;
    char* out = (char*)malloc(strlen(s) + n * (tl > fl ? tl - fl : 0) + 1);
    if (!out) { free(s); return NULL; }
    char* o = out;
    const char* p = s;
    for (const char* q; (q = strstr(p, from)) != NULL; p = q + fl) {
        memcpy(o, p, (size_t)(q - p)); o += q - p;
        memcpy(o, to, tl); o += tl;
    }
    strcpy(o, p);
    free(s);
    return out;
}
static char* vk_res_fbf_rewrite(const char* hlsl, u32* mask, u8 att[16])
{
    *mask = 0;
    memset(att, 0, 16);
    const size_t len = strlen(hlsl);
    char* s = (char*)malloc(len + 1);
    if (!s) return NULL;
    memcpy(s, hlsl, len + 1);
    for (u32 k = 0; k < 4u && s; k++) {
        char d[112];
        snprintf(d, sizeof d, "[[vk::input_attachment_index(%u)]] SubpassInput<float4> _rsx_att%u;\n", k, k);
        s = vk_res_replace(s, d, "", NULL);
    }
    for (u32 u = 0; u < 16u && s; u++) {
        for (u32 k = 0; k < 4u && s; k++) {
            char from[128], to[160];
            u32 n = 0;
            snprintf(from, sizeof from, "float4 _rsx_fb%u() { float4 c = _rsx_att%u.SubpassLoad();", u, k);
            snprintf(to, sizeof to, "float4 _rsx_fb%u(float4 _rsx_p) { float4 c = rsx_tex%u.Load(int3(int2(_rsx_p.xy), 0));", u, u);
            s = vk_res_replace(s, from, to, &n);
            if (n) { *mask |= 1u << u; att[u] = (u8)k; }
        }
        if (s && ((*mask >> u) & 1u)) {
            char from[32], to[48];
            snprintf(from, sizeof from, "_rsx_fb%u()", u);
            snprintf(to, sizeof to, "_rsx_fb%u(input.position)", u);
            s = vk_res_replace(s, from, to, NULL);
        }
    }
    if (s && (!*mask || strstr(s, "SubpassInput") || strstr(s, "SubpassLoad") || strstr(s, "_rsx_att"))) {
        free(s); return NULL;
    }
    return s;
}
/* [res] PS3RECOMP_VK_FBF=input: the engine's SubpassInput program as it is,
 * its attachments placed in set 1 ([[vk::binding(K, 1)]]: binding 16 + K once
 * glslang shifts it, which vk_ropt_init's layout also declares). NULL when the
 * text is not the engine's form. */
static char* vk_res_fbf_bind(const char* hlsl)
{
    const size_t len = strlen(hlsl);
    char* s = (char*)malloc(len + 1);
    if (!s) return NULL;
    memcpy(s, hlsl, len + 1);
    u32 total = 0;
    for (u32 k = 0; k < RSX_BE_MAX_COLOR_TARGETS && s; k++) {
        char from[112], to[144];
        u32 n = 0;
        snprintf(from, sizeof from, "[[vk::input_attachment_index(%u)]] SubpassInput<float4> _rsx_att%u;", k, k);
        snprintf(to, sizeof to, "[[vk::input_attachment_index(%u)]] [[vk::binding(%u, 1)]] SubpassInput<float4> _rsx_att%u;",
                 k, k, k);
        s = vk_res_replace(s, from, to, &n);
        total += n;
    }
    if (s && !total) { free(s); return NULL; }
    return s;
}
/* ---- (m4) PS3_PC_GPUSKIN: the skinning twins' set 1 -------------------------------------------------------
 * Two dynamic storage buffers (vertex stage) over one host-visible ring: binding 0 the palette, binding 1 the
 * draw's vertex rows (rsx_draw_backend.set_skin). Each set_skin copies both into the ring (256-aligned) and the next
 * draw of a skin pipeline binds set 1 at those offsets. 64 MB: ~25 frames of a city's skinned draws. */
#define VK_SKB_RING   (64ull << 20)
#define VK_SKB_PAL    (16u << 10)     /* binding 0's range: 341 matrices */
#define VK_SKB_VTX    (1u << 20)      /* binding 1's range: 16384 vertices */
/* (m4c) PS3_PC_GPUSKIN=4: an owned mesh's vertex rows never change (g_pcr_skin_static, rsx_pcr_lists.c): they go once
 * into a region after the ring, found again by (rows pointer, row count); full = copied per draw as before */
#define VK_SKB_STATIC (192ull << 20)
#define VK_SKB_SN     (1u << 16)
extern int g_pcr_skin_static;
static struct { const float* p; u32 rows, off; } s_skb_st[VK_SKB_SN];
static VkDeviceSize s_skb_st_head;
static u64 s_skb_st_hit, s_skb_st_new, s_skb_st_full;
static struct {
    int state;                         /* 0 not tried, 1 ready, -1 failed */
    VkDescriptorSetLayout sl;
    VkPipelineLayout pl;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    vk_buffer ring;
    VkDeviceSize head;
    u32 off[2]; int pending;
    u64 n_set, n_bound, n_nodata, wraps, wrap_min;
} s_skb;
static int vk_skb_init(void)
{
    if (s_skb.state) return s_skb.state > 0;
    s_skb.state = -1;
    if (!s_g.set_layout) return 0;
    VkDescriptorSetLayoutBinding b[2] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 2, .pBindings = b };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_skb.sl) != VK_SUCCESS) return 0;
    const VkDescriptorSetLayout sets[2] = { s_g.set_layout, s_skb.sl };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 2, .pSetLayouts = sets };
    if (pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_skb.pl) != VK_SUCCESS) return 0;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 2 };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    if (pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_skb.pool) != VK_SUCCESS) return 0;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_skb.pool, .descriptorSetCount = 1, .pSetLayouts = &s_skb.sl };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &s_skb.set) != VK_SUCCESS) return 0;
    if (vk_create_host_buffer(&s_skb.ring, VK_SKB_RING + VK_SKB_STATIC, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) || !s_skb.ring.coherent) {
        VK_LOG("[gpuskin] no coherent host-visible ring: GPU skinning off\n");
        return 0;
    }
    VkDescriptorBufferInfo bi[2] = { { s_skb.ring.buf, 0, VK_SKB_PAL }, { s_skb.ring.buf, 0, VK_SKB_VTX } };
    VkWriteDescriptorSet w[2];
    for (int i = 0; i < 2; i++)
        w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_skb.set, .dstBinding = (u32)i,
                                       .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
                                       .pBufferInfo = &bi[i] };
    pvkUpdateDescriptorSets(s_vk.device, 2, w, 0, NULL);
    s_skb.state = 1;
    VK_LOG("[gpuskin] skinning twins ready: set 1 = palette + vertex rows, %llu MB ring\n", (unsigned long long)(VK_SKB_RING >> 20));
    return 1;
}
static VkDeviceSize vk_skb_put(const void* src, u32 bytes, u32 range)
{
    if (bytes > range) return ~0ull;
    VkDeviceSize o = (s_skb.head + 255u) & ~(VkDeviceSize)255u;
    if (o + range > VK_SKB_RING) {
        o = 0;
        /* (flicker) presents since the last wrap: below the frames in flight + the render queue = data overwritten */
        static u64 last;
        const u64 d = s_vk.presented - last;
        last = s_vk.presented;
        s_skb.wraps++;
        if (!s_skb.wrap_min || d < s_skb.wrap_min) s_skb.wrap_min = d;
    }
    memcpy((u8*)s_skb.ring.ptr + o, src, bytes);
    s_skb.head = o + bytes;
    return o;
}
static void vk_eng_set_skin(void* user, const float* pal, u32 pal_rows, const float* vtx, u32 vtx_rows)
{
    (void)user;
    s_skb.pending = 0;
    if (!vk_skb_init() || !pal || !vtx) return;
    const VkDeviceSize a = vk_skb_put(pal, pal_rows * 16u, VK_SKB_PAL);
    VkDeviceSize b = ~0ull;
    if (a != ~0ull && g_pcr_skin_static && vtx_rows * 16u <= VK_SKB_VTX) {   /* (m4c) once per mesh */
        u32 h = (u32)(((uintptr_t)vtx >> 4) * 2654435761u ^ vtx_rows * 40503u) & (VK_SKB_SN - 1u);
        for (u32 q = 0; q < 32u; q++, h = (h + 1u) & (VK_SKB_SN - 1u)) {
            if (s_skb_st[h].p == vtx && s_skb_st[h].rows == vtx_rows) { b = VK_SKB_RING + s_skb_st[h].off; s_skb_st_hit++; break; }
            if (!s_skb_st[h].p) {
                static VkDeviceSize cap;   /* (flicker) PS3RECOMP_VK_SKB_STATIC_MB: a smaller region (test: the region full) */
                if (!cap) { const char* e = getenv("PS3RECOMP_VK_SKB_STATIC_MB"); const long v = e ? atol(e) : 0;
                            cap = v > 0 && (VkDeviceSize)v << 20 < VK_SKB_STATIC ? (VkDeviceSize)v << 20 : VK_SKB_STATIC; }
                const VkDeviceSize o = (s_skb_st_head + 255u) & ~(VkDeviceSize)255u;
                if (o + VK_SKB_VTX > cap) { s_skb_st_full++; break; }
                memcpy((u8*)s_skb.ring.ptr + VK_SKB_RING + o, vtx, (size_t)vtx_rows * 16u);
                s_skb_st_head = o + (VkDeviceSize)vtx_rows * 16u;
                s_skb_st[h].p = vtx; s_skb_st[h].rows = vtx_rows; s_skb_st[h].off = (u32)o;
                b = VK_SKB_RING + o; s_skb_st_new++;
                break;
            }
        }
    }
    if (a != ~0ull && b == ~0ull) b = vk_skb_put(vtx, vtx_rows * 16u, VK_SKB_VTX);
    if (b == ~0ull) return;
    s_skb.off[0] = (u32)a; s_skb.off[1] = (u32)b; s_skb.pending = 1;
    if ((++s_skb.n_set & 0x3FFFu) == 0)
        VK_LOG("[gpuskin] %llu skin blocks, %llu skinned draws bound, %llu without data | owned rows: %llu draws from the "
               "uploaded copy, %llu uploads (%llu MB), %llu with the region full | ring wraps %llu, fewest presents between %llu\n",
               (unsigned long long)s_skb.n_set, (unsigned long long)s_skb.n_bound, (unsigned long long)s_skb.n_nodata,
               (unsigned long long)s_skb_st_hit, (unsigned long long)s_skb_st_new, (unsigned long long)(s_skb_st_head >> 20),
               (unsigned long long)s_skb_st_full, (unsigned long long)s_skb.wraps, (unsigned long long)s_skb.wrap_min);
}
static u32 vk_eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                  const rsx_be_render_state* rs, const rsx_vertex_layout_plan* layout,
                                  u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    char* fbf = NULL;
    u32 fbf_mask = 0;
    u8 fbf_att[16];
    int fbf_in = 0;
    memset(fbf_att, 0, sizeof fbf_att);
    if (ps_hlsl && strstr(ps_hlsl, "SubpassInput<") && s_ropt.fbf_in) {
        /* [res] input attachments: no copies, the program as the engine wrote it */
        if (!(fbf = vk_res_fbf_bind(ps_hlsl))) {
            static int said;
            if (said++ < 4) VK_LOG("engine: a framebuffer-fetch program this backend cannot bind: copies instead\n");
            return 0;
        }
        ps_hlsl = fbf;
        fbf_in = 1;
    } else if (ps_hlsl && strstr(ps_hlsl, "SubpassInput<")) {
        if (!(fbf = vk_res_fbf_rewrite(ps_hlsl, &fbf_mask, fbf_att))) {
            static int said;   /* 0: the engine takes its copies instead */
            if (said++ < 4) VK_LOG("engine: a framebuffer-fetch program this backend cannot rewrite: copies instead\n");
            return 0;
        }
        ps_hlsl = fbf;
    }
    const int skin = vs_hlsl && strstr(vs_hlsl, "sk_pal") != NULL;   /* (m4) a skinning twin */
    if (skin && (fbf_in || !vk_skb_init())) { free(fbf); return 0; }
    const u32 h = vk_eng_pipeline_create_body(user, vs_hlsl, ps_hlsl, rs, layout, vertex_stride, rt_fmt, rt_count,
                                              fbf == NULL);
    if (h) {
        vk_eng_pipe* P = &s_epipe[h - 1u];
        P->fbf_mask = fbf_mask;
        memcpy(P->fbf_att, fbf_att, sizeof P->fbf_att);
        P->res_wpos = (ps_hlsl && strstr(ps_hlsl, "_rsx_wpos(")) ? 1u : 0u;
        P->fbf_in = (u8)fbf_in;                     /* before any variant is built (they are built at draws) */
        P->skin = (u8)skin;
        if (fbf_mask) { static int said;
            if (said++ < 4) VK_LOG("engine: framebuffer fetch: units 0x%X read a copy of their own target at their own pixel\n", fbf_mask); }
        if (fbf_in) { static int said;
            if (said++ < 4) VK_LOG("engine: framebuffer fetch: a program reads its targets as input attachments\n"); }
    }
    free(fbf);
    return h;
}

static void vk_eng_pipeline_release(void* user, u32 pipeline)
{
    (void)user;
    if (!pipeline || pipeline > VK_ENG_MAX_PIPE || !s_epipe[pipeline - 1].used) return;
    vk_eng_pipe* P = &s_epipe[pipeline - 1];
    vk_pa_forget(P);                        /* (stutter) no pipeline worker on it any more */
    vk_batch_flush();                       /* a recorded draw may still bind it */
    vk_fif_wait_other();                    /* ... or the other slot's frame */
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++)
        for (u32 k = 0; k < 8; k++)
            if (P->variant[t][k]) pvkDestroyPipeline(s_vk.device, P->variant[t][k], NULL);
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++)
        for (u32 k = 0; k < 8; k++)
            if (P->variant_neg[t][k]) pvkDestroyPipeline(s_vk.device, P->variant_neg[t][k], NULL);
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++)   /* (pcr) */
        for (u32 k = 0; k < 8; k++)
            if (P->variant_raw[t][k]) pvkDestroyPipeline(s_vk.device, P->variant_raw[t][k], NULL);
#ifdef RX1_DUAL
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++)   /* (gp2) the pso check's other pipelines */
        for (u32 k = 0; k < 8; k++)
            for (u32 j = 0; j < 2; j++) {
                VkPipeline* ap = &s_w32_altv[pipeline - 1][t][k][j];
                if (*ap) { pvkDestroyPipeline(s_vk.device, *ap, NULL); *ap = VK_NULL_HANDLE; }
            }
#endif
    if (P->vs) pvkDestroyShaderModule(s_vk.device, P->vs, NULL);
    if (P->fs) pvkDestroyShaderModule(s_vk.device, P->fs, NULL);
    if (P->fs_neg) pvkDestroyShaderModule(s_vk.device, P->fs_neg, NULL);
    vk_dmg_release(P);                      /* (drawmerge) */
    memset(P, 0, sizeof *P);
    if (s_e2.pipeline == pipeline) s_e2.pipeline = 0;
    s_vk_bind_epoch++;   /* (fastdraw) a token may name it */
}

static VkPipeline vk_eng_variant_ex(vk_eng_pipe* P, u32 topo_idx, u32 vk_idx, int neg);
static VkPipeline vk_eng_variant(vk_eng_pipe* P, u32 topo_idx, u32 vk_idx)
{
    return vk_eng_variant_ex(P, topo_idx, vk_idx, 0);
}
/* (stutter) What one engine variant is built from: a pipeline's own values, or a
 * recorded recipe's (vk_pipe_async.inc). vk_eng_variant_build reads nothing else
 * but state that is fixed once the device is up (render passes, layouts, the
 * device's features, PS3RECOMP_VK_MRT_MASK), so a recipe makes exactly the
 * pipeline the draw would have made. */
typedef struct {
    VkShaderModule vs, fs;               /* fs: fs_neg for the negative half */
    const rsx_be_render_state* rs;
    u32 nslots, stride, rt_count, sblend, fbf_in, topo_idx, vk_idx, neg;
    u32 vi_dyn;                          /* (pcr) dynamic vertex input (draw_raw's twins) */
    u32 skin;                            /* (m4) the skinning layout (set 1: s_skb) */
    u32 dm;                              /* (drawmerge) the draw twin's layout (set 1: the uniform arena) */
    u32 w32;                             /* (gp2) PS3RECOMP_VK_PS_WAVE32: the fragment module is marked */
} vk_ev_in;
/* (edge2) PS3RECOMP_EDGE_GPU: the vertex input of a stride with binding 1 (VK_EG_STRIDE0 above): binding 0
 * absent when its stride is 0 */
static __attribute__((noinline)) void vk_eg_vertex_input(const vk_ev_in* in, VkVertexInputBindingDescription* vb, u32* nvb,
                                                         VkVertexInputAttributeDescription* va)
{
    const u32 b1 = (in->stride >> 9) & 0xFFFFu;
    if (__builtin_expect(!b1, 1)) return;
    const u32 st0 = in->stride & 0x1FFu, b1stride = (in->stride >> 25) & 1u ? 48u : 16u;
    u32 r0 = 0, r1 = 0;
    for (u32 s = 0; s < in->nslots; s++) {
        const u32 one = (b1 >> s) & 1u;
        const u32 off = one ? (in->stride >> (26u + 2u * r1++)) & 3u : r0++;
        va[s] = (VkVertexInputAttributeDescription){ s, one, VK_FORMAT_R32G32B32A32_SFLOAT, off * 16u };
    }
    vb[0].stride = st0;
    vb[1].binding = 1; vb[1].stride = b1stride; vb[1].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    if (st0) *nvb = 2; else { vb[0] = vb[1]; *nvb = 1; }
}
static int vk_mrt_mode(void)
{
    static int mrt_mode = -1;
    if (mrt_mode < 0) { const char* e = getenv("PS3RECOMP_VK_MRT_MASK"); mrt_mode = e ? atoi(e) : 1; }
    return mrt_mode;
}
static VkResult vk_pa_create_bg(const VkGraphicsPipelineCreateInfo* gci, VkPipeline* out);
#ifdef GP2_PSTATS
#include "vk_pstats.inc"   /* (gp2) PS3RECOMP_VK_PSTATS: the driver's statistics and ISA per engine pipeline */
#endif
/* bg: on a pipeline worker, which never creates a render pass (vk_pa_queue and
 * the prewarm made them on the backend's thread). */
static VkResult vk_eng_variant_build(const vk_ev_in* in, VkPipeline* out, int bg)
{
    static const VkPrimitiveTopology topo[VK_ENG_TOPOLOGIES] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    *out = VK_NULL_HANDLE;
    const u32 neg = in->neg, topo_idx = in->topo_idx, vk_idx = in->vk_idx;
    VkRenderPass rp = VK_NULL_HANDLE;
    /* [aa] vk_idx bit 2: the MSAA pass's variant (its render pass, s_ms.n samples) */
    const int msv = (vk_idx & 4u) != 0;
    if (msv && s_ms.n < 2u) return VK_ERROR_INITIALIZATION_FAILED;   /* a recipe of another MSAA setting */
    if (!bg) rp = msv ? (vk_eng_render_pass(in->rt_count) ? vk_ms_render_pass(in->rt_count) : VK_NULL_HANDLE)
                      : vk_eng_render_pass(in->rt_count);
    else if (in->rt_count >= 1 && in->rt_count <= RSX_BE_MAX_COLOR_TARGETS)
        rp = msv ? s_ms.rp[in->rt_count] : s_e2.rp[in->rt_count];
    if (!rp || in->nslots > VK_GUEST_ATTRS || !in->vs || !in->fs || topo_idx >= VK_ENG_TOPOLOGIES || vk_idx > 7u)
        return VK_ERROR_INITIALIZATION_FAILED;
    const rsx_be_render_state* rs = in->rs;

    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = in->vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = in->fs, .pName = "main" } };
    /* [aa] the sample count as the fragment program's specialisation constant
     * 200 (PS3RECOMP_ALPHA_AA's coverage test, rsx_fp_apply_alpha_aa); a
     * program without it ignores the entry. The 1x variants set nothing. */
    const VkSpecializationMapEntry ms_ent = { 200u, 0u, sizeof(u32) };
    const VkSpecializationInfo ms_spec = { 1u, &ms_ent, sizeof(u32), &s_ms.n };
    if (msv) st[1].pSpecializationInfo = &ms_spec;
    if (s_w32.on && in->w32 && !VK_W32_ALT) st[1].pNext = &s_w32.req;   /* (gp2) PS3RECOMP_VK_PS_WAVE32 */
    VkVertexInputBindingDescription vb[2];
    vb[0].binding = 0; vb[0].stride = in->stride; vb[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    u32 nvb = 1;
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 s = 0; s < in->nslots; s++)
        va[s] = (VkVertexInputAttributeDescription){ s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    vk_eg_vertex_input(in, vb, &nvb, va);   /* (edge2) binding 1's slots (a call: this function keeps its PGO profile) */
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = nvb, .pVertexBindingDescriptions = vb,
        .vertexAttributeDescriptionCount = in->nslots, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo[topo_idx] };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* CULL_FACE FRONT 0x0404 / BACK 0x0405 / FRONT_AND_BACK 0x0408 (front, as
     * in D3D12 and Metal); FRONT_FACE CCW 0x0901 maps directly: both APIs
     * judge winding on screen, and the Y flip in the vertex stage makes this
     * screen the same one D3D's viewport produces. */
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = !rs->cull_enable ? VK_CULL_MODE_NONE
                  : (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT
                                                                           : VK_CULL_MODE_BACK_BIT,
        .frontFace = (rs->front_face == 0x0901u) ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                 : VK_FRONT_FACE_CLOCKWISE,
        .depthClampEnable = (vk_idx & 1u) ? VK_TRUE : VK_FALSE,
        .depthBiasEnable = (vk_idx & 2u) ? VK_TRUE : VK_FALSE,
        .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = msv ? s_ms.bits : VK_SAMPLE_COUNT_1_BIT };   /* [aa] */
    VkStencilOpState front = vk_gcm_stencil_face(rs->s_func, rs->s_fail, rs->s_zfail, rs->s_zpass,
                                                 rs->s_func_mask, rs->s_write_mask);
    VkStencilOpState back = rs->stencil_two_sided
        ? vk_gcm_stencil_face(rs->bs_func, rs->bs_fail, rs->bs_zfail, rs->bs_zpass,
                              rs->s_func_mask, rs->s_write_mask)
        : front;
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = rs->depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = (rs->depth_test && rs->depth_write) ? VK_TRUE : VK_FALSE,
        .depthCompareOp = vk_gcm_compare(rs->depth_func),
        .depthBoundsTestEnable = (rs->depth_bounds && s_vk_dbounds_ok) ? VK_TRUE : VK_FALSE,
        .stencilTestEnable = rs->stencil_enable ? VK_TRUE : VK_FALSE,
        .front = front, .back = back,
        .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f };
    /* nv40 COLOR_MASK: B [0:7], G [8:15], R [16:23], A [24:31], any bit set.
     * Every attachment takes target A's blend and mask (see rsx_draw_engine.h). */
    VkColorComponentFlags wm = 0;
    if ((rs->color_mask >> 16) & 0xFFu) wm |= VK_COLOR_COMPONENT_R_BIT;
    if ((rs->color_mask >>  8) & 0xFFu) wm |= VK_COLOR_COMPONENT_G_BIT;
    if ((rs->color_mask >>  0) & 0xFFu) wm |= VK_COLOR_COMPONENT_B_BIT;
    if ((rs->color_mask >> 24) & 0xFFu) wm |= VK_COLOR_COMPONENT_A_BIT;
    /* Targets B..D of an MRT set take their own write mask from COLOR_MASK_MRT
     * (0x0370: a nibble per target at [4i..4i+3], bit 0 A, 1 R, 2 G, 3 B) and
     * their own blend enable from BLEND_ENABLE_MRT (0x036C bit i) -- the
     * hardware rule, as rsx_metal_backend.m applies it. Giving every target
     * A's mask let inFAMOUS 2's G-buffer pass overwrite channels of planes B
     * and C that it masks off (and leave stale the ones it writes), and the
     * composite multiplies its lighting by those channels.
     * PS3RECOMP_VK_MRT_MASK=0: target A's state everywhere (old behaviour). */
    const int mrt_mode = vk_mrt_mode();
    VkPipelineColorBlendAttachmentState cba[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 r = 0; r < in->rt_count; r++) {
        VkColorComponentFlags twm = wm;
        int tblend = rs->blend_enable != 0;
        if (r > 0 && mrt_mode && s_vk_indep_blend) {
            const u32 nib = (rs->color_mask_mrt >> (r * 4)) & 0xFu;
            twm = 0;
            if (nib & 1u) twm |= VK_COLOR_COMPONENT_A_BIT;
            if (nib & 2u) twm |= VK_COLOR_COMPONENT_R_BIT;
            if (nib & 4u) twm |= VK_COLOR_COMPONENT_G_BIT;
            if (nib & 8u) twm |= VK_COLOR_COMPONENT_B_BIT;
            tblend = (rs->blend_mrt >> r) & 1u;
        }
        cba[r] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = tblend ? VK_TRUE : VK_FALSE,
            .srcColorBlendFactor = vk_gcm_blend_factor(rs->sf_rgb),
            .dstColorBlendFactor = vk_gcm_blend_factor(rs->df_rgb),
            .colorBlendOp = (in->sblend & 1u) ? (neg ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD)
                                             : vk_gcm_blend_op(rs->eq_rgb),
            .srcAlphaBlendFactor = vk_gcm_blend_factor(rs->sf_a),
            .dstAlphaBlendFactor = vk_gcm_blend_factor(rs->df_a),
            .alphaBlendOp = (in->sblend & 2u) ? (neg ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD)
                                             : vk_gcm_blend_op(rs->eq_a),
            .colorWriteMask = twm };
        /* The negative half writes only the signed lanes (the others were
         * drawn, once, by the positive half), and subtracts from what the
         * positive half left: dst x ONE - neg x Fs, so dst x Fd is applied
         * once and the sum is dst x Fd + (pos - neg) x Fs. */
        if (neg) {
            cba[r].colorWriteMask &= ((in->sblend & 1u) ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                          VK_COLOR_COMPONENT_B_BIT) : 0u) |
                                     ((in->sblend & 2u) ? VK_COLOR_COMPONENT_A_BIT : 0u);
            if (in->sblend & 1u) cba[r].dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
            if (in->sblend & 2u) cba[r].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = in->rt_count, .pAttachments = cba };
#ifdef RX1_DUAL
    if (s_w32_alt == 2) cba[0].colorWriteMask &= ~(VkColorComponentFlags)VK_COLOR_COMPONENT_R_BIT;   /* (gp2) psot */
#endif
    VkDynamicState dyn[6] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                              VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS };
    u32 ndyn = (vk_idx & 2u) ? 4u : 3u;
    if (in->vi_dyn) dyn[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;   /* (pcr) draw_raw's twin */
    if (rs->depth_bounds && s_vk_dbounds_ok) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;   /* (M3) */
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = ndyn, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = in->vi_dyn ? NULL : &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = in->dm ? vk_dmg_layout() : in->skin ? s_skb.pl : (in->fbf_in && s_ropt.pl) ? s_ropt.pl : s_g.pipe_layout,   /* [res] set 1: input attachments; (m4) skin */
        .renderPass = rp, .subpass = 0 };
#ifdef GP2_PSTATS
    gci.flags |= vk_ps_flags();
#endif
    const VkResult r = bg ? vk_pa_create_bg(&gci, out) : vk_sc_create_pipeline(&gci, out, 0);
    if (r != VK_SUCCESS) *out = VK_NULL_HANDLE;
#ifdef GP2_PSTATS
    vk_ps_dump(&gci, *out, in->fs, topo_idx, vk_idx, neg);
#endif
    return r;
}

/* (pcr) draw_raw's twin of a variant: built here the first time a raw draw needs it, at most two a frame (a
 * pipeline build can take milliseconds; the driver's pipeline cache keeps later runs quick); none yet: NULL,
 * and the draw expands its vertices itself (vk_raw_expand). */
static u32 s_raw_built_frame, s_raw_built_n;
static u32 s_raw_fmts;   /* bit t*4+size-1: RSX type t at that size is a vertex format the device reads */
/* An RSX vertex type at a size as the Vulkan format the GPU reads it with (the CPU path's conversion: SNORM16
 * x / 32767, SINT16 and UINT8 as integers in float, UNORM8 x / 255, HALF, FLOAT). */
static VkFormat vk_raw_format(u32 type, u32 size)
{
    static const VkFormat f[8][4] = {
        { 0 },
        { VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_UNDEFINED, VK_FORMAT_R16G16B16A16_SNORM },
        { VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT },
        { VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_UNDEFINED, VK_FORMAT_R16G16B16A16_SFLOAT },
        { VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_UNDEFINED, VK_FORMAT_R8G8B8A8_UNORM },
        { VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_UNDEFINED, VK_FORMAT_R16G16B16A16_SSCALED },
        { 0 },
        { VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, VK_FORMAT_UNDEFINED, VK_FORMAT_R8G8B8A8_USCALED } };
    if (type > 7u || size < 1u || size > 4u) return VK_FORMAT_UNDEFINED;
    return f[type][size - 1u];
}
static u64 s_raw_n[8];   /* (pcr) raw draws; expanded: no device, pipeline kind, unbatched; twins built, failed; expanded, no twin yet */
static void vk_ev_from(const vk_eng_pipe* P, u32 topo_idx, u32 vk_idx, int neg, vk_ev_in* in);
static int vk_pa_raw_async(vk_eng_pipe* P, u32 topo_idx, u32 vk_idx);   /* (#171) vk_pipe_async.inc */
u32 g_vk_frame_serial;   /* frames presented: the raw twins' build budget */
static VkPipeline vk_eng_variant_raw(vk_eng_pipe* P, u32 topo_idx, u32 vk_idx)
{
    if (topo_idx >= VK_ENG_TOPOLOGIES || vk_idx > 7u) return VK_NULL_HANDLE;
    VkPipeline* slotp = &P->variant_raw[topo_idx][vk_idx];
    const VkPipeline have = __atomic_load_n(slotp, __ATOMIC_ACQUIRE);
    if (have) return have;
    /* (#171) the twin from a pipeline worker: the draw is expanded until it is there (the same picture) */
    if (vk_pa_raw_async(P, topo_idx, vk_idx)) return VK_NULL_HANDLE;
    if (s_raw_built_frame != g_vk_frame_serial) { s_raw_built_frame = g_vk_frame_serial; s_raw_built_n = 0; }
    if (s_raw_built_n >= 2u) return VK_NULL_HANDLE;
    vk_ev_in in;
    vk_ev_from(P, topo_idx, vk_idx, 0, &in);
    if (!in.vs || !in.fs) return VK_NULL_HANDLE;     /* a translation still pending (pipeline workers) */
    in.vi_dyn = 1;
    s_raw_built_n++;
    VkPipeline p = VK_NULL_HANDLE;
    if (vk_eng_variant_build(&in, &p, 0) != VK_SUCCESS || !p) { s_raw_n[5]++; return VK_NULL_HANDLE; }
    s_raw_n[4]++;
    __atomic_store_n(slotp, p, __ATOMIC_RELEASE);
    return p;
}

/* A pipeline's own values as a vk_ev_in. */
static void vk_ev_from(const vk_eng_pipe* P, u32 topo_idx, u32 vk_idx, int neg, vk_ev_in* in)
{
    in->vs = __atomic_load_n(&P->vs, __ATOMIC_ACQUIRE);
    in->fs = neg ? __atomic_load_n(&P->fs_neg, __ATOMIC_ACQUIRE) : __atomic_load_n(&P->fs, __ATOMIC_ACQUIRE);
    in->rs = &P->rs;
    in->nslots = P->nslots; in->stride = P->stride; in->rt_count = P->rt_count;
    in->sblend = P->sblend; in->fbf_in = P->fbf_in; in->skin = P->skin;
    in->topo_idx = topo_idx; in->vk_idx = vk_idx; in->neg = neg ? 1u : 0u;
    in->vi_dyn = 0;
    in->dm = 0;
    in->w32 = P->w32;
}

/* The variant built here and now, the way every draw did before
 * PS3RECOMP_VK_PIPE_ASYNC (a failed one is tried again at the next draw). */
static VkPipeline vk_eng_variant_now(vk_eng_pipe* P, u32 topo_idx, u32 vk_idx, int neg, VkPipeline* slotp)
{
    if (neg && !P->fs_neg) return VK_NULL_HANDLE;
    VkRenderPass rp = vk_eng_render_pass(P->rt_count);
    if (!rp || P->nslots > VK_GUEST_ATTRS) return VK_NULL_HANDLE;
    vk_ev_in in;
    vk_ev_from(P, topo_idx, vk_idx, neg, &in);
    VkPipeline p = VK_NULL_HANDLE;
    if (vk_eng_variant_build(&in, &p, 0) != VK_SUCCESS) {
        VK_LOG("engine: vkCreateGraphicsPipelines failed\n");
        p = VK_NULL_HANDLE;
    }
    __atomic_store_n(slotp, p, __ATOMIC_RELEASE);
    return p;
}

/* neg: the negative half of a FUNC_ADD_SIGNED draw (vk_eng_sblend_hlsl).
 * (stutter) A variant not built yet comes from vk_pa_variant: the prewarm's,
 * built here, or from a pipeline worker (vk_pipe_async.inc). */
static VkPipeline vk_pa_variant(vk_eng_pipe* P, u32 topo_idx, u32 vk_idx, int neg, VkPipeline* slotp);
static VkPipeline vk_eng_variant_ex(vk_eng_pipe* P, u32 topo_idx, u32 vk_idx, int neg)
{
#ifdef RX1_DUAL
    if (s_w32_alt) {   /* (gp2) the pso check's second run: the other pipeline, built here and now */
        VkPipeline* ap = &s_w32_altv[P - s_epipe][topo_idx][vk_idx][neg ? 1 : 0];
        return *ap ? *ap : vk_eng_variant_now(P, topo_idx, vk_idx, neg, ap);
    }
#endif
    VkPipeline* slotp = neg ? &P->variant_neg[topo_idx][vk_idx] : &P->variant[topo_idx][vk_idx];
    const VkPipeline have = __atomic_load_n(slotp, __ATOMIC_ACQUIRE);
    if (have) return have;
    return vk_pa_variant(P, topo_idx, vk_idx, neg, slotp);
}

#include "vk_pipe_async.inc"    /* (stutter) PS3RECOMP_VK_PIPE_ASYNC / _PREWARM */
#include "vk_dmerge.inc"        /* (drawmerge) PS3_PC_DMERGE */
static VkPipelineLayout vk_dmg_layout(void) { return s_dmg.pl; }


static void vk_eng_bind_pipeline(void* user, u32 pipeline) { (void)user; VK_FD_BUMP(pipeline != s_e2.pipeline); s_e2.pipeline = pipeline; }

static void vk_eng2_shutdown(void* user)
{
    for (u32 i = 1; i <= VK_ENG_MAX_PIPE; i++) vk_eng_pipeline_release(user, i);
    vk_eng_drop_framebuffers();
    for (u32 n = 0; n <= RSX_BE_MAX_COLOR_TARGETS; n++)
        if (s_e2.rp[n]) pvkDestroyRenderPass(s_vk.device, s_e2.rp[n], NULL);
    vk_destroy_image(&s_e2.scratch_depth);
    vk_destroy_buffer(&s_e2.indices);
    memset(&s_e2, 0, sizeof s_e2);
    for (u32 i = 0; i < s_esamp_count; i++) pvkDestroySampler(s_vk.device, s_esamp[i].s, NULL);
    s_esamp_count = 0;
    s_vkill++;   /* (r8) R5 */
}

/* Constants go straight into the shared UBO: vertex at 0, pixel at ps_off.
 * Unbatched, every operation is waited on, so overwriting per draw is safe.
 * Batched, the same bytes also land in a CPU shadow of the whole file, which
 * each recorded draw copies into the uniform arena -- the whole file, so what
 * a draw sees past the bytes bound last is what the shared UBO would hold. */
/* (rsx-vtx) PS3RECOMP_VK_CONST_REUSE (default 1; 0 = every draw copies its
 * constants into a fresh window, as before). A batched draw used to copy the
 * vertex rows its program reads, the viewport tail and the fragment block into
 * a new window of the uniform arena -- write-combined memory, small unaligned
 * copies, ~3% of the RSX thread in the city. The two blocks have their own
 * dynamic offsets, so each is now kept apart: a draw whose rows have the
 * generation the last copy had (no constant changed value since: rsx_dispatch
 * const_gen), whose rows lie inside the rows copied then and whose tail is the
 * same binds that window again; a draw whose fragment bytes are those of the
 * last bind (compared with the shadow, which then is not rewritten) binds the
 * last fragment window. Windows live as long as their arena: the memo holds
 * while s_dset_gen (arena reset or slot swap) and the buffer are unchanged. */
static int s_creuse_on = -1;
static int vk_creuse_on(void)
{
    if (s_creuse_on < 0) { const char* e = getenv("PS3RECOMP_VK_CONST_REUSE"); s_creuse_on = !(e && e[0] == '0'); }
    return s_creuse_on;
}
static struct {
    u32 epoch;                    /* s_dset_gen of the windows below */
    VkBuffer ubuf;
    int vs_ok, ps_ok;
    VkDeviceSize vs_base, ps_abs; /* the windows (dynamic offsets) */
    const u8* vs_rows;
    u32 vs_gen, vs_first, vs_count, vs_tail_off, vs_tail_bytes, vs_bytes;
    u8 vs_tail[64];
    u32 ps_ver, ps_len;
    unsigned long long vs_hit, vs_miss, ps_hit, ps_miss;
} s_cm;
static void vk_eng_vs_constants_gen(void* user, u32 gen)
{
    (void)user;
    s_e2.vs_gen = gen; s_e2.vs_gen_ok = 1;
}
static u8* vk_batch_shadow(void)
{
    if (!s_batch.shadow && s_g.ubo.size) {
        s_batch.shadow = (u8*)calloc(1, (size_t)s_g.ubo.size);
        s_batch.shadow_size = s_batch.shadow ? (size_t)s_g.ubo.size : 0;
    }
    return s_batch.shadow;
}
static void vk_eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data) { s_e2.vs_bytes = 0; return; }
    const u32 cap = (u32)s_g.ps_off;
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 2u)) { VK_LOG("engine: VS constants truncated\n"); s_e2.warned |= 2u; } }
    /* Batched, draws read the shadow (copied into the uniform arena per draw);
     * the shared UBO is the unbatched path's only. */
    if (vk_batch_on() && vk_batch_shadow()) memcpy(s_batch.shadow, data, bytes);
    else memcpy(s_g.ubo.ptr, data, bytes);
    s_e2.vs_bytes = bytes;
    s_e2.vs_ranged = 0;
    s_e2.vs_gen_ok = 0;
}
/* rsx_draw_backend.bind_vs_constants_range (Metal: eng_bind_vs_constants_range):
 * only rows [first, first + count) and the viewport tail at the end of the
 * `total_bytes` block are read by the bound program. bind_vs_constants copied
 * the whole 8 KB file three times a draw (the engine's block, this shadow, the
 * draw's arena copy): 52 MB a frame in the Empire City skyline (~6000 draws).
 * Batched, the rows stay where they are until the draw copies them into its
 * own window of the uniform arena (vk_eng_draw_ex); unbatched, they go straight
 * into the shared UBO. */
static void vk_eng_bind_vs_constants_range(void* user, const void* rows, u32 first, u32 count,
                                           const void* tail, u32 tail_bytes, u32 total_bytes)
{
    (void)user;
    s_e2.vs_ranged = 0;
    if (!s_g.on || !rows) { s_e2.vs_bytes = 0; s_e2.vs_gen_ok = 0; return; }
    if (total_bytes > (u32)s_g.ps_off || tail_bytes > sizeof s_e2.vs_tail || tail_bytes > total_bytes ||
        first > total_bytes / 16u || count > total_bytes / 16u - first ||
        (first + count) * 16u > total_bytes - tail_bytes) {
        if (!(s_e2.warned & 0x100u)) { VK_LOG("engine: VS constant range %u+%u of %u B rejected\n", first, count, total_bytes); s_e2.warned |= 0x100u; }
        s_e2.vs_bytes = 0;
        s_e2.vs_gen_ok = 0;
        return;
    }
    const u32 tail_off = total_bytes - tail_bytes;
    if (vk_batch_on() && vk_batch_shadow()) {
        s_e2.vs_ranged = 1 + (s_e2.vs_gen_ok != 0);   /* (rsx-vtx) 2: vs_gen describes these rows */
        s_e2.vs_gen_ok = 0;
        s_e2.vs_rows = (const u8*)rows;
        s_e2.vs_first = first; s_e2.vs_count = count;
        s_e2.vs_tail_off = tail_off; s_e2.vs_tail_bytes = tail_bytes;
        if (tail_bytes) memcpy(s_e2.vs_tail, tail, tail_bytes);
    } else {
        if (count) memcpy((u8*)s_g.ubo.ptr + first * 16u, (const u8*)rows + first * 16u, count * 16u);
        if (tail_bytes) memcpy((u8*)s_g.ubo.ptr + tail_off, tail, tail_bytes);
        s_e2.vs_gen_ok = 0;
    }
    s_e2.vs_bytes = total_bytes;
}
static void vk_eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data) { s_e2.ps_bytes = 0; return; }
    const u32 cap = (u32)(s_g.ubo.size - s_g.ps_off);
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 4u)) { VK_LOG("engine: PS constants truncated\n"); s_e2.warned |= 4u; } }
    if (vk_batch_on() && vk_batch_shadow()) {
        /* (rsx-vtx) PS3RECOMP_VK_CONST_REUSE: the bytes the shadow holds already
         * keep their version (and the window made from them) */
        if (!(vk_creuse_on() && bytes == s_e2.ps_bytes && s_e2.ps_ver &&
              !memcmp(s_batch.shadow + s_g.ps_off, data, bytes))) {
            memcpy(s_batch.shadow + s_g.ps_off, data, bytes);
            if (++s_e2.ps_ver == 0) s_e2.ps_ver = 1;
        }
    }
    else memcpy((u8*)s_g.ubo.ptr + s_g.ps_off, data, bytes);
    s_e2.ps_bytes = bytes;
}
static void vk_eng_bind_textures(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    const int texfast = vk_texfast_on();   /* (S1) a texture bind moves only the texture epoch */
    if (s_fdb.verify) {   /* (fastdraw) the epoch moves only for a change */
        int ch = mask != s_e2.tex_mask;
        for (u32 u = 0; u < RSX_BE_MAX_TEXTURES && !ch; u++) {
            const int on = (mask >> u) & 1u;
            ch = s_e2.tex[u] != (on ? textures[u] : 0u) ||
                 (on && samplers && memcmp(&s_e2.samp[u], &samplers[u], sizeof samplers[u]));
        }
        if (texfast) { if (ch) s_vk_tex_epoch++; }
        else VK_FD_BUMP(ch);
    } else if (texfast) s_vk_tex_epoch++;
    else VK_FD_BUMP(1);
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const int on = (mask >> u) & 1u;
        s_e2.tex[u] = on ? textures[u] : 0;
        if (on && samplers) s_e2.samp[u] = samplers[u];
    }
    s_e2.tex_mask = mask;
    if (s_loop.on && s_loop.copies) vk_loop_note_draw(s_e2.tex, mask);   /* #27: the session's count */
}
/* [up] vk_upscale.inc: the texture handle bound to unit u for the draw being set up (0 none) */
static u32 vk_up_bound_tex(u32 u) { return u < RSX_BE_MAX_TEXTURES && ((s_e2.tex_mask >> u) & 1u) ? s_e2.tex[u] : 0u; }
static void vk_eng_bind_vertex_textures(void* user, const u32* textures,
                                        const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user; (void)textures; (void)samplers;
    if (mask && !(s_e2.warned & 8u)) { VK_LOG("engine: vertex textures not supported yet\n"); s_e2.warned |= 8u; }
}
static void vk_eng_set_viewport(void* user, float x, float y, float w, float h)
{
    (void)user;
    { const float v[4] = { x, y, w, h }; VK_FD_BUMP(!s_e2.have_vp || memcmp(s_e2.vp, v, sizeof v)); }   /* (fastdraw) */
    s_e2.vp[0] = x; s_e2.vp[1] = y; s_e2.vp[2] = w; s_e2.vp[3] = h; s_e2.have_vp = 1;
}
static void vk_eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    VK_FD_BUMP(!s_e2.have_sc || s_e2.sc[0] != x || s_e2.sc[1] != y || s_e2.sc[2] != w || s_e2.sc[3] != h);   /* (fastdraw) */
    s_e2.sc[0] = x; s_e2.sc[1] = y; s_e2.sc[2] = w; s_e2.sc[3] = h; s_e2.have_sc = 1;
}
/* [wide] rsx_draw_backend.set_hud, installed only while s_wide.on (the draw
 * engine's PS3_ASPECT_HUD_AFTER logic): before each draw, 1 = the title's HUD
 * (kept 16:9 in the middle), 2 / 0 = fills the wide picture; before a present
 * that drew, 3 = a frame of overlay alone (black bars beside its 16:9), 4 =
 * a 3D frame. The bars stay as the last drawing frame left them, so the host
 * clock's repeat presents of it keep them. */
static void vk_eng_set_hud(void* user, int hud, u32 target_w)
{
    (void)user; (void)target_w;
    if (hud >= 3) { s_wide.bars = s_wide.on && hud == 3; return; }
    VK_FD_BUMP(s_wide.pin != (s_wide.on && hud == 1));   /* (fastdraw) */
    s_wide.pin = s_wide.on && hud == 1;
}
static void vk_eng_set_stencil_ref(void* user, u32 ref) { (void)user; VK_FD_BUMP(ref != s_e2.stencil_ref); s_e2.stencil_ref = ref; }
/* POLYGON_OFFSET: `constant` in units of the guest depth's resolution
 * (2^-24, D24). The depth image is D32_SFLOAT, whose constant unit is
 * 2^(e-23) for the primitive's largest exponent e: the same 2^-24 for depths
 * in [0.5, 1), half that per octave below. */
static void vk_eng_set_depth_bias(void* user, float constant, float slope)
{ (void)user;
  VK_FD_BUMP(memcmp(&s_e2.bias_const, &constant, sizeof constant) || memcmp(&s_e2.bias_slope, &slope, sizeof slope));   /* (fastdraw) */
  s_e2.bias_const = constant; s_e2.bias_slope = slope; }
/* ZMIN_MAX_CONTROL: 1 = clamp depth to the viewport range instead of
 * clipping at the near/far planes (needs the depthClamp feature). */
static void vk_eng_set_depth_clamp(void* user, int clamp) { (void)user; VK_FD_BUMP(clamp != s_e2.depth_clamp); s_e2.depth_clamp = clamp; }

static VkFramebuffer vk_eng_framebuffer(VkRenderPass rp, const u32* rt, u32 n, VkImageView dview,
                                        u32 dkey, u32 w, u32 h)
{
    u32 key[RSX_BE_MAX_COLOR_TARGETS + 1] = { 0 };
    for (u32 i = 0; i < n; i++) key[i] = rt[i];
    key[RSX_BE_MAX_COLOR_TARGETS] = dkey;
    /* (rsx3) consecutive draws nearly always share their targets: the last hit first */
    static u32 last;
    if (last < s_e2.fb_count && !memcmp(s_e2.fb[last].key, key, sizeof key)) return s_e2.fb[last].fb;
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (!memcmp(s_e2.fb[i].key, key, sizeof key)) { last = i; return s_e2.fb[i].fb; }
    if (s_e2.fb_count >= VK_ENG_FB_CACHE) {
        rsx_lim_event(RSX_LIM_VK_FB, 1, "framebuffer cache full: every framebuffer dropped and made again");
        vk_eng_drop_framebuffers();
    }
    VkImageView views[RSX_BE_MAX_COLOR_TARGETS + 1];
    for (u32 i = 0; i < n; i++) views[i] = s_eobj[rt[i]].im.view;
    views[n] = dview;
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = rp, .attachmentCount = n + 1, .pAttachments = views,
                                    .width = w, .height = h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    memcpy(s_e2.fb[s_e2.fb_count].key, key, sizeof key);
    s_e2.fb[s_e2.fb_count++].fb = fb;
    return fb;
}

/* Depth when the draw names no zeta: one scratch image, grown as needed and
 * cleared to the far plane when (re)created. Key 0xFFFFFFFF in the cache. */
static VkImageView vk_eng_scratch_depth(u32 w, u32 h)
{
    if (s_e2.scratch_depth.view && s_e2.scratch_w >= w && s_e2.scratch_h >= h)
        return s_e2.scratch_depth.view;
    vk_eng_drop_framebuffers();
    vk_destroy_image(&s_e2.scratch_depth);
    if (vk_create_image(&s_e2.scratch_depth, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_DS_ASPECT) || vk_begin())
        return VK_NULL_HANDLE;
    vk_barrier_image(s_e2.scratch_depth.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { VK_DS_ASPECT, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_e2.scratch_depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_submit_and_wait()) return VK_NULL_HANDLE;
    s_e2.scratch_w = w; s_e2.scratch_h = h;
    return s_e2.scratch_depth.view;
}

static int vk_eng_ensure_indices(VkDeviceSize bytes)
{
    if (s_e2.indices.buf && s_e2.indices.size >= bytes) return 0;
    VkDeviceSize size = s_e2.indices.size ? s_e2.indices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_e2.indices);
    if (vk_create_host_buffer(&s_e2.indices, size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return -1;
    return s_e2.indices.coherent ? 0 : -1;
}

/* A BORDER wrap (code 4) with the unit's SET_TEXTURE_BORDER_COLOR as
 * rsx_be_sampler_desc.border says it (the Metal backend's rule): 0 keeps
 * transparent black, 1 and 2 become the codes 9 and 10 (border opaque black,
 * opaque white), 3 -- a colour no core Vulkan border can say -- clamps to the
 * edge texel instead. The result is still one nibble, so it keys the sampler
 * where the raw code did. Every other wrap passes through unchanged.
 * (GitHub #134) inFAMOUS 2's Bink movies sample their U and V planes (B8,
 * half size) with BORDER on S and T and a 0x80808080 border, neutral chroma.
 * Read as transparent black, a filtered tap past the edge pulled U and V
 * towards 0, which the YUV combine turns green: the green line along the
 * top and the right of every FMV. */
static u32 vk_eng_wrap_border(u32 w, u8 border)
{
    w &= 0xFu;
    if (w != 4u) return w;
    switch (border & 3u) {
    case 1:  return 9u;
    case 2:  return 10u;
    case 3:  return 3u;
    default: return 4u;
    }
}

/* rsx_be_sampler_desc is the registers decoded the D3D12 way; the wrap codes
 * stay the guest's 1..8, which vk_gcm_wrap already translates (after
 * vk_eng_wrap_border has applied the border colour to code 4). */
static VkSampler vk_eng_sampler(const rsx_be_sampler_desc* d)
{
    u32 lo, hi;
    const u32 ws = vk_eng_wrap_border(d->wrap_s, d->border);
    const u32 wt = vk_eng_wrap_border(d->wrap_t, d->border);
    const u32 wr = vk_eng_wrap_border(d->wrap_r, d->border);
    memcpy(&lo, &d->min_lod, 4); memcpy(&hi, &d->max_lod, 4);
    /* [postfx] PS3RECOMP_ANISO: only a linear minification through mipmaps */
    const u32 aniso = (u32)vk_postfx_sampler_aniso(d->min_linear, d->mip_present) & 0x1Fu;
    /* [aa] PS3RECOMP_ENG_LOD_BIAS=1 (read once): the guest's own LOD bias
     * (SET_TEXTURE_FILTER [12:0]) on mipmapped samplers, in 1/32 steps,
     * within the device's limit; unset/0 = none, as before (key bits 53+ 0) */
    static int lodb = -1; static float lodb_max;
    if (__builtin_expect(lodb < 0, 0)) {
        const char* e = getenv("PS3RECOMP_ENG_LOD_BIAS");
        VkPhysicalDeviceProperties pp; pvkGetPhysicalDeviceProperties(s_vk.phys, &pp);
        lodb_max = pp.limits.maxSamplerLodBias;
        lodb = e && e[0] == '1';
        if (lodb) VK_LOG("[aa] the guest's texture LOD bias applied (PS3RECOMP_ENG_LOD_BIAS; device limit %.1f)\n",
                         (double)lodb_max);
    }
    float bias = (lodb && d->mip_present) ? d->lod_bias : 0.0f;
    /* [up] FSR 2 / DLSS: textures are sampled for the window's size, not the render size, so the
     * temporal upscaler gets the detail to resolve: log2(render / display) - 1 (DLSS guide 3.5, AMD's
     * FSR 2 the same), -1.58 at 67%. Mipmapped samplers only (screen targets have none).
     * PS3RECOMP_UP_MIP_BIAS=<value> overrides it, =off turns it off (test switches). */
    static float ub;
    if (__builtin_expect(!s_ub_init, 0)) {         /* [live] s_ub_init = 0 after a change */
        s_ub_init = 1; ub = 0.0f;
        const int temporal = s_up.on && (vk_postfx_upscaler() == 1 || vk_dlss_active());
        const char* o = getenv("PS3RECOMP_UP_MIP_BIAS");
        if (temporal && s_up.w) {
            const double rw = (double)vk_res_px_x(s_res.gw ? s_res.gw : 1280u);   /* (ui1) x's scale (a wide picture's) */
            ub = (float)(log2(rw / (double)s_up.w) - 1.0);
        }
        if (o && *o) ub = !strcmp(o, "off") ? 0.0f : strtof(o, NULL);
        if (ub != 0.0f) VK_LOG("[up] texture mip bias %.2f for the temporal upscaler (PS3RECOMP_UP_MIP_BIAS)\n", (double)ub);
    }
    if (d->mip_present) bias += ub;
    if (bias > lodb_max) bias = lodb_max;
    if (bias < -lodb_max) bias = -lodb_max;
    const int bias32 = (int)(bias * 32.0f);
    const u64 key = (u64)d->min_linear | ((u64)d->mag_linear << 1) | ((u64)d->mip_linear << 2)
                  | ((u64)d->mip_present << 3) | ((u64)ws << 4)
                  | ((u64)wt << 8) | ((u64)wr << 12)
                  | ((u64)(lo >> 16) << 16) | ((u64)(hi >> 16) << 32)
                  | ((u64)aniso << 48)     /* [postfx] a new level keys new samplers */
                  | ((u64)((u32)bias32 & 0x7FFu) << 53);   /* [aa] */
    if (__builtin_expect(g_eng_bst_on != 0, 0) && g_eng_bst_t) {   /* (fastdraw) DELTA_STATS=2: the search's length */
        u32 i = 0; while (i < s_esamp_count && s_esamp[i].key != key) i++;
        g_eng_bsamp[g_eng_bst_path][0]++; g_eng_bsamp[g_eng_bst_path][1] += i < s_esamp_count ? i + 1u : s_esamp_count;
    }
    for (u32 i = 0; i < s_esamp_count; i++) if (s_esamp[i].key == key) return s_esamp[i].s;
    if (s_esamp_count >= VK_ENG_SAMP_CACHE) {
        rsx_lim_event(RSX_LIM_VK_SAMP, 0, "sampler table full: the default sampler (wrong filter/wrap) is used");
        return s_vk.sampler;
    }
    rsx_lim_cap(RSX_LIM_VK_SAMP, VK_ENG_SAMP_CACHE); rsx_lim_use(RSX_LIM_VK_SAMP, s_esamp_count + 1u);
    float min_lod = d->min_lod, max_lod = d->mip_present ? d->max_lod : d->min_lod;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = d->mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = d->min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = d->mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(ws), .addressModeV = vk_gcm_wrap(wt),
        .addressModeW = vk_gcm_wrap(wr),
        .minLod = min_lod, .maxLod = max_lod, .mipLodBias = (float)bias32 / 32.0f,   /* [aa] 0 unless asked */
        .anisotropyEnable = aniso > 1 ? VK_TRUE : VK_FALSE, .maxAnisotropy = aniso > 1 ? (float)aniso : 1.0f,
        /* one border colour per sampler: the axes share d->border */
        .borderColor = (ws == 10u || wt == 10u || wr == 10u) ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                     : (ws == 9u  || wt == 9u  || wr == 9u)  ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                                             : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK };
    VkSampler smp;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return s_vk.sampler;
    s_esamp[s_esamp_count].key = key;
    s_esamp[s_esamp_count++].s = smp;
    return smp;
}

/* The view a bound engine handle samples through: an uploaded texture, a
 * colour target (bound directly when surface_view was not asked), or a view. */
static VkImageView vk_eng_sample_view(u32 handle)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return VK_NULL_HANDLE;
    const vk_eng_obj* o = &s_eobj[handle];
    return (o->kind == VK_ENG_TEXTURE || o->kind == VK_ENG_COLOR || o->kind == VK_ENG_VIEW)
               ? o->im.view : VK_NULL_HANDLE;
}

static void vk_eng_write_descriptors_to(VkDescriptorSet set, VkBuffer ubuf, VkDeviceSize ubase);
static void vk_eng_write_descriptors(void)
{
    vk_eng_write_descriptors_to(s_g.set, s_g.ubo.buf, 0);
}
/* The guest set layout's four bindings, with the constant file at `ubase` of
 * `ubuf` (the shared UBO at 0, or a draw's copy in the batch's arena). */
/* 1x1 black stand-ins of the other view types: a unit declared TextureCube or
 * Texture3D must be given a view of that type even when nothing usable is
 * bound -- a 2D view there is undefined, and on this driver it read as NaN. */
static vk_image s_dummy_cube, s_dummy_vol;
static VkImageView vk_eng_dummy_view(int vol)
{
    vk_image* im = vol ? &s_dummy_vol : &s_dummy_cube;
    if (im->view) return im->view;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = vol ? 0 : VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
        .imageType = vol ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { 1, 1, 1 }, .mipLevels = 1,
        .arrayLayers = vol ? 1u : 6u, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req; u32 type;
    if (pvkCreateImage(s_vk.device, &ici, NULL, &im->img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, im->img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    if (pvkAllocateMemory(s_vk.device, &mai, NULL, &im->mem) != VK_SUCCESS ||
        pvkBindImageMemory(s_vk.device, im->img, im->mem, 0) != VK_SUCCESS) goto fail;
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = vol ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_CUBE,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, vol ? 1u : 6u } };
    if (pvkCreateImageView(s_vk.device, &vci, NULL, &im->view) != VK_SUCCESS) goto fail;
    if (vk_begin()) goto fail;
    vk_barrier_image(im->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS };
    pvkCmdClearColorImage(s_vk.cmd, im->img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &r);
    if (!s_batch.recording && vk_submit_and_wait()) goto fail;
    return im->view;
fail:
    VK_LOG("engine: could not make the 1x1 %s stand-in\n", vol ? "volume" : "cube");
    vk_destroy_image(im);
    return s_vk.dummy.view;
}

/* What the bound program samples per unit: views and samplers. */
static void vk_eng_image_infos(VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], VkDescriptorImageInfo si[RSX_MAX_TEXTURES])
{
    /* What the bound program declares per unit (vk_eng_decl_mask): the view
     * handed over must be of that type -- a cube for TextureCube (the bound
     * cube, else the stand-in), a volume for Texture3D (the bound one, else
     * the stand-in), and never a cube or a volume where a 2D texture is read. */
    const vk_eng_pipe* EP = (s_e2.pipeline && s_e2.pipeline <= VK_ENG_MAX_PIPE) ? &s_epipe[s_e2.pipeline - 1] : NULL;
    const u32 cube_mask = EP ? EP->cube_mask : 0u, vol_mask = EP ? EP->vol_mask : 0u;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const u32 h = ((s_e2.tex_mask >> u) & 1u) ? s_e2.tex[u] : 0u;
        VkImageView v = h ? vk_eng_sample_view(h) : VK_NULL_HANDLE;
        const int is_cube = h && h < VK_ENG_MAX_OBJ && s_eobj[h].kind == VK_ENG_TEXTURE && s_eobj[h].faces == 6;
        const int is_vol  = h && h < VK_ENG_MAX_OBJ && s_eobj[h].kind == VK_ENG_TEXTURE && s_eobj[h].depth > 1;
        if ((cube_mask >> u) & 1u) {
            if (!v || !is_cube) {
                /* Reported once per unit and cause (2026-11-14: the lighting
                 * composite's ambient cube on unit 8 read as this black cube
                 * leaves every unlit pixel at RGB 0; the draw engine's
                 * "cube unit ... shares its address" line names the lookup).
                 * Since v0.5.5 the engine binds the guest cube there; only the
                 * first case is reported. */
                static int said;   /* one line a session (v0.5.5: quiet by default) */
                if (!said) { said = 1;
                    if (h && v) VK_LOG("engine: unit %u reads a cube but h%u is a %ux%u 2D image: 1x1 black cube instead\n",
                                       u, h, h < VK_ENG_MAX_OBJ ? s_eobj[h].w : 0u, h < VK_ENG_MAX_OBJ ? s_eobj[h].h : 0u);
                    else VK_LOG("engine: unit %u reads a cube but %s: 1x1 black cube instead\n",
                                u, !h ? "no texture is bound" : "the bound texture has no view"); }
                v = vk_eng_dummy_view(0);
            }
        }
        else if ((vol_mask >> u) & 1u) {
            if (v && !is_vol) { static int said; if (said++ < 4)
                VK_LOG("engine: unit %u reads a volume but a %ux%u 2D texture is bound (compressed volume?): black stand-in\n",
                       u, s_eobj[h].w, s_eobj[h].h); }
            if (!v || !is_vol) v = vk_eng_dummy_view(1);
        }
        else if (is_cube || is_vol) v = VK_NULL_HANDLE; /* a cube or volume where 2D is read: the 2D stand-in */
        VkSampler smp = v ? vk_eng_sampler(&s_e2.samp[u]) : s_vk.sampler;
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, v ? v : s_vk.dummy.view, VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
}
/* The guest set layout's four bindings: the constant blocks of `ubuf` (their
 * offsets are dynamic: the vertex file at the bind's first offset, the pixel
 * constants at its second) and the units' views and samplers. */
static void vk_eng_write_set(VkDescriptorSet set, VkBuffer ubuf,
                             const VkDescriptorImageInfo* ii, const VkDescriptorImageInfo* si)
{
    VkDescriptorBufferInfo bi[2] = {
        { ubuf, 0, s_e2.vs_bytes ? s_e2.vs_bytes : 16u },
        { ubuf, 0, s_e2.ps_bytes ? s_e2.ps_bytes : 16u },
    };
    VkWriteDescriptorSet w[4] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si },
    };
    pvkUpdateDescriptorSets(s_vk.device, 4, w, 0, NULL);
}
static void vk_eng_write_descriptors_to(VkDescriptorSet set, VkBuffer ubuf, VkDeviceSize ubase)
{
    (void)ubase;
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    vk_eng_image_infos(ii, si);
    vk_eng_write_set(set, ubuf, ii, si);
}

/* Batched draws' descriptor sets, reused: with the constant offsets dynamic, a
 * set is only its constant buffer, the two block sizes and the sixteen units'
 * views and samplers, and runs of draws share all of those (a building's
 * windows, a street of one material). Allocating and writing a set per draw
 * was ~6000 vkAllocateDescriptorSets + vkUpdateDescriptorSets (34 descriptors
 * each) a frame in the Empire City skyline. The table holds sets of the open
 * batch's pool only: a pool reset (vk_batch_completed) or a slot swap
 * (vk_fif_advance) moves s_dset_gen on and empties it. Views do not die while
 * a batch records (vk_destroy_image defers to its completion), so a key's
 * view handles name live views. PS3RECOMP_VK_DSET_REUSE=0: a set per draw. */
typedef struct {
    VkBuffer    ubuf;
    u32         vs, ps;
    VkImageView v[RSX_MAX_TEXTURES];
    VkSampler   smp[RSX_MAX_TEXTURES];
} vk_dset_key;
#define VK_DSET_CACHE 4096u
static struct { u32 gen; vk_dset_key key; VkDescriptorSet set; } s_dset_tab[VK_DSET_CACHE];
static u32 s_dset_gen = 1;
static unsigned long long s_dset_hit, s_dset_miss;
/* (r8) R5, PS3RECOMP_ENG_R8 bit 1 (default off; live through PS3_LIVEAB, taken at the next frame): the sets kept
 * across frames. Off, the table above is the open batch's pool's and empties with every pool reset or slot swap
 * (s_dset_gen): on the street ~600 sets a frame were allocated and written again (vkAllocateDescriptorSets +
 * vkUpdateDescriptorSets of 34 descriptors, ~0.75 us each) for the same views, samplers and blocks as the frame
 * before. On, each frame-in-flight slot keeps its own table (s_r5tab) of sets from its own pool, which is no longer
 * reset at each completion (vk_batch_completed) but only past VK_R5_RESET sets; the table's generation
 * (s_r5s[slot].gen, from s_r5_genc: never a value s_dset_gen takes) moves only with such a reset or when a buffer
 * or sampler a set names was destroyed (s_vkill). Why it is exact:
 *  - a set is written once, at its allocation, and never updated again; its key is everything written into it
 *    (the uniform buffer and the two block sizes, the sixteen views and samplers as vk_eng_image_infos chose them)
 *    plus each unit's image serial, so a key match is a set with the same descriptors of the same live objects;
 *  - a slot's sets are bound only by that slot's command buffer (lookups use the active slot's table; the
 *    memos m / dsm compare the generation, distinct per slot), and a slot records only after its previous
 *    submission completed (vk_fif_advance waits for its fence; a mid-frame flush waits too): no set is reset or
 *    freed while a pending command buffer uses it (the reset is in vk_batch_completed, after the wait);
 *  - a view dies only through vk_destroy_image_real (deferred until no frame uses it), and every path that lets go
 *    of a view clears its vk_image (serial 0; a new object or view starts at 0 too): a new view that got a dead
 *    one's handle value gets a new serial, so it never meets a set made for the dead one (one view a frame dies on
 *    the street; giving the tables up for it, the first try, kept nothing). A pooled image (vk_destroy_image_now's
 *    recycling) keeps its view and serial: a set naming it samples whatever the image now holds, as a new set would.
 *    The uniform arena kept sets name is marked (vk_buffer.r5ref): its destruction (arena growth) bumps s_vkill, and
 *    a table whose kill mark is older is given up before its next lookup; samplers die only at shutdown (s_vkill).
 * The arena epoch s_dset_gen (constant windows, the fast-draw token) moves as before. */
#define VK_R5_N 8192u
typedef struct { u32 gen, born; vk_dset_key key; u32 ser[RSX_MAX_TEXTURES]; VkDescriptorSet set; } vk_r5_ent;
static vk_r5_ent s_r5tab[VK_FIF_MAX][VK_R5_N];
/* (r8) R5's check, PS3RECOMP_ENG_R8_CHECK=<n> (with bit 1 on; default 0 = off): on every n-th frame the first draw
 * that binds a KEPT set made in an earlier frame (a table or memo hit) is captured as recorded -- the pass, the
 * pipeline, the set and its dynamic offsets, the vertex / index buffers and offsets, viewport, scissor, stencil
 * reference, depth bias, the indexed draw -- together with a twin set allocated and written now from the same views,
 * samplers and blocks (what the per-frame table would have bound). At the frame's end (the present, no pass open) the
 * draw is repeated twice into scratch targets of the pass's formats and size (colour 0, depth 1.0, stencil 0 before),
 * once with each set; after the submit (the next frame's start: a device wait) colour, depth and stencil are read
 * back and compared byte for byte ([r8-check] lines). Only draws of the engine's own passes without signed blend,
 * input attachments or target copies are taken. */
#define VK_R5C_MAX 2u
static VkDescriptorSet vk_batch_alloc_set(void);
typedef struct {
    VkRenderPass rp; u32 w, h, k;
    VkPipeline pipe; VkDescriptorSet set[2]; u32 dyn[2];
    VkBuffer vb, ib; VkDeviceSize vo, io;
    VkViewport vp; VkRect2D sc; u32 sref; int bias; float bc, bs;
    u32 icount, ifirst; int32_t vofs;
} vk_r5c_cap;
typedef struct {
    u32 k, w, h;
    VkImage img[2][RSX_BE_MAX_COLOR_TARGETS + 1]; VkDeviceMemory mem[2][RSX_BE_MAX_COLOR_TARGETS + 1];
    VkImageView view[2][RSX_BE_MAX_COLOR_TARGETS + 1]; VkFramebuffer fb[2];
    VkDeviceSize off[2], bytes;
} vk_r5c_job;
static struct {
    int every;                              /* -1 unread, 0 off */
    VkDescriptorSet arm, fresh;             /* the kept set the next draw record is captured with, its twin */
    vk_r5c_cap cap[VK_R5C_MAX]; u32 ncap;
    vk_r5c_job job[VK_R5C_MAX]; u32 njob; int recorded;
    VkBuffer buf; VkDeviceMemory bmem; void* ptr; VkDeviceSize bcap, used;
    unsigned long long runs, bytes, diff, cov, skipped, failed;
} s_r5c = { .every = -1 };
static int vk_r5c_want(void)
{
#ifndef R8_CHECK
    return 0;                               /* (r8) a check build only: no capture site here */
#endif
    if (__builtin_expect(s_r5c.every < 0, 0)) { const char* e = getenv("PS3RECOMP_ENG_R8_CHECK"); s_r5c.every = e ? atoi(e) : 0; }
    return s_r5c.every > 0 && s_r5_fno % (u32)s_r5c.every == 0 && !s_r5c.arm && !s_r5c.recorded && s_r5c.ncap < VK_R5C_MAX;
}
/* a kept set made before this frame is about to be bound: arm the capture with a twin written now */
static void vk_r5c_arm(VkDescriptorSet kept, VkBuffer ubuf, const VkDescriptorImageInfo* ii, const VkDescriptorImageInfo* si)
{
    VkDescriptorSet tw = vk_batch_alloc_set();
    if (!tw) { s_r5c.failed++; return; }
    vk_eng_write_set(tw, ubuf, ii, si);
    s_r5c.arm = kept; s_r5c.fresh = tw;
}
static void vk_r5c_free_job(vk_r5c_job* j)
{
    for (int sd = 0; sd < 2; sd++) {
        if (j->fb[sd]) pvkDestroyFramebuffer(s_vk.device, j->fb[sd], NULL);
        for (u32 i = 0; i <= RSX_BE_MAX_COLOR_TARGETS; i++) {
            if (j->view[sd][i]) pvkDestroyImageView(s_vk.device, j->view[sd][i], NULL);
            if (j->img[sd][i]) pvkDestroyImage(s_vk.device, j->img[sd][i], NULL);
            if (j->mem[sd][i]) pvkFreeMemory(s_vk.device, j->mem[sd][i], NULL);
        }
    }
    memset(j, 0, sizeof *j);
}
static int vk_r5c_image(VkFormat fmt, u32 w, u32 h, int depth, VkImage* img, VkDeviceMemory* mem, VkImageView* view)
{
    VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
        .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                        : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) };
    if (pvkCreateImage(s_vk.device, &ici, NULL, img) != VK_SUCCESS) return -1;
    VkMemoryRequirements req; u32 type;
    pvkGetImageMemoryRequirements(s_vk.device, *img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) return -1;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type };
    if (pvkAllocateMemory(s_vk.device, &mai, NULL, mem) != VK_SUCCESS || pvkBindImageMemory(s_vk.device, *img, *mem, 0) != VK_SUCCESS)
        return -1;
    VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .subresourceRange = { depth ? VK_DS_ASPECT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    return pvkCreateImageView(s_vk.device, &vci, NULL, view) == VK_SUCCESS ? 0 : -1;
}
static void vk_r5c_barrier(VkCommandBuffer cb)
{
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
static void s_r5c_drop(void) { s_r5c.skipped += s_r5c.ncap; s_r5c.ncap = 0; s_r5c.arm = VK_NULL_HANDLE; }
/* the present, before postfx (the frame's command buffer, no pass open): record the repeats */
static void vk_r5c_replay(void)
{
    if (!s_r5c.ncap) return;
    VkCommandBuffer cb = s_vk.cmd;
    if (!s_r5c.buf) {                       /* the readback buffer, once: 256 MB host-visible, host-cached */
        s_r5c.bcap = 256ull << 20;
        VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = s_r5c.bcap,
                                   .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
        VkMemoryRequirements req; u32 type;
        const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        if (pvkCreateBuffer(s_vk.device, &bci, NULL, &s_r5c.buf) != VK_SUCCESS) { s_r5c.every = 0; s_r5c.ncap = 0; return; }
        pvkGetBufferMemoryRequirements(s_vk.device, s_r5c.buf, &req);
        mai.allocationSize = req.size;
        if ((vk_find_memory_type(req.memoryTypeBits, hv | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &type) &&
             vk_find_memory_type(req.memoryTypeBits, hv, &type)) ||
            (mai.memoryTypeIndex = type, pvkAllocateMemory(s_vk.device, &mai, NULL, &s_r5c.bmem)) != VK_SUCCESS ||
            pvkBindBufferMemory(s_vk.device, s_r5c.buf, s_r5c.bmem, 0) != VK_SUCCESS ||
            pvkMapMemory(s_vk.device, s_r5c.bmem, 0, VK_WHOLE_SIZE, 0, &s_r5c.ptr) != VK_SUCCESS) {
            VK_LOG("[r8-check] no readback buffer: check off\n"); s_r5c.every = 0; s_r5c.ncap = 0; return;
        }
    }
    s_r5c.used = 0; s_r5c.njob = 0;
    const VkFormat df = s_vk.depth_format;
    const int stencil = (VK_DS_ASPECT & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    for (u32 ci = 0; ci < s_r5c.ncap; ci++) {
        const vk_r5c_cap* r = &s_r5c.cap[ci];
        const u32 k = r->k, w = r->w, h = r->h;
        const VkDeviceSize side = (VkDeviceSize)w * h * (4u * k + 4u + (stencil ? 1u : 0u));
        if (s_r5c.used + 2u * side > s_r5c.bcap) { s_r5c.skipped++; continue; }
        vk_r5c_job* j = &s_r5c.job[s_r5c.njob];
        memset(j, 0, sizeof *j);
        j->k = k; j->w = w; j->h = h; j->bytes = side;
        int ok = 1;
        for (int sd = 0; sd < 2 && ok; sd++) {
            for (u32 i = 0; i <= k && ok; i++)
                ok = !vk_r5c_image(i < k ? VK_FORMAT_R8G8B8A8_UNORM : df, w, h, i == k, &j->img[sd][i], &j->mem[sd][i], &j->view[sd][i]);
            if (!ok) break;
            VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = r->rp,
                                            .attachmentCount = k + 1, .pAttachments = j->view[sd], .width = w, .height = h, .layers = 1 };
            ok = pvkCreateFramebuffer(s_vk.device, &fci, NULL, &j->fb[sd]) == VK_SUCCESS;
            j->off[sd] = s_r5c.used + (VkDeviceSize)sd * side;
        }
        if (!ok) { vk_r5c_free_job(j); s_r5c.failed++; continue; }
        s_r5c.used += 2u * side;
        VkImageMemoryBarrier ib[2 * (RSX_BE_MAX_COLOR_TARGETS + 1)]; u32 nb = 0;
        for (int sd = 0; sd < 2; sd++)
            for (u32 i = 0; i <= k; i++)
                ib[nb++] = (VkImageMemoryBarrier){ .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = j->img[sd][i],
                    .subresourceRange = { i < k ? VK_IMAGE_ASPECT_COLOR_BIT : VK_DS_ASPECT, 0, 1, 0, 1 } };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, nb, ib);
        const VkClearColorValue c0 = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
        const VkClearDepthStencilValue z1 = { 1.0f, 0 };
        for (int sd = 0; sd < 2; sd++)
            for (u32 i = 0; i <= k; i++) {
                const VkImageSubresourceRange rr = { i < k ? VK_IMAGE_ASPECT_COLOR_BIT : VK_DS_ASPECT, 0, 1, 0, 1 };
                if (i < k) pvkCmdClearColorImage(cb, j->img[sd][i], VK_IMAGE_LAYOUT_GENERAL, &c0, 1, &rr);
                else pvkCmdClearDepthStencilImage(cb, j->img[sd][i], VK_IMAGE_LAYOUT_GENERAL, &z1, 1, &rr);
            }
        vk_r5c_barrier(cb);
        for (int sd = 0; sd < 2; sd++) {    /* 0: the kept set, 1: its twin written this frame */
            const VkRenderPassBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = r->rp,
                                               .framebuffer = j->fb[sd], .renderArea = { { 0, 0 }, { w, h } } };
            pvkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
            pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r->pipe);
            pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout, 0, 1, &r->set[sd], 2, r->dyn);
            pvkCmdBindVertexBuffers(cb, 0, 1, &r->vb, &r->vo);
            pvkCmdBindIndexBuffer(cb, r->ib, r->io, VK_INDEX_TYPE_UINT32);
            pvkCmdSetViewport(cb, 0, 1, &r->vp);
            pvkCmdSetScissor(cb, 0, 1, &r->sc);
            pvkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, r->sref);
            if (r->bias) pvkCmdSetDepthBias(cb, r->bc, 0.0f, r->bs);
            pvkCmdDrawIndexed(cb, r->icount, 1, r->ifirst, r->vofs, 0);
            pvkCmdEndRenderPass(cb);
        }
        vk_r5c_barrier(cb);
        for (int sd = 0; sd < 2; sd++) {    /* read back: colour targets, depth, stencil */
            VkDeviceSize o = j->off[sd];
            for (u32 i = 0; i <= k; i++) {
                VkBufferImageCopy bc = { .bufferOffset = o, .imageSubresource = { i < k ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                                         .imageExtent = { w, h, 1 } };
                pvkCmdCopyImageToBuffer(cb, j->img[sd][i], VK_IMAGE_LAYOUT_GENERAL, s_r5c.buf, 1, &bc);
                o += (VkDeviceSize)w * h * 4u;
                if (i == k && stencil) {
                    bc.bufferOffset = o; bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
                    pvkCmdCopyImageToBuffer(cb, j->img[sd][i], VK_IMAGE_LAYOUT_GENERAL, s_r5c.buf, 1, &bc);
                    o += (VkDeviceSize)w * h;
                }
            }
        }
        vk_r5c_barrier(cb);
        s_r5c.njob++;
    }
    s_r5c.ncap = 0;
    if (s_r5c.njob) s_r5c.recorded = 1;
}
/* the next frame's start (its command buffer was submitted): wait, compare, free */
static void vk_r5c_compare(void)
{
    if (!s_r5c.recorded) return;
    pvkDeviceWaitIdle(s_vk.device);
    unsigned long long diff = 0, bytes = 0, cov = 0;
    for (u32 ji = 0; ji < s_r5c.njob; ji++) {
        vk_r5c_job* j = &s_r5c.job[ji];
        const u8* a = (const u8*)s_r5c.ptr + j->off[0];
        const u8* b = (const u8*)s_r5c.ptr + j->off[1];
        for (VkDeviceSize i = 0; i < j->bytes; i++) diff += a[i] != b[i];
        const VkDeviceSize cbytes = (VkDeviceSize)j->w * j->h * 4u * j->k;
        for (VkDeviceSize i = 0; i < cbytes; i++) cov += a[i] != 0;
        const float* z = (const float*)(const void*)(a + cbytes);
        for (VkDeviceSize i = 0, nz = (VkDeviceSize)j->w * j->h; i < nz; i++) cov += z[i] != 1.0f;
        bytes += j->bytes;
        vk_r5c_free_job(j);
    }
    s_r5c.runs += s_r5c.njob; s_r5c.bytes += bytes; s_r5c.diff += diff; s_r5c.cov += cov;
    fprintf(stderr, "[r8-check] %u draws repeated with the kept set and a twin written now: %llu bytes compared, %llu differ;"
                    " drawn %llu bytes/texels; total %llu draws, %llu bytes, %llu differ, drawn %llu (skipped %llu, failed %llu)\n",
            s_r5c.njob, bytes, diff, cov, s_r5c.runs, s_r5c.bytes, s_r5c.diff, s_r5c.cov, s_r5c.skipped, s_r5c.failed);
    s_r5c.recorded = 0; s_r5c.njob = 0;
}
static struct rsx_draw_backend_sz2* s_sz2_be;   /* (sz2) non-NULL only when PS3_DBG_VK_SKIP is named (vk_sz2_install) */
static void vk_sz2_frame(void);
static int vk_r5_switch(void)
{
    const int lab = g_ps3_lab[PS3_LAB_R8];
    if (lab >= 0) return lab & 1;
    static int env = -1;
    if (env < 0) { const char* e = getenv("PS3RECOMP_ENG_R8"); env = e && *e ? (int)(strtol(e, NULL, 0) & 1) : 1; }   /* (mainperf) default on: rsx_draw_engine.c eng_r8 */
    return env;
}
static void vk_r5_frame(void)               /* the frame's mode; a switch on gives both slots fresh tables */
{
    vk_r5c_compare();                       /* (check) the repeats of the frame just submitted */
    s_r5c.arm = VK_NULL_HANDLE;
    const int was = s_r5_mode, now = vk_r5_switch();
    if (now && was != 1)
        for (u32 k = 0; k < vk_fif_nslots(); k++) { s_r5s[k].gen = ++s_r5_genc; s_r5s[k].kill = s_vkill; }   /* (rx1) the slots that exist */
    if (was < 0 || now != was)
        fprintf(stderr, "[RSX vulkan] (r8) descriptor sets kept across frames: %s (PS3RECOMP_ENG_R8 bit 1)\n", now ? "on" : "off");
    s_r5_mode = now;
    s_r5n[5]++; s_r5_fno++;
    static int stats = -1;
    if (stats < 0) { const char* l = getenv("PS3RECOMP_LIMITS"); stats = (l && *l && *l != '0') || getenv("PS3RECOMP_VK_R8_STATS"); }
    if (stats && s_r5n[5] >= 300) {
        const double f = (double)s_r5n[5];
        fprintf(stderr, "[r8-dset] %s: per frame: table hits %.1f, new sets %.1f, tables given up %.2f, pool resets %.3f,"
                        " pools kept at a completion %.2f; destroyed: views with a serial %.2f, other views %.2f,"
                        " buffers named %.2f, other buffers %.2f (%.0f frames)\n", s_r5_mode ? "on" : "off",
                s_r5n[0] / f, s_r5n[1] / f, s_r5n[2] / f, s_r5n[3] / f, s_r5n[4] / f,
                s_r5kn[0] / f, s_r5kn[1] / f, s_r5kn[2] / f, s_r5kn[3] / f, f);
        memset(s_r5n, 0, sizeof s_r5n); memset(s_r5kn, 0, sizeof s_r5kn);
    }
}
static VkDescriptorSet vk_batch_alloc_set(void);
/* (budget) PS3RECOMP_VK_DSM_BIG (default on; PS3RECOMP_DRAWFAST bit 8192 in the in-run A/B): the memo of recent
 * sets had 512 one-way slots for every material of a frame. At m08 45% of its lookups found another material in the
 * slot and 17% a set of the other frame-in-flight slot's table (the kept tables, r8), only 38% the set -- the rest
 * built the views, samplers and key and probed the table (vk_eng_batch_set + vk_eng_image_infos ~3.6% of rsx_exec).
 * Now 4,096 slots per frame-in-flight slot. Same entries, same checks (FASTDRAW_VERIFY's set-memo check). */
#define VK_DSM_BIG 4096u
static int s_vk_dsm_big = -1;
static inline int vk_dsm_big_on(void)
{
    const int lab = g_ps3_lab[PS3_LAB_DRAWFAST];
    if (__builtin_expect(lab >= 0, 0)) return (lab & 8192) != 0;
    if (__builtin_expect(s_vk_dsm_big < 0, 0)) { const char* e = getenv("PS3RECOMP_VK_DSM_BIG"); s_vk_dsm_big = !(e && *e == '0'); }
    return s_vk_dsm_big;
}
/* ... and a remembered set no longer dies at ANY object's release (s_eobj_gen moves ~3 times a frame, so no set
 * outlived its frame): it holds while none of the objects its units name was released -- their release counters
 * (s_eobj_sg) as they were when the set was made. */
static inline int vk_dsm_alive(u32 obj_gen, int sg_ok, u32 mask, const u32* tex, const u32* sg)
{
    if (obj_gen == s_eobj_gen) return 1;
    if (!sg_ok || !vk_dsm_big_on()) return 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
        if (((mask >> u) & 1u) && __atomic_load_n(&s_eobj_sg[tex[u]], __ATOMIC_ACQUIRE) != sg[u]) return 0;
    return 1;
}
static VkDescriptorSet vk_eng_batch_set(VkBuffer ubuf)
{
    static int reuse = -1;
    if (reuse < 0) { const char* e = getenv("PS3RECOMP_VK_DSET_REUSE"); reuse = !(e && e[0] == '0'); }
    /* PS3RECOMP_VK_DSET_MEMO (default 1; 0 = off): the previous draw's set
     * again when everything it was made from is unchanged -- the units'
     * handles and sampler states, the pipeline (its cube / volume masks), the
     * block sizes, the buffer, the anisotropy setting, no object or image
     * destroyed since (s_eobj_gen) and the same set table (s_dset_gen).
     * Building the sixteen views and samplers and the table key per draw was
     * ~4% of the RSX thread. */
    static int memo_on = -1;
    if (memo_on < 0) { const char* e = getenv("PS3RECOMP_VK_DSET_MEMO"); memo_on = !(e && e[0] == '0'); }
    typedef struct {
        int valid, aniso;
        u32 obj_gen, dset_gen, pipeline, tex_mask, vs, ps;
        u32 born;                           /* (r8) R5: the frame the set was written in (its check) */
        VkBuffer ubuf;
        u32 tex[RSX_MAX_TEXTURES];
        rsx_be_sampler_desc samp[RSX_MAX_TEXTURES];
        VkDescriptorSet set;
        int sg_ok; u32 sg[RSX_MAX_TEXTURES];   /* (budget) the units' objects' release counters (vk_dsm_alive) */
    } vk_dsm;
    static vk_dsm m;
    /* (fastdraw) PS3RECOMP_FASTDRAW2: the sets of recent draws by what they
     * were made from, as m holds the last one (the same fields, the same
     * rules): a draw that brings back a material of a few draws before --
     * a texture change at the dock, 55% of them found the set in the table --
     * takes its set without building the sixteen views and samplers and the
     * table key. VERIFY builds them anyway and compares the key. */
#define VK_DSM_N 512u
    static vk_dsm dsm[VK_DSM_BIG * VK_FIF_MAX];            /* (budget) PS3RECOMP_VK_DSM_BIG; off: the first VK_DSM_N */
    static vk_dset_key dsm_key[VK_DSM_BIG * VK_FIF_MAX];
    static u8 dsm_key_ok[VK_DSM_BIG * VK_FIF_MAX];
    const int memo = memo_on && reuse;
    /* (fastdraw) DELTA_STATS=2: the four steps' ticks and how the set was found */
    const int bs_on = __builtin_expect(g_eng_bst_on != 0, 0) && g_eng_bst_t;
    u64 bs_t = bs_on ? vk_fd_tsc() : 0;
#define VK_BSET(k) do { if (bs_on) { const u64 _t = vk_fd_tsc(); g_eng_bset[g_eng_bst_path][k] += _t - bs_t; bs_t = _t; } } while (0)
    const u32 m_vs = s_e2.vs_bytes ? s_e2.vs_bytes : 16u, m_ps = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
    const int m_aniso = memo ? vk_postfx_aniso() : 0;
    /* (r8) R5: the kept table of the active slot (given up first if an object it may name died), else the pool's */
    if (__builtin_expect(s_r5_mode < 0, 0)) vk_r5_frame();
    const int keep = s_r5_mode > 0 && reuse;
    if (keep && s_r5s[s_fif_cur].kill != s_vkill) {
        s_r5s[s_fif_cur].kill = s_vkill; s_r5s[s_fif_cur].gen = ++s_r5_genc; s_r5n[2]++;
    }
    const u32 tg = keep ? s_r5s[s_fif_cur].gen : s_dset_gen;
    if (memo && m.valid && vk_dsm_alive(m.obj_gen, m.sg_ok, m.tex_mask, m.tex, m.sg) && m.dset_gen == tg && m.ubuf == ubuf &&
        m.vs == m_vs && m.ps == m_ps && m.pipeline == s_e2.pipeline && m.tex_mask == s_e2.tex_mask &&
        m.aniso == m_aniso && !memcmp(m.tex, s_e2.tex, sizeof m.tex)) {
        int same = 1;
        for (u32 u = 0; u < RSX_MAX_TEXTURES && same; u++)
            if (((s_e2.tex_mask >> u) & 1u) && memcmp(&m.samp[u], &s_e2.samp[u], sizeof m.samp[u])) same = 0;
        if (same) {
            s_dset_hit++; VK_BSET(0); if (bs_on) g_eng_bsetn[g_eng_bst_path][0]++;
            if (__builtin_expect(keep && m.born != s_r5_fno, 0) && vk_r5c_want()) {   /* (r8) R5 check */
                VkDescriptorImageInfo cii[RSX_MAX_TEXTURES], csi[RSX_MAX_TEXTURES];
                vk_eng_image_infos(cii, csi); vk_r5c_arm(m.set, ubuf, cii, csi);
            }
            return m.set;
        }
    }
    /* (fastdraw) the memo of recent sets: the slot from the units' handles */
    const int two = memo && s_fdb.two > 0;
    u32 dslot = 0;
    int dsm_vchk = 0;   /* VERIFY: the slot's set is to be checked against the key built below */
    if (two) {
        u64 dh = 0x9E3779B97F4A7C15ull ^ ((u64)s_e2.pipeline << 32) ^ s_e2.tex_mask;
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
            if ((s_e2.tex_mask >> u) & 1u) dh = (dh ^ s_e2.tex[u]) * 0x100000001B3ull;
        dh ^= dh >> 31;
        if (vk_dsm_big_on()) dslot = ((u32)dh & (VK_DSM_BIG - 1u)) + ((keep && s_fif_cur < VK_FIF_MAX) ? s_fif_cur * VK_DSM_BIG : 0u);
        else dslot = (u32)dh & (VK_DSM_N - 1u);
        g_eng_fd2[1]++;
        const vk_dsm* d = &dsm[dslot];
        if (d->valid && vk_dsm_alive(d->obj_gen, d->sg_ok, d->tex_mask, d->tex, d->sg) && d->dset_gen == tg && d->ubuf == ubuf &&
            d->vs == m_vs && d->ps == m_ps && d->pipeline == s_e2.pipeline && d->tex_mask == s_e2.tex_mask &&
            d->aniso == m_aniso && !memcmp(d->tex, s_e2.tex, sizeof d->tex)) {
            int same = 1;
            for (u32 u = 0; u < RSX_MAX_TEXTURES && same; u++)
                if (((s_e2.tex_mask >> u) & 1u) && memcmp(&d->samp[u], &s_e2.samp[u], sizeof d->samp[u])) same = 0;
            if (same && s_fdb.verify && dsm_key_ok[dslot]) dsm_vchk = 1;
            else if (same) {
                m = *d;                                 /* the last set again is this one */
                s_dset_hit++; g_eng_fd2[0]++;
                VK_BSET(0); if (bs_on) g_eng_bsetn[g_eng_bst_path][0]++;
                if (__builtin_expect(keep && d->born != s_r5_fno, 0) && vk_r5c_want()) {   /* (r8) R5 check */
                    VkDescriptorImageInfo cii[RSX_MAX_TEXTURES], csi[RSX_MAX_TEXTURES];
                    vk_eng_image_infos(cii, csi); vk_r5c_arm(d->set, ubuf, cii, csi);
                }
                return d->set;
            }
        }
    }
    VK_BSET(0);
    m.valid = 0;
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    vk_eng_image_infos(ii, si);
    VK_BSET(1);
    if (memo) {   /* filled now; valid once the set below exists */
        m.obj_gen = s_eobj_gen; m.pipeline = s_e2.pipeline; m.tex_mask = s_e2.tex_mask;
        m.sg_ok = 1;   /* (budget) vk_dsm_alive: every unit names a live object */
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
            if (!((s_e2.tex_mask >> u) & 1u)) { m.sg[u] = 0; continue; }
            const u32 hh = s_e2.tex[u];
            if (!hh || hh >= VK_ENG_MAX_OBJ || s_eobj[hh].kind == VK_ENG_FREE) { m.sg_ok = 0; break; }
            m.sg[u] = __atomic_load_n(&s_eobj_sg[hh], __ATOMIC_ACQUIRE);
        }
        m.vs = m_vs; m.ps = m_ps; m.aniso = m_aniso; m.ubuf = ubuf;
        memcpy(m.tex, s_e2.tex, sizeof m.tex); memcpy(m.samp, s_e2.samp, sizeof m.samp);
    }
    if (!reuse) {
        VkDescriptorSet set = vk_batch_alloc_set();
        if (set) vk_eng_write_set(set, ubuf, ii, si);
        return set;
    }
    vk_dset_key k;
    memset(&k, 0, sizeof k);
    k.ubuf = ubuf;
    k.vs = s_e2.vs_bytes ? s_e2.vs_bytes : 16u;
    k.ps = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
    u64 h = 0xCBF29CE484222325ull ^ (u64)(uintptr_t)ubuf ^ ((u64)k.vs << 32) ^ k.ps;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        k.v[u] = ii[u].imageView; k.smp[u] = si[u].sampler;
        h = (h ^ (u64)(uintptr_t)k.v[u]) * 0x100000001B3ull;
        h = (h ^ (u64)(uintptr_t)k.smp[u]) * 0x100000001B3ull;
    }
    h ^= h >> 29;
    if (dsm_vchk) {   /* (fastdraw) VERIFY: the memo's set was made from this very key */
        g_eng_fd2[2]++;
        if (memcmp(&dsm_key[dslot], &k, sizeof k)) {
            g_eng_fd2[3]++;
            static u32 nd;
            if (nd++ < 64u || !(nd & 1023u))
                fprintf(stderr, "[fastdraw-verify] set memo #%u: the set of recent draws was made from other views or samplers\n", nd);
        } else if (memo) {
            g_eng_fd2[0]++;   /* the memo was right: what it would have handed over, by the table's path below */
        }
    }
    if (keep) {   /* (r8) R5: the same steps on the slot's kept table */
        /* each unit's view by its image's serial too (0: a stand-in view, never destroyed): a dead view's handle
         * value given to a new view never matches a set made for the dead one */
        u32 ser[RSX_MAX_TEXTURES];
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
            const u32 hh = ((s_e2.tex_mask >> u) & 1u) ? s_e2.tex[u] : 0u;
            vk_image* const im = (hh && hh < VK_ENG_MAX_OBJ && ii[u].imageView && ii[u].imageView == vk_eng_sample_view(hh))
                               ? &s_eobj[hh].im : NULL;
            if (im && !im->r5ser) { im->r5ser = s_r5ser_next++; if (!s_r5ser_next) s_r5ser_next = 1u; }
            ser[u] = im ? im->r5ser : 0u;
        }
        vk_r5_ent* const te = &s_r5tab[s_fif_cur][(u32)(h ^ (h >> 23)) & (VK_R5_N - 1u)];
        if (te->gen == tg && !memcmp(&te->key, &k, sizeof k) && !memcmp(te->ser, ser, sizeof ser)) {
            s_dset_hit++; s_r5n[0]++;
            if (__builtin_expect(te->born != s_r5_fno, 0) && vk_r5c_want()) vk_r5c_arm(te->set, ubuf, ii, si);   /* (r8) check */
            if (memo) { m.set = te->set; m.dset_gen = tg; m.valid = m.obj_gen == s_eobj_gen; m.born = te->born; }
            if (two && m.valid) {
                dsm[dslot] = m;
                if (s_fdb.verify) { dsm_key[dslot] = k; dsm_key_ok[dslot] = 1; } else dsm_key_ok[dslot] = 0;
            }
            VK_BSET(2); if (bs_on) g_eng_bsetn[g_eng_bst_path][1]++;
            return te->set;
        }
        VK_BSET(2);
        VkDescriptorSet set = vk_batch_alloc_set();
        if (!set) return VK_NULL_HANDLE;
        vk_eng_write_set(set, ubuf, ii, si);
        te->gen = tg; te->born = s_r5_fno; te->key = k; memcpy(te->ser, ser, sizeof ser); te->set = set;
        if (ubuf == s_batch.uarena.buf) s_batch.uarena.r5ref = 1;   /* the buffer it names */
        else s_vkill++;                     /* (cannot happen: a buffer it cannot mark) -- give the table up next time */
        s_dset_miss++; s_r5n[1]++;
        if (memo) { m.set = set; m.dset_gen = tg; m.valid = m.obj_gen == s_eobj_gen; m.born = s_r5_fno; }
        if (two && m.valid) {
            dsm[dslot] = m;
            if (s_fdb.verify) { dsm_key[dslot] = k; dsm_key_ok[dslot] = 1; } else dsm_key_ok[dslot] = 0;
        }
        VK_BSET(3); if (bs_on) g_eng_bsetn[g_eng_bst_path][2]++;
        return set;
    }
    const u32 slot = (u32)h & (VK_DSET_CACHE - 1u);
    if (s_dset_tab[slot].gen == s_dset_gen && !memcmp(&s_dset_tab[slot].key, &k, sizeof k)) {
        s_dset_hit++;
        if (memo) { m.set = s_dset_tab[slot].set; m.dset_gen = s_dset_gen; m.valid = m.obj_gen == s_eobj_gen; }
        if (two && m.valid) {   /* (fastdraw) remembered with what it was made from */
            dsm[dslot] = m;
            if (s_fdb.verify) { dsm_key[dslot] = k; dsm_key_ok[dslot] = 1; } else dsm_key_ok[dslot] = 0;
        }
        VK_BSET(2); if (bs_on) g_eng_bsetn[g_eng_bst_path][1]++;
        return s_dset_tab[slot].set;
    }
    VK_BSET(2);
    VkDescriptorSet set = vk_batch_alloc_set();
    if (!set) return VK_NULL_HANDLE;
    vk_eng_write_set(set, ubuf, ii, si);
    s_dset_tab[slot].gen = s_dset_gen;
    s_dset_tab[slot].key = k;
    s_dset_tab[slot].set = set;
    s_dset_miss++;
    if (memo) { m.set = set; m.dset_gen = s_dset_gen; m.valid = m.obj_gen == s_eobj_gen; }
    if (two && m.valid) {   /* (fastdraw) remembered with what it was made from */
        dsm[dslot] = m;
        if (s_fdb.verify) { dsm_key[dslot] = k; dsm_key_ok[dslot] = 1; } else dsm_key_ok[dslot] = 0;
    }
    VK_BSET(3); if (bs_on) g_eng_bsetn[g_eng_bst_path][2]++;
#undef VK_BSET
    return set;
}

/* ---- (render spoons 2, 2026-12-05) PS3_PC_ARENA_SPOON (default 1; 0 = before) ---------------------------------------
 * The per-frame arenas started at 32 / 8 / 64 MB (vertex / index / uniform) on every PC: the index arena filled up
 * mid-frame on 3 of 7 census routes (8 -> 16 MB), the uniform arena reached 58 of 64 MB at Ultra, and a full arena
 * was a submit-and-wait in the middle of the frame (2-4 a run, plus the start's). Now:
 *  - start sizes from the card: a frame slot's three arenas share 1/32 of its memory (at least 112 MB, at most 256 MB,
 *    at most 1/64 of RAM; an integrated GPU the least), split 2 : 1 : 4, each at least 32 / 16 / 64 MB;
 *  - an arena that fills up mid-frame is REPLACED by one twice the size, and recording goes on: the full one joins
 *    the slot's dead list and is freed when the slot's batch completes (no GPU wait). The flush-and-grow stays as the
 *    fallback (the descriptor-set cap, a refused allocation, a full dead list).
 * PS3_PC_SIZE_VRAM_MB=<mb> / PS3_PC_SIZE_RAM_MB=<mb>: size as if the card / PC had that much (the small side's test). */
static u32 vk_vram_device_local_mb(void);   /* vk_vram.inc */
static int s_arena_spoon = -1;
static VkDeviceSize s_arena_floor[3] = { 32ull << 20, 8ull << 20, 64ull << 20 };
static unsigned long long s_arena_chains[3], s_arena_waits;
static u64 vk_ram_mb(void)
{
    const char* e = getenv("PS3_PC_SIZE_RAM_MB");
    if (e && atoi(e) > 0) return (u64)atoi(e);
#ifdef _WIN32
    MEMORYSTATUSEX ms; ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) return (u64)(ms.ullTotalPhys >> 20);
#else
    const long pg = sysconf(_SC_PHYS_PAGES), ps = sysconf(_SC_PAGESIZE);
    if (pg > 0 && ps > 0) return (u64)pg * (u64)ps >> 20;
#endif
    return 8192;
}
static VkDeviceSize vk_pow2_mb_floor(VkDeviceSize mb, VkDeviceSize lo)
{
    VkDeviceSize r = lo;
    while (r * 2u <= mb) r *= 2u;
    return r << 20;
}
static void vk_arena_sizes(void)
{
    if (s_arena_spoon >= 0) return;
    const char* e = getenv("PS3_PC_ARENA_SPOON"); s_arena_spoon = !(e && *e == '0');
    u32 vram = vk_vram_device_local_mb();
    const char* fv = getenv("PS3_PC_SIZE_VRAM_MB"); if (fv && atoi(fv) > 0) vram = (u32)atoi(fv);
    const u64 ram = vk_ram_mb();
    VkPhysicalDeviceProperties pp; pvkGetPhysicalDeviceProperties(s_vk.phys, &pp);
    const int igpu = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && !(fv && atoi(fv) > 0);
    VkDeviceSize t = 0;
    if (s_arena_spoon) {
        t = igpu ? 112u : vram / 32u;
        if (t > ram / 64u) t = ram / 64u;
        if (t > 256u) t = 256u;
        if (t < 112u) t = 112u;
        s_arena_floor[0] = vk_pow2_mb_floor(t * 2u / 7u, 32u);
        s_arena_floor[1] = vk_pow2_mb_floor(t / 7u, 16u);
        s_arena_floor[2] = vk_pow2_mb_floor(t * 4u / 7u, 64u);
    }
    fprintf(stderr, "[spoonfix] batch arenas (PS3_PC_ARENA_SPOON=%d, PS3RECOMP_VK_ARENA_FLOOR_MB): vertex %llu, index %llu, uniform %llu MB a frame slot "
            "(card %u MB%s, RAM %llu MB); full mid-frame: %s\n", s_arena_spoon,
            /* (mg64) the first sizes in effect: the larger of these and edge-gpu's PS3RECOMP_VK_ARENA_FLOOR_MB */
            (unsigned long long)((vk_arena_floor(0) > s_arena_floor[0] ? vk_arena_floor(0) : s_arena_floor[0]) >> 20),
            (unsigned long long)((vk_arena_floor(1) > s_arena_floor[1] ? vk_arena_floor(1) : s_arena_floor[1]) >> 20),
            (unsigned long long)(s_arena_floor[2] >> 20), vram, igpu ? ", integrated" : "", (unsigned long long)ram,
            s_arena_spoon ? "a new block twice the size, no GPU wait" : "wait for the GPU, then grow");
}
/* (mg64) a slot's first vertex / index / uniform arena: the larger of edge-gpu's floor (st1, PS3RECOMP_VK_ARENA_FLOOR_MB,
 * vertex / index only) and v0.6.4's sizing (PS3_PC_ARENA_SPOON, vk_arena_sizes). On a Deck: 64 / 16 / 64 MB = hd15's. */
static VkDeviceSize vk_arena_floor_m(int i)
{
    const VkDeviceSize a = i < 2 ? vk_arena_floor(i) : 0;
    return a > s_arena_floor[i] ? a : s_arena_floor[i];
}
/* (render spoons 2) one arena full mid-frame: a new one twice the size (up to cap) takes its place now; the full one is
 * freed when this slot's batch completes. 0 = done. */
static int vk_arena_chain(vk_buffer* b, VkDeviceSize* cur, VkDeviceSize need, VkDeviceSize cap,
                          VkBufferUsageFlags usage, int which, const char* what)
{
    if (s_batch.dead_ar.n >= VK_DEAD_AR || !b->buf) return -1;
    VkDeviceSize size = b->size * 2u;
    while (size < need) size *= 2u;
    if (size > cap) { if (need > cap) return -1; size = cap; }
    vk_buffer nb; memset(&nb, 0, sizeof nb);
    if (vk_create_host_buffer(&nb, size, usage) || !nb.coherent) { vk_buffer_free_idle(&nb); return -1; }
    s_batch.dead_ar.b[s_batch.dead_ar.n++] = *b;
    *b = nb; *cur = 0;
    s_arena_chains[which]++;
    { static int n = 0; if (n++ < 16)
        VK_LOG("[spoonfix] the %s arena filled up mid-frame: a new %llu MB block, no wait (%llu + %llu + %llu so far)\n", what,
               (unsigned long long)(size >> 20), s_arena_chains[0], s_arena_chains[1], s_arena_chains[2]); }
    return 0;
}

/* Room in all three arenas for one draw: offsets out, cursors advanced. A
 * batch that cannot take the draw is flushed first (then the arenas are free
 * and may grow). */
static int vk_batch_reserve(VkDeviceSize vb, VkDeviceSize ib, VkDeviceSize ub,
                            VkDeviceSize* vo, VkDeviceSize* io, VkDeviceSize* uo)
{
    if (!s_batch.ualign) {
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
        s_batch.ualign = p.limits.minUniformBufferOffsetAlignment ? p.limits.minUniformBufferOffsetAlignment : 256;
    }
    for (int pass = 0; pass < 2; pass++) {
        const VkDeviceSize v = (s_batch.vcur + 15u) & ~(VkDeviceSize)15u;
        const VkDeviceSize i = (s_batch.icur + 3u) & ~(VkDeviceSize)3u;
        const VkDeviceSize u = (s_batch.ucur + s_batch.ualign - 1u) / s_batch.ualign * s_batch.ualign;
        if (s_batch.varena.buf && s_batch.iarena.buf && s_batch.uarena.buf &&
            v + vb <= s_batch.varena.size && i + (ib ? ib : 4u) <= s_batch.iarena.size &&
            u + ub <= s_batch.uarena.size && s_batch.dsets < VK_BATCH_SETS) {
            *vo = v; *io = i; *uo = u;
            s_batch.vcur = v + vb; s_batch.icur = i + ib; s_batch.ucur = u + ub;
            return 0;
        }
        if (pass) break;
        /* which arena ran out (the descriptor-set limit flushes too, growing none) */
        const int rec = s_batch.recording;
        const int ov_v = rec && s_batch.varena.buf && v + vb > s_batch.varena.size;
        const int ov_i = rec && s_batch.iarena.buf && i + (ib ? ib : 4u) > s_batch.iarena.size;
        const int ov_u = rec && s_batch.uarena.buf && u + ub > s_batch.uarena.size;
        if (rec && s_batch.dsets >= VK_BATCH_SETS) rsx_lim_event(RSX_LIM_VK_DSETS, 0, "descriptor sets of one batch used up: mid-frame wait");
        if (ov_v) rsx_lim_event(RSX_LIM_VK_ARENA_V, 0, "vertex arena full mid-frame: wait, then it grows");
        if (ov_i) rsx_lim_event(RSX_LIM_VK_ARENA_I, 0, "index arena full mid-frame: wait, then it grows");
        if (ov_u) rsx_lim_event(RSX_LIM_VK_ARENA_U, 0, "uniform arena full mid-frame: wait, then it grows");
        if (__builtin_expect(s_arena_spoon < 0, 0)) vk_arena_sizes();
        /* (render spoons 2) full arenas replaced mid-frame, recording goes on (no flush, no GPU wait) */
        if (rec && s_arena_spoon > 0 && (ov_v || ov_i || ov_u) && s_batch.dsets < VK_BATCH_SETS && vk_arena_grow_on() &&
            (!ov_v || !vk_arena_chain(&s_batch.varena, &s_batch.vcur, vb, 512ull << 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, 0, "vertex")) &&
            (!ov_i || !vk_arena_chain(&s_batch.iarena, &s_batch.icur, ib ? ib : 4u, 256ull << 20, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, 1, "index")) &&
            (!ov_u || !vk_arena_chain(&s_batch.uarena, &s_batch.ucur, ub, 1024ull << 20,
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, 2, "uniform"))) {
            s_dset_gen++;                       /* as a flush: memos, constant windows and fast-draw tokens of the old blocks end */
            s_dmg.r_open = 0;                   /* (drawmerge) an open run's commands live in the old uniform block */
            continue;
        }
        if (rec && (ov_v || ov_i || ov_u)) s_arena_waits++;
        /* (render spoons 2) nothing full, only an arena not made yet (the first frames of each slot): made without
         * waiting -- no recorded command can name a buffer that does not exist */
        if (!(s_arena_spoon > 0 && !ov_v && !ov_i && !ov_u && s_batch.dsets < VK_BATCH_SETS))
            vk_batch_flush();                   /* idle from here: arenas may grow */
        if (vk_batch_arena_grow(&s_batch.varena, vb, ov_v, 512ull << 20, vk_arena_floor_m(0),
                                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, "vertex") ||
            vk_batch_arena_grow(&s_batch.iarena, ib ? ib : 4u, ov_i, 256ull << 20, vk_arena_floor_m(1),
                                VK_BUFFER_USAGE_INDEX_BUFFER_BIT, "index") ||
            vk_batch_arena_grow(&s_batch.uarena, ub, ov_u, 1024ull << 20, vk_arena_floor_m(2),
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, "uniform"))   /* (drawmerge) set 1 of the draw twins */
            return -1;
    }
    VK_LOG("batching: a single draw does not fit the arenas\n");
    return -1;
}

/* A fresh descriptor set for one recorded draw (the pool resets at flush). */
static VkDescriptorSet vk_batch_alloc_set(void)
{
    if (!s_batch.dpool) {
        VkDescriptorPoolSize ps[3] = {
            { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2u * VK_BATCH_SETS },
            { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES * VK_BATCH_SETS },
            { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES * VK_BATCH_SETS },
        };
        VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                           .maxSets = VK_BATCH_SETS, .poolSizeCount = 3, .pPoolSizes = ps };
        if (pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_batch.dpool) != VK_SUCCESS) {
            VK_LOG("batching: vkCreateDescriptorPool failed\n");
            s_batch.dpool = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
    }
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_batch.dpool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_g.set_layout };
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) {
        VK_LOG("batching: vkAllocateDescriptorSets failed after %u sets\n", s_batch.dsets);
        return VK_NULL_HANDLE;
    }
    s_batch.dsets++;
    return set;
}

/* ---- persistent vertex / index buffers (rsx_draw_backend.vbuf_create) ------------
 * The engine's vertex cache keeps the decoded vertices of geometry whose guest
 * bytes did not change since the last frame, and its index cache the rebuilt
 * index lists, and draws from them instead of fetching, decoding and staging
 * them again (rsx_draw_engine.c, "vertex cache"). Without these entry points
 * both caches were off on this backend: the Empire City skyline converted and
 * staged ~31 MB of vertices a frame, ~6 ms of the RSX thread plus the copy.
 * Blocks are sub-allocated from 64 MB host-coherent chunks (one VkBuffer each:
 * a buffer per entry would run into the driver's allocation-count limit, 4096
 * on NVIDIA) in size classes four to an octave, so a freed block is reused by
 * the next entry of its class. The GPU reads them where it read the per-frame
 * arena before -- host memory. A released handle stays valid for the draws
 * already recorded: it is freed with the batch's dead objects. */
#define VK_VB_CHUNK   (64ull << 20)
#define VK_VB_CHUNKS  32u                    /* 2 GB ceiling (the engine budgets 512 MB) */
#define VK_VB_HANDLES (1u << 17)
#define VK_VB_CLASSES 73u                    /* 256 B .. 64 MB */
typedef struct { u32 chunk, off, cls, live; } vk_vb_ent;
static struct {
    vk_buffer    chunk[VK_VB_CHUNKS];
    u32          nchunks;
    VkDeviceSize bump;                      /* used part of the newest chunk */
    vk_vb_ent*   ent;                       /* by handle; 0 is no buffer */
    u32*         free_h;
    u32          nfree_h, next_h;
    u64*         fl[VK_VB_CLASSES];         /* free blocks: chunk << 32 | offset */
    u32          fl_n[VK_VB_CLASSES], fl_cap[VK_VB_CLASSES];
    u32          live;
    VkDeviceSize live_bytes;
} s_vb;
static VkDeviceSize vk_vb_class_size(u32 c) { return (VkDeviceSize)(4u + (c & 3u)) << (6u + c / 4u); }
static void vk_reuse_stats(void)
{
    fprintf(stderr, "[RSX vulkan]   descriptor sets reused %llu, written %llu; persistent vbufs %u (%.0f MB in %u chunks)\n",
            s_dset_hit, s_dset_miss, s_vb.live, (double)s_vb.live_bytes / 1e6, s_vb.nchunks);
}

/* (rsx-par) PS3RECOMP_VK_BT: vbuf_create runs on the engine's thread while the
 * recording worker runs the draws (and the batch completions that free blocks),
 * so the handle and block lists take a lock -- create, release and free; the
 * worker's vk_vb_get reads only entries made before the draw naming them. */
#ifdef _WIN32
static INIT_ONCE s_vb_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION s_vb_cs;
static BOOL CALLBACK vk_vb_cs_init(PINIT_ONCE o, PVOID p, PVOID* c) { (void)o; (void)p; (void)c; InitializeCriticalSection(&s_vb_cs); return TRUE; }
static void vk_vb_lock(void) { InitOnceExecuteOnce(&s_vb_once, vk_vb_cs_init, NULL, NULL); EnterCriticalSection(&s_vb_cs); }
static void vk_vb_unlock(void) { LeaveCriticalSection(&s_vb_cs); }
#else
static void vk_vb_lock(void);     /* a recursive pthread mutex: at the end of this file */
static void vk_vb_unlock(void);
#endif
static u32 vk_eng_vbuf_create_body(void* user, const void* data, u32 bytes);
/* Would this create open a new chunk? (Its failure path destroys a buffer, a
 * call that drains the recording worker -- which may be waiting for this lock
 * in a batch completion. So that one goes with the worker idle.) */
static int vk_vb_needs_chunk(u32 bytes)
{
    u32 c = 0;
    while (c < VK_VB_CLASSES && vk_vb_class_size(c) < bytes) c++;
    if (c == VK_VB_CLASSES) return 0;
    return !s_vb.fl_n[c] && (!s_vb.nchunks || s_vb.bump + vk_vb_class_size(c) > VK_VB_CHUNK);
}
static u32 vk_eng_vbuf_create(void* user, const void* data, u32 bytes)
{
    vk_vb_lock();
    if (vk_vb_needs_chunk(bytes)) { vk_vb_unlock(); vk_tq_sync(); vk_vb_lock(); }
    const u32 h = vk_eng_vbuf_create_body(user, data, bytes);
    vk_vb_unlock();
    return h;
}
static u32 vk_eng_vbuf_create_body(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!data || !bytes || !s_vk.device) return 0;
    u32 c = 0;
    while (c < VK_VB_CLASSES && vk_vb_class_size(c) < bytes) c++;
    if (c == VK_VB_CLASSES) return 0;
    if (!s_vb.ent) {
        s_vb.ent = (vk_vb_ent*)calloc(VK_VB_HANDLES, sizeof *s_vb.ent);
        s_vb.free_h = (u32*)malloc(VK_VB_HANDLES * sizeof(u32));
        if (!s_vb.ent || !s_vb.free_h) { free(s_vb.ent); free(s_vb.free_h); s_vb.ent = NULL; s_vb.free_h = NULL; return 0; }
        s_vb.next_h = 1;
    }
    u32 h;
    if (s_vb.nfree_h) h = s_vb.free_h[--s_vb.nfree_h];
    else if (s_vb.next_h < VK_VB_HANDLES) h = s_vb.next_h++;
    else { rsx_lim_event(RSX_LIM_VK_VB, 0, "persistent buffer handles used up: geometry staged every frame"); return 0; }
    u32 chunk, off;
    if (s_vb.fl_n[c]) {
        const u64 b = s_vb.fl[c][--s_vb.fl_n[c]];
        chunk = (u32)(b >> 32); off = (u32)b;
    } else {
        const VkDeviceSize sz = vk_vb_class_size(c);
        if (!s_vb.nchunks || s_vb.bump + sz > VK_VB_CHUNK) {
            vk_buffer* nb = &s_vb.chunk[s_vb.nchunks];
            if (s_vb.nchunks < VK_VB_CHUNKS) s_host_local = (vk_barmem_on() & 1) != 0;   /* (drawmerge) PS3_PC_BARMEM */
            if (s_vb.nchunks == VK_VB_CHUNKS ||
                vk_create_host_buffer(nb, VK_VB_CHUNK, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT) ||
                !nb->coherent) {
                if (s_vb.nchunks < VK_VB_CHUNKS) vk_destroy_buffer(nb);
                if (!(s_e2.warned & 0x200u)) { VK_LOG("engine: persistent vertex buffers full (%u chunks)\n", s_vb.nchunks); s_e2.warned |= 0x200u; }
                rsx_lim_event(RSX_LIM_VK_VB, 0, "persistent buffer memory full: geometry staged every frame");
                s_vb.free_h[s_vb.nfree_h++] = h;
                return 0;
            }
            s_vb.nchunks++;
            s_vb.bump = 0;
        }
        chunk = s_vb.nchunks - 1u; off = (u32)s_vb.bump;
        s_vb.bump += sz;
    }
    { const u64 t0 = vk_fd_tsc();   /* (drawmerge) PS3_PC_BARMEM's cost: what the mesh uploads write, and how long */
      memcpy((u8*)s_vb.chunk[chunk].ptr + off, data, bytes);
      s_barmem_up[0]++; s_barmem_up[1] += bytes; s_barmem_up[2] += vk_fd_tsc() - t0; }
    s_vb.ent[h] = (vk_vb_ent){ chunk, off, c, 1u };
    s_vb.live++; s_vb.live_bytes += vk_vb_class_size(c);
    if (s_vb.live > g_rsx_lim[RSX_LIM_VK_VB].peak) { rsx_lim_cap(RSX_LIM_VK_VB, VK_VB_HANDLES - 1u); rsx_lim_use(RSX_LIM_VK_VB, s_vb.live); }
    return h;
}
static void vk_vb_free_now_body(u32 h);
static void vk_vb_free_now(u32 h)
{
    vk_vb_lock();
    vk_vb_free_now_body(h);
    vk_vb_unlock();
}
static void vk_vb_free_now_body(u32 h)
{
    vk_vb_ent* e = &s_vb.ent[h];
    if (!e->live) return;
    const u32 c = e->cls;
    if (s_vb.fl_n[c] == s_vb.fl_cap[c]) {
        const u32 cap = s_vb.fl_cap[c] ? s_vb.fl_cap[c] * 2u : 256u;
        u64* n = (u64*)realloc(s_vb.fl[c], (size_t)cap * sizeof(u64));
        if (!n) return;                         /* leak the block rather than lose track */
        s_vb.fl[c] = n; s_vb.fl_cap[c] = cap;
    }
    s_vb.fl[c][s_vb.fl_n[c]++] = ((u64)e->chunk << 32) | e->off;
    s_vb.live--; s_vb.live_bytes -= vk_vb_class_size(c);
    e->live = 0;
    s_vb.free_h[s_vb.nfree_h++] = h;
}
static void vk_eng_vbuf_release_body(void* user, u32 h);
static void vk_eng_vbuf_release(void* user, u32 h)
{
    vk_vb_lock();                               /* (rsx-par) recursive: the free inside takes it again */
    vk_eng_vbuf_release_body(user, h);
    vk_vb_unlock();
}
static void vk_eng_vbuf_release_body(void* user, u32 h)
{
    (void)user;
    if (!h || h >= VK_VB_HANDLES || !s_vb.ent || s_vb.ent[h].live != 1u) return;
    if (s_batch.recording || vk_fif_busy()) {   /* a recorded draw may still read it */
        if (s_batch.n_dead_vb == s_batch.cap_dead_vb) {
            const u32 cap = s_batch.cap_dead_vb ? s_batch.cap_dead_vb * 2u : 1024u;
            u32* n = (u32*)realloc(s_batch.dead_vb, (size_t)cap * sizeof(u32));
            if (!n) { if (s_batch.recording) vk_batch_flush(); else vk_fif_wait_other(); vk_vb_free_now(h); return; }
            s_batch.dead_vb = n; s_batch.cap_dead_vb = cap;
        }
        s_vb.ent[h].live = 2u;                  /* released: freed with the batch */
        s_batch.dead_vb[s_batch.n_dead_vb++] = h;
        return;
    }
    vk_vb_free_now(h);
}
/* (rsx5) rsx_draw_backend.vbuf_prefetch: the handle's entry, which vk_vb_get
 * reads when the draw is recorded -- a cache miss per draw (two with an index
 * list) in the city, ~1.5% of the RSX thread. */
static void vk_eng_vbuf_prefetch(void* user, u32 h)
{
    (void)user;
    if (h && h < VK_VB_HANDLES && s_vb.ent) __builtin_prefetch(&s_vb.ent[h], 0, 3);
}
/* The persistent buffer and offset behind a handle holding at least `bytes`. */
static int vk_vb_get(u32 h, VkDeviceSize bytes, VkBuffer* buf, VkDeviceSize* off)
{
    if (!h || h >= VK_VB_HANDLES || !s_vb.ent || s_vb.ent[h].live != 1u) return 0;
    const vk_vb_ent* e = &s_vb.ent[h];
    if (bytes > vk_vb_class_size(e->cls)) return 0;
    *buf = s_vb.chunk[e->chunk].buf;
    *off = e->off;
    return 1;
}

/* The state the open engine pass last recorded. Within one run of draws in a
 * pass nothing else records into it (any other operation ends the pass first,
 * vk_begin), and every engine pipeline declares viewport, scissor and stencil
 * reference dynamic (depth bias only the polygon-offset variants, vk_idx bit
 * 2), so a bind or set that repeats the last one is skipped: of the ~9
 * commands a draw recorded, most repeated the draw before (a building's
 * pieces share pipeline, viewport, scissor, stencil and, from the vertex
 * cache, often the buffer). Forgotten at every pass start.
 * PS3RECOMP_VK_STATE_FILTER=0 records everything. */
static struct {
    int          valid;
    VkPipeline   pipe;
    VkViewport   vp;
    VkRect2D     sc;
    u32          sref;
    float        bc, bs;
    int          bias_set;
    VkBuffer     vb, ib;
    VkDeviceSize vo, io;
} s_ecs;
/* (deck) PS3RECOMP_VK_DRAW_OFFSETS (default 1; 0 = rebind at every new offset): a draw from the vertex / index
 * buffer already bound, at an offset a whole number of vertices / indices past the bound one, passes that
 * distance in the draw (vertexOffset / firstVertex, firstIndex) instead of binding again. The same bytes are
 * read; RADV re-uploads its vertex-buffer descriptors after every vkCmdBindVertexBuffers (the plaza: ~6,600
 * vertex and ~6,600 index binds a frame for ~8,600 draws).
 * (draw-merge) Default on for Windows too (was PORT_DECK_DEFAULT, off there "until measured"): measured at m08
 * (13600K, test settings) the vertex / index binds go from ~6,000 / ~6,000 a frame to ~440 / ~140, and the
 * Vulkan calls the draw engine thread (rsx_exec) records in its backend draws from ~0.45 to ~0.355 ms a frame
 * (PS3RECOMP_VK_MERGE_STATS); shots within the same exe's run-to-run noise (tools/shotcheck.py). */
static int s_drawoff = -1;
static inline int vk_drawoff_on(void)
{
    if (__builtin_expect(s_drawoff < 0, 0)) { const char* e = getenv("PS3RECOMP_VK_DRAW_OFFSETS"); s_drawoff = e && *e ? e[0] != '0' : 1; }
    return s_drawoff;
}
static inline int32_t vk_bind_vb_at(VkBuffer b, VkDeviceSize o, u32 stride, int known)
{
    if (known && s_ecs.vb == b && o >= s_ecs.vo) {
        const VkDeviceSize d = o - s_ecs.vo;
        if (!d) return 0;
        if (stride && vk_drawoff_on() && d % stride == 0 && d / stride <= 0x7FFFFFFFull) return (int32_t)(d / stride);
    }
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &b, &o);
    s_ecs.vb = b; s_ecs.vo = o;
    return 0;
}
static inline u32 vk_bind_ib_at(VkBuffer b, VkDeviceSize o, int known)
{
    if (known && s_ecs.ib == b && o >= s_ecs.io) {
        const VkDeviceSize d = o - s_ecs.io;
        if (!d) return 0;
        if (vk_drawoff_on() && (d & 3u) == 0 && d / 4u <= 0x7FFFFFFFull) return (u32)(d / 4u);
    }
    pvkCmdBindIndexBuffer(s_vk.cmd, b, o, VK_INDEX_TYPE_UINT32);
    s_ecs.ib = b; s_ecs.io = o;
    return 0;
}
static unsigned long long s_ecs_skipped;
extern u64 g_eng_aa_progs[5];   /* [aa] the engine's alpha-test rewrites (rsx_draw_engine.c) */
#include "vk_msaa.inc"          /* [aa] PS3RECOMP_MSAA */
#include "vk_edge.inc"          /* (edge2) PS3RECOMP_EDGE_GPU */
/* PS3RECOMP_VK_BIAS_RESET (live, default 1; 0 = as before): a pipeline
 * without polygon offset (vk_idx bit 2 clear) declares the depth bias static,
 * and binding it makes the dynamic depth bias set earlier in the pass invalid
 * (Vulkan: dynamic state persists "until modified by another dynamic state
 * setting command, or made invalid by another pipeline bind with that state
 * specified as static"). The filter above kept counting it as set, so the
 * next polygon-offset draw with the same factors skipped vkCmdSetDepthBias
 * and drew with the static pipeline's 0. inFAMOUS 2's character shadow map
 * (zeta 0x0F2F0000, read by the bit-7 receivers' mask FP 25f427a67ef667f7,
 * whose own reference bias is 0) is exactly that run: second-depth world
 * casters (cull FRONT, no offset) between the characters (no cull, polygon
 * offset on: slope 1, 2000 units -- the game's caster draw item 0x0014287C
 * wraps its draw in POLY_OFFSET_FILL on/off) -- only the pass's first offset
 * draw got its bias, the characters met their own depth: the contour stripes
 * on faces and clothes in the dock cutscene (Kuo). RPCS3 sets the bias at
 * every draw. 1: such a bind clears the filter's flag, so the next offset draw
 * sets its bias again. */
static int s_bias_reset = -1;
static void vk_bias_reset_set(int id, int v) { (void)id; __atomic_store_n(&s_bias_reset, v != 0, __ATOMIC_RELAXED); }

/* PS3RECOMP_VK_MERGE_STATS=1 (measurement only: nothing recorded changes): could
 * neighbouring draws be one Vulkan multi-draw? Each recorded draw is compared
 * with the draw before it. It joins that draw's run when both are in the same
 * render pass (the pass left open, s_batch.rp_*), neither is special (the
 * signed-blend pair, input attachments, unbatched), and they have the same
 * pipeline, the same dynamic state (viewport, scissor, stencil reference, depth
 * bias) and the same vertex/index buffer handles (offsets may differ: a
 * multi-draw names each draw's first index and vertex). How it joins:
 *   1 plain     same descriptor set and constant windows: a multi-draw as is
 *   2 constants the constant windows differ: needs the constants by draw number
 *   3 textures  the set differs (textures, samplers): needs a texture table too
 * A tier's runs are the draws that join at that level or a lower one; its
 * number of runs is the Vulkan draws a frame would record. Also timed, on this
 * thread: the backend's draws (vk_eng_draw_ex) and the Vulkan calls in them
 * (the binds and draws -- with PS3RECOMP_VK_THREADED, copies into the
 * recording ring: the driver's cost is on the recording worker). One line per
 * PS3RECOMP_LIMITS_S (default 5) s, at the present. */
typedef struct {
    VkPipeline   pipe;
    VkViewport   vp;
    VkRect2D     sc;
    u32          sref, d0, d1, stride;
    int          bias, idx;
    float        bc, bs;
    VkDescriptorSet set;
    VkBuffer     vb, ib;
    VkDeviceSize vo;
    VkDeviceSize io; u32 ic;                 /* (drawmerge) the mesh: index window and count */
} vk_mg_draw;
static struct {
    int on;                                  /* -1: not read yet */
    int have, prev_special;
    vk_mg_draw prev;
    VkDeviceSize vo_first;                   /* the textures-tier run's first vertex offset */
    u64 run[3];                              /* open run per tier */
    u64 draws, calls[3], hist[3][6], brk[5], joins, vmis, pvb;
    u64 t_be, t_rec;                         /* TSC ticks */
    u64 frames, ns0, tsc0;
} s_mg = { -1 };
static inline u64 vk_mg_tsc(void)
{
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    return __builtin_ia32_rdtsc();
#else
    return ps3_ft_now();
#endif
}
/* (fastdraw) the draw engine's counters (PS3RECOMP_ENG_DELTA_STATS, rsx_draw_delta.inc):
 * the backend's draw split by stage, ticks since the last mark into the
 * engine's table for the draw's path; g_eng_bst_t == 0: not an engine draw call */
#define VK_BST(k) do { if (__builtin_expect(g_eng_bst_on != 0, 0) && g_eng_bst_t) { const u64 _t = vk_mg_tsc(); \
    g_eng_bst[g_eng_bst_path][k] += _t - g_eng_bst_t; g_eng_bst_t = _t; } } while (0)
static int vk_mg_on(void)
{
    if (s_mg.on < 0) {
        const char* e = getenv("PS3RECOMP_VK_MERGE_STATS");
        s_mg.on = (e && e[0] && e[0] != '0') ? 1 : 0;
        if (s_mg.on) fprintf(stderr, "[merge] counting neighbouring draws a multi-draw could take (PS3RECOMP_VK_MERGE_STATS)\n");
    }
    return s_mg.on;
}
static void vk_mg_close(int t)
{
    const u64 r = s_mg.run[t];
    if (!r) return;
    const int b = r >= 64 ? 5 : r >= 16 ? 4 : r >= 8 ? 3 : r >= 4 ? 2 : r >= 2 ? 1 : 0;
    s_mg.calls[t]++;
    s_mg.hist[t][b] += r;
    s_mg.run[t] = 0;
}
/* cont: this draw continues the render pass the draw before it left open */
static void vk_mg_note(const vk_mg_draw* d, int cont, int special, int persistent)
{
    const vk_mg_draw* p = &s_mg.prev;
    int why = -1, lvl = 0;
    if (!s_mg.have || !cont) why = 0;
    else if (special || s_mg.prev_special) why = 4;
    else if (d->pipe != p->pipe) why = 1;
    else if (memcmp(&d->vp, &p->vp, sizeof d->vp) || memcmp(&d->sc, &p->sc, sizeof d->sc) || d->sref != p->sref ||
             d->bias != p->bias || (d->bias && (d->bc != p->bc || d->bs != p->bs))) why = 2;
    else if (d->vb != p->vb || d->idx != p->idx || (d->idx && d->ib != p->ib)) why = 3;
    if (why < 0) lvl = d->set != p->set ? 3 : (d->d0 != p->d0 || d->d1 != p->d1) ? 2 : 1;
    else if (s_mg.have) s_mg.brk[why]++;
    if (lvl) {   /* (drawmerge) per GPU-profiler interval */
        s_gp_mj[0] += lvl == 1; s_gp_mj[1] += lvl == 1 || (lvl == 2 && d->d1 == p->d1); s_gp_mj[2] += lvl <= 2; s_gp_mj[3]++;
        s_gp_mj[4] += d->vo == p->vo && d->io == p->io && d->ic == p->ic;
    }
    for (int t = 0; t < 3; t++) {
        if (lvl && lvl <= t + 1) s_mg.run[t]++;
        else { vk_mg_close(t); s_mg.run[t] = 1; }
    }
    if (lvl) {
        s_mg.joins++;
        const VkDeviceSize dv = d->vo > s_mg.vo_first ? d->vo - s_mg.vo_first : s_mg.vo_first - d->vo;
        if (d->stride && dv % d->stride) s_mg.vmis++;   /* its first vertex is not a whole vertex away */
    } else {
        s_mg.vo_first = d->vo;
    }
    s_mg.draws++;
    if (persistent) s_mg.pvb++;
    s_mg.prev = *d;
    s_mg.prev_special = special;
    s_mg.have = 1;
}
/* Once a frame (vk_present_window, the RSX thread). */
static void vk_mg_frame(void)
{
    if (!vk_mg_on()) return;
    const u64 now = ps3_ft_now(), tsc = vk_mg_tsc();
    if (!s_mg.ns0) { s_mg.ns0 = now; s_mg.tsc0 = tsc; return; }
    s_mg.frames++;
    static u64 period;
    if (!period) { const char* e = getenv("PS3RECOMP_LIMITS_S"); const double v = e ? atof(e) : 0.0;
                   period = v >= 1.0 ? (u64)(v * 1e9) : 5000000000ull; }
    if (now - s_mg.ns0 < period) return;
    for (int t = 0; t < 3; t++) vk_mg_close(t);
    const double f = s_mg.frames ? (double)s_mg.frames : 1.0;
    const double tpms = (double)(tsc - s_mg.tsc0) / ((double)(now - s_mg.ns0) / 1e6);   /* ticks per ms */
    const double dr = s_mg.draws ? (double)s_mg.draws : 1.0;
    double big[3];
    for (int t = 0; t < 3; t++) big[t] = 100.0 * (double)(s_mg.hist[t][3] + s_mg.hist[t][4] + s_mg.hist[t][5]) / dr;
    fprintf(stderr,
            "[merge] %.1f s, %llu frames: %.0f draws/frame; Vulkan draws/frame if neighbours merge: plain %.0f (%.2fx),"
            " +constants by draw %.0f (%.2fx), +texture table %.0f (%.2fx); draws in runs of 8+: %.0f%% / %.0f%% / %.0f%%;"
            " per frame: pass starts %.0f, pipeline changes %.0f, dynamic state %.0f, buffers %.0f, special %.0f;"
            " joins with an off-stride first vertex %.1f%%; persistent vertex buffers %.0f%% of draws;"
            " this thread: backend draws %.3f ms/frame, Vulkan calls in them %.3f ms/frame\n",
            (double)(now - s_mg.ns0) / 1e9, (unsigned long long)s_mg.frames, (double)s_mg.draws / f,
            (double)s_mg.calls[0] / f, s_mg.calls[0] ? dr / (double)s_mg.calls[0] : 0.0,
            (double)s_mg.calls[1] / f, s_mg.calls[1] ? dr / (double)s_mg.calls[1] : 0.0,
            (double)s_mg.calls[2] / f, s_mg.calls[2] ? dr / (double)s_mg.calls[2] : 0.0,
            big[0], big[1], big[2],
            (double)s_mg.brk[0] / f, (double)s_mg.brk[1] / f, (double)s_mg.brk[2] / f, (double)s_mg.brk[3] / f,
            (double)s_mg.brk[4] / f,
            s_mg.joins ? 100.0 * (double)s_mg.vmis / (double)s_mg.joins : 0.0, 100.0 * (double)s_mg.pvb / dr,
            tpms > 0.0 ? (double)s_mg.t_be / tpms / f : 0.0, tpms > 0.0 ? (double)s_mg.t_rec / tpms / f : 0.0);
    static const char* const tier[3] = { "plain", "+constants", "+textures" };
    char line[512]; int k = snprintf(line, sizeof line, "[merge]   share of draws by run size (1 / 2-3 / 4-7 / 8-15 / 16-63 / 64+):");
    for (int t = 0; t < 3 && k > 0 && k < (int)sizeof line - 80; t++)
        k += snprintf(line + k, sizeof line - (size_t)k, " %s %.0f/%.0f/%.0f/%.0f/%.0f/%.0f%s", tier[t],
                      100.0 * s_mg.hist[t][0] / dr, 100.0 * s_mg.hist[t][1] / dr, 100.0 * s_mg.hist[t][2] / dr,
                      100.0 * s_mg.hist[t][3] / dr, 100.0 * s_mg.hist[t][4] / dr, 100.0 * s_mg.hist[t][5] / dr,
                      t < 2 ? ";" : "");
    fprintf(stderr, "%s\n", line);
    const int on = s_mg.on;
    memset(&s_mg, 0, sizeof s_mg);
    s_mg.on = on; s_mg.ns0 = now; s_mg.tsc0 = tsc;
}

/* (draw-merge) PS3RECOMP_VK_SET_REUSE (default 1 = on; 0 = as before): neighbouring
 * draws of one mesh batch (the fast record, vk_fd_record) very often name the same
 * descriptor set with the same two dynamic offsets as the draw before them (the
 * constant windows reused, PS3RECOMP_VK_CONST_REUSE): 37% of the ~7,300 draws a frame
 * at m08 (PS3RECOMP_VK_MERGE_STATS "plain" tier). Binding them again changes no
 * Vulkan state, so the bind is left out when the last fast record bound exactly
 * that set with those offsets into this command buffer and nothing was recorded
 * since: no descriptor-set bind or command-buffer begin anywhere in this file
 * (s_vk_dsb_seq), no draw, copy, clear, barrier or pass begin on this thread
 * (t_vk_cmd_seq), the same descriptor-set generation. Off while the fast path is
 * verified (PS3RECOMP_ENG_FASTDRAW_VERIFY: its command streams must match the
 * body's). PS3RECOMP_VK_SET_REUSE_STATS=1: a [set-reuse] line per
 * PS3RECOMP_LIMITS_S (5) s: fast records, binds left out, and how many of the
 * draws start right where the draw before them ended in the same index buffer
 * with the same vertex offset (what one longer draw could take instead). */
static struct {
    int on, stats;                          /* -1: not read yet */
    VkCommandBuffer cmd; VkDescriptorSet set;
    u32 d0, d1, dsb, cseq, dgen, valid;
    VkBuffer ib; u32 iend; int32_t vofs; int dvalid;
    u64 fast, skip, adj, f, ns0;
} s_dm = { -1 };
static void vk_dm_init(void)
{
    const char* e = getenv("PS3RECOMP_VK_SET_REUSE");
    const char* st = getenv("PS3RECOMP_VK_SET_REUSE_STATS");
    s_dm.on = !(e && e[0] == '0') && !s_fdb.verify;
    s_dm.stats = st && st[0] && st[0] != '0';
    fprintf(stderr, "[set-reuse] repeated draws skip an identical descriptor-set bind: %s (PS3RECOMP_VK_SET_REUSE=0 = off)%s\n",
            s_dm.on ? "on" : "off", s_fdb.verify ? " -- off while the fast path is verified" : "");
}
static inline int vk_dm_same(const u32 dyn[2])
{
    if (__builtin_expect(s_dm.on < 0, 0)) vk_dm_init();
    s_dm.fast++;
    if (s_dm.on <= 0 || !s_dm.valid || s_dm.cmd != s_vk.cmd || s_dm.set != s_fdt.set || s_dm.d0 != dyn[0] ||
        s_dm.d1 != dyn[1] || s_dm.dsb != s_vk_dsb_seq || s_dm.cseq != t_vk_cmd_seq || s_dm.dgen != s_dset_gen)
        return 0;
    s_dm.skip++;
    return 1;
}
static inline void vk_dm_bound(const u32 dyn[2])
{
    s_dm.cmd = s_vk.cmd; s_dm.set = s_fdt.set; s_dm.d0 = dyn[0]; s_dm.d1 = dyn[1];
    s_dm.dsb = s_vk_dsb_seq; s_dm.dgen = s_dset_gen; s_dm.valid = 0;   /* valid once its draw is recorded */
}
static inline void vk_dm_draw(u32 ifirst, u32 count, int32_t vofs)
{
    if (s_dm.stats && s_dm.dvalid && s_dm.cseq == t_vk_cmd_seq && s_dm.ib == s_ecs.ib && s_dm.iend == ifirst && s_dm.vofs == vofs)
        s_dm.adj++;
    s_dm.ib = s_ecs.ib; s_dm.iend = ifirst + count; s_dm.vofs = vofs;
}
static inline void vk_dm_drawn(void)
{
    s_dm.cseq = t_vk_cmd_seq; s_dm.valid = 1; s_dm.dvalid = 1;
}
/* Once a frame (the present): the stats line */
static void vk_dm_frame(void)
{
    s_dm.valid = 0;   /* the present records through its own entry points (vk_postfx.c, the overlay): forget the bind */
    if (!s_dm.stats) return;
    const u64 now = ps3_ft_now();
    if (!s_dm.ns0) { s_dm.ns0 = now; return; }
    s_dm.f++;
    if (now - s_dm.ns0 < 5000000000ull) return;
    const double f = s_dm.f ? (double)s_dm.f : 1.0, n = s_dm.fast ? (double)s_dm.fast : 1.0;
    fprintf(stderr, "[set-reuse] %.1f s, %llu frames: fast records %.0f/frame, set binds left out %.0f/frame (%.1f%%), draws"
                    " that continue the draw before them in the index buffer %.0f/frame (%.1f%%)\n",
            (double)(now - s_dm.ns0) / 1e9, (unsigned long long)s_dm.f, (double)s_dm.fast / f, (double)s_dm.skip / f,
            100.0 * (double)s_dm.skip / n, (double)s_dm.adj / f, 100.0 * (double)s_dm.adj / n);
    s_dm.fast = s_dm.skip = s_dm.adj = s_dm.f = 0; s_dm.ns0 = now;
}

/* (fastdraw) The uniform window a batched draw reserves: the VS file whole and
 * the PS bytes bound (ub), and how far below the first row read it may start
 * (lead, for a ranged VS block). Returns whether the VS block is ranged.
 * vk_eng_draw_ex_body's own computation, shared with the fast record. */
static int vk_eng_ub(VkDeviceSize* ub_out, VkDeviceSize* lead_out)
{
    VkDeviceSize ub = s_g.ps_off + ((s_e2.ps_bytes ? s_e2.ps_bytes : 16u) + 15u) / 16u * 16u;
    if (ub > (VkDeviceSize)s_batch.shadow_size) ub = (VkDeviceSize)s_batch.shadow_size;
    const int ranged = s_e2.vs_ranged && ub >= s_g.ps_off;
    VkDeviceSize lead = 0;
    if (ranged) {
        if (!s_batch.ualign) {              /* as vk_batch_reserve reads it */
            VkPhysicalDeviceProperties pp;
            pvkGetPhysicalDeviceProperties(s_vk.phys, &pp);
            s_batch.ualign = pp.limits.minUniformBufferOffsetAlignment ? pp.limits.minUniformBufferOffsetAlignment : 256;
        }
        lead = (VkDeviceSize)s_e2.vs_first * 16u / s_batch.ualign * s_batch.ualign;
    }
    *ub_out = ub; *lead_out = lead;
    return ranged;
}
/* (fastdraw) A ranged VS block's constant windows in the reservation at uoff
 * (vk_batch_reserve of ub - lead; epoch0 / ucur0: s_dset_gen and the uniform
 * cursor before it): the rows read, the tail and the PS bytes, or the last
 * windows when they hold the same (PS3RECOMP_VK_CONST_REUSE). Out: the two
 * dynamic offsets. -1: no room at the arena's start (the draw is skipped). */
static int vk_eng_cwin(VkDeviceSize uoff, VkDeviceSize lead, VkDeviceSize ub, u32 epoch0, VkDeviceSize ucur0,
                       VkDeviceSize* ubase_out, VkDeviceSize* ps_dyn_out)
{
    VkDeviceSize base = uoff - lead;
    if (uoff < lead) {                  /* the arena's start: no room below, take it whole */
        base = uoff;
        if (base + ub > s_batch.uarena.size) return -1;
        if (s_batch.ucur < base + ub) s_batch.ucur = base + ub;
    }
    u8* u = (u8*)s_batch.uarena.ptr + base;
    /* (rsx-vtx) PS3RECOMP_VK_CONST_REUSE: the last windows, when they
     * hold what this draw would copy (see s_cm) */
    const int cr = vk_creuse_on();
    if (cr && (s_cm.epoch != s_dset_gen || s_cm.ubuf != s_batch.uarena.buf)) {
        /* another arena (reset, slot swap, growth): its windows are gone */
        s_cm.vs_ok = s_cm.ps_ok = 0;
        s_cm.epoch = s_dset_gen; s_cm.ubuf = s_batch.uarena.buf;
    }
    const int epoch_ok = cr;
    const VkDeviceSize ps_len = ub - s_g.ps_off;
    const int vs_same = epoch_ok && s_cm.vs_ok && s_e2.vs_ranged == 2 && s_cm.vs_gen == s_e2.vs_gen &&
                        s_cm.vs_rows == s_e2.vs_rows && s_cm.vs_bytes == s_e2.vs_bytes &&
                        s_e2.vs_first >= s_cm.vs_first &&
                        s_e2.vs_first + s_e2.vs_count <= s_cm.vs_first + s_cm.vs_count &&
                        s_cm.vs_tail_off == s_e2.vs_tail_off && s_cm.vs_tail_bytes == s_e2.vs_tail_bytes &&
                        !memcmp(s_cm.vs_tail, s_e2.vs_tail, s_e2.vs_tail_bytes);
    const int ps_same = epoch_ok && s_cm.ps_ok && s_e2.ps_ver && s_cm.ps_ver == s_e2.ps_ver &&
                        s_cm.ps_len == (u32)ps_len;
    VkDeviceSize ps_dyn;
    if (vs_same) {
        uoff = s_cm.vs_base; s_cm.vs_hit++;
    } else {
        if (s_e2.vs_count)
            memcpy(u + s_e2.vs_first * 16u, s_e2.vs_rows + s_e2.vs_first * 16u, s_e2.vs_count * 16u);
        if (s_e2.vs_tail_bytes) memcpy(u + s_e2.vs_tail_off, s_e2.vs_tail, s_e2.vs_tail_bytes);
        uoff = base;
        if (cr) {
            s_cm.vs_ok = s_e2.vs_ranged == 2;
            s_cm.vs_base = base; s_cm.vs_rows = s_e2.vs_rows; s_cm.vs_gen = s_e2.vs_gen;
            s_cm.vs_first = s_e2.vs_first; s_cm.vs_count = s_e2.vs_count; s_cm.vs_bytes = s_e2.vs_bytes;
            s_cm.vs_tail_off = s_e2.vs_tail_off; s_cm.vs_tail_bytes = s_e2.vs_tail_bytes;
            memcpy(s_cm.vs_tail, s_e2.vs_tail, s_e2.vs_tail_bytes);
            s_cm.vs_miss++;
        }
    }
    if (ps_same) {
        ps_dyn = s_cm.ps_abs; s_cm.ps_hit++;
    } else {
        memcpy(u + s_g.ps_off, s_batch.shadow + s_g.ps_off, (size_t)ps_len);
        ps_dyn = base + s_g.ps_off;
        if (cr) { s_cm.ps_ok = 1; s_cm.ps_abs = ps_dyn; s_cm.ps_ver = s_e2.ps_ver; s_cm.ps_len = (u32)ps_len; s_cm.ps_miss++; }
    }
    /* both windows reused: this draw's reservation goes back (nothing
     * was reserved after it, and no flush came between) */
    if (vs_same && ps_same && s_dset_gen == epoch0 && s_batch.ucur >= ucur0) s_batch.ucur = ucur0;
    *ubase_out = uoff; *ps_dyn_out = ps_dyn;
    return 0;
}
/* (fastdraw) VERIFY: what the whole body recorded for the draw being checked */
static struct {
    int on, drawn, cont, known, special, rec;    /* rec: 1 pipeline, 2 viewport, 4 scissor, 8 stencil ref, 16 depth bias */
    VkPipeline pipe; VkDescriptorSet set; VkViewport vp; VkRect2D sc; u32 sref;
    VkBuffer vb, ib; VkDeviceSize vo, io; u32 icount;
} s_fdc;

/* One draw: vertices from host memory (staged) or from a persistent buffer
 * (pvb/pvo), indices likewise -- host, persistent (pib/pio) or none. */
/* (M3) the next draws' depth bounds (NV4097 0x0384 / 0x0388, already clamped to 0..1); 0 = the device has no test
 * (the engine emulates it) */
static int vk_eng_set_depth_bounds(void* user, float mn, float mx)
{
    (void)user;
    if (!s_vk_dbounds_ok) return 0;
    s_vk_db[0] = mn; s_vk_db[1] = mx < mn ? mn : mx;
    return 1;
}
static void vk_eng_draw_ex_body(rsx_topology topology, const void* vertices, VkBuffer pvb, VkDeviceSize pvo,
                                u32 vertex_count, u32 stride, const u32* indices, VkBuffer pib, VkDeviceSize pio,
                                u32 index_count);
/* (pcr) PS3_PC_RENDER bit 32: the draw being recorded is draw_raw's (its vertices one array per attribute in the
 * guest's formats, `bytes` long); fail: it had no twin pipeline yet (the body recorded nothing). */
static struct { int on, fail; const rsx_be_raw_attr* a; u32 n, bytes; } s_rawd;
static u32 vk_eng_color_snapshot(void* user, u32 surface);
static VkDescriptorSet s_fbfin_cur;   /* [res] the input-attachment set of the draw being recorded */
/* [res] a pipeline whose units read their own target (vk_res_fbf_rewrite):
 * each gets a copy of its attachment, taken before this draw, for the draw. */
static void vk_eng_draw_ex_inner(rsx_topology topology, const void* vertices, VkBuffer pvb, VkDeviceSize pvo,
                                 u32 vertex_count, u32 stride, const u32* indices, VkBuffer pib, VkDeviceSize pio,
                                 u32 index_count)
{
#ifdef RX1_DUAL
    vk_dual_draw_hook_at(vertex_count, index_count);   /* (gp1) the dual check: the first run's attachments copied aside first */
#endif
    const vk_eng_pipe* P =(s_e2.pipeline && s_e2.pipeline <= VK_ENG_MAX_PIPE) ? &s_epipe[s_e2.pipeline - 1] : NULL;
    if (P && P->used && P->fbf_in) {
        /* [res] input attachments: the set naming the bound targets, found
         * (or made) here, outside any render pass; the body binds it and puts
         * the by-region barrier in front of the draw */
        s_fbfin_cur = vk_fbfin_set(s_eng_bound.rt, s_eng_bound.nrt);
        if (s_fbfin_cur)
            vk_eng_draw_ex_body(topology, vertices, pvb, pvo, vertex_count, stride, indices, pib, pio, index_count);
        else if (!(s_res.warned & 8u)) { s_res.warned |= 8u; VK_LOG("engine: no input-attachment set for a draw: skipped\n"); }
        s_fbfin_cur = VK_NULL_HANDLE;
        return;
    }
    if (!P || !P->used || !P->fbf_mask) {
        vk_eng_draw_ex_body(topology, vertices, pvb, pvo, vertex_count, stride, indices, pib, pio, index_count);
        return;
    }
    u32 saved[sizeof s_e2.tex / sizeof s_e2.tex[0]];
    memcpy(saved, s_e2.tex, sizeof saved);
    const u32 saved_mask = s_e2.tex_mask;
    int ok = 1;
    for (u32 u = 0; u < 16u && u < sizeof saved / sizeof saved[0] && ok; u++) {
        if (!((P->fbf_mask >> u) & 1u)) continue;
        const u32 k = P->fbf_att[u];
        const u32 rt = k < s_eng_bound.nrt ? s_eng_bound.rt[k] : 0u;
        const u32 snap = rt ? vk_eng_color_snapshot(NULL, rt) : 0u;
        if (!snap) { ok = 0; break; }
        s_e2.tex[u] = snap;
        s_e2.tex_mask |= 1u << u;
    }
    if (ok) vk_eng_draw_ex_body(topology, vertices, pvb, pvo, vertex_count, stride, indices, pib, pio, index_count);
    else if (!(s_res.warned & 1u)) { s_res.warned |= 1u; VK_LOG("engine: no copy of a target its draw reads: draw skipped\n"); }
    memcpy(s_e2.tex, saved, sizeof saved);
    s_e2.tex_mask = saved_mask;
}
/* PS3RECOMP_VK_MERGE_STATS: the backend's whole draw, timed */
static void vk_eng_draw_ex(rsx_topology topology, const void* vertices, VkBuffer pvb, VkDeviceSize pvo,
                           u32 vertex_count, u32 stride, const u32* indices, VkBuffer pib, VkDeviceSize pio,
                           u32 index_count)
{
    if (__builtin_expect(s_mg.on != 0, 0) && vk_mg_on()) {
        const u64 t0 = vk_mg_tsc();
        vk_eng_draw_ex_inner(topology, vertices, pvb, pvo, vertex_count, stride, indices, pib, pio, index_count);
        s_mg.t_be += vk_mg_tsc() - t0;
        return;
    }
    vk_eng_draw_ex_inner(topology, vertices, pvb, pvo, vertex_count, stride, indices, pib, pio, index_count);
}
#include "vk_upscale_log.inc"                       /* [up] PS3RECOMP_UP_LOG */
static void vk_eng_draw_ex_body(rsx_topology topology, const void* vertices, VkBuffer pvb, VkDeviceSize pvo,
                                u32 vertex_count, u32 stride, const u32* indices, VkBuffer pib, VkDeviceSize pio,
                                u32 index_count)
{
    VK_BST(0);
    s_fdt.valid = 0;   /* (fastdraw) a draw that records its own way leaves a token below, or none */
    /* (edge2) PS3RECOMP_EDGE_GPU: a pipeline with vertex binding 1 draws only with the binding edge_bind armed */
    const vk_eng_pipe* P1 = (s_e2.pipeline && s_e2.pipeline <= VK_ENG_MAX_PIPE) ? &s_epipe[s_e2.pipeline - 1] : NULL;
    const int eg1 = P1 && P1->used && P1->b1slots;
    VkBuffer eg_buf = VK_NULL_HANDLE; VkDeviceSize eg_off = 0;
    if (__builtin_expect(eg1 || s_eg.armed, 0)) {
        const int ok = s_eg.armed && !s_eg.fail;
        eg_buf = s_eg.b1; eg_off = s_eg.b1off;
        s_eg.armed = 0;
        if (eg1 && !ok) { s_eg.n_nob1++; rsx_edge_gpu_count(RSX_EDGE_C_NO_B1, 1); return; }
    }
    if (!s_e2.pipeline || (!eg1 && !vertices && !pvb) || !vertex_count || (!stride && !eg1)) return;
    if (topology < RSX_TOPOLOGY_POINTS || topology > RSX_TOPOLOGY_TRIANGLE_STRIP) return;
    vk_eng_pipe* P = &s_epipe[s_e2.pipeline - 1];
    if (!P->used || stride != VK_EG_STRIDE0(P->stride)) return;   /* (edge2) b1: the low bits */

    /* Targets: every member of a set is target A's size (engine contract). */
    const u32 n = s_eng_bound.nrt;
    if (n < 1 || n != P->rt_count) {
        if (!(s_e2.warned & 16u)) { VK_LOG("engine: draw with %u colour targets for a %u-target pipeline skipped\n", n, P->rt_count); s_e2.warned |= 16u; }
        return;
    }
    vk_eng_obj* rt0 = vk_eng_get(s_eng_bound.rt[0], VK_ENG_COLOR);
    if (!rt0) return;
    for (u32 i = 1; i < n; i++)
        if (!vk_eng_get(s_eng_bound.rt[i], VK_ENG_COLOR)) return;
    vk_rtd_note(s_eng_bound.rt, n);
    vk_rtd_note_tex(s_e2.tex, s_e2.tex_mask);
    const u32 w = rt0->w, h = rt0->h;
    vk_eng_obj* zo = vk_eng_get(s_eng_bound.depth, VK_ENG_DEPTH);
    if (s_res.on) {   /* [res] diagnostics: a pass whose pixels do not map one way */
        if (zo && zo->scaled != rt0->scaled && !rt0->kept && !(s_res.warned & 2u)) {   /* (fx12) a kept one is meant to */
            s_res.warned |= 2u;
            VK_LOG("engine: [res] a %ux%u %s colour target drawn with a %ux%u %s depth target (first; more not logged)\n",
                   rt0->gw, rt0->gh, rt0->scaled ? "scaled" : "unscaled", zo->gw, zo->gh, zo->scaled ? "scaled" : "unscaled");
        }
        if (rt0->scaled == 2 && P->res_wpos && s_up.n_wpos++ < 4u)   /* [up] WPOS is divided by the internal scale */
            VK_LOG("engine: [up] a program reading WPOS draws into a display buffer after the composite (%u)\n", s_up.n_wpos);
        if (!rt0->scaled && P->res_wpos && !(s_res.warned & 4u)) {
            s_res.warned |= 4u;
            VK_LOG("engine: [res] a program reading WPOS draws into the unscaled %ux%u target (first; more not logged)\n",
                   rt0->gw, rt0->gh);
        }
    }
    if (rt0->scaled == 2) vk_up_log_draw(rt0, P, w, h);   /* [up] PS3RECOMP_UP_LOG */
    vk_eng_obj* const zfit = (zo && zo->w >= w && zo->h >= h) ? zo : NULL;
    /* [aa] PS3RECOMP_MSAA: this pass into the targets' multisampled twins
     * (msn samples, resolved at its end) or 1x into the targets, as before */
    const u32 msn = s_ms.n > 1u ? vk_ms_pass(P, n, zfit, w, h) : 1u;
    VkImageView dview = VK_NULL_HANDLE;
    u32 dkey = 0xFFFFFFFFu;
    if (msn == 1u) {
        const VkImageView upz = (!zfit && rt0->scaled == 2) ? vk_up_depth_view() : VK_NULL_HANDLE;   /* [up] */
        dview = zfit ? zfit->im.view : upz ? upz : vk_eng_scratch_depth(w, h);
        if (!dview) return;
        dkey = zfit ? s_eng_bound.depth : upz ? 0xFFFFFFFEu : 0xFFFFFFFFu;
    }
    VK_BST(1);

    /* [aa] PS3RECOMP_ZEQ_BIAS=<units>: a single-target LEQUAL draw into the
     * display-size depth (the forward re-draws after the deferred composite:
     * the masts' ropes) moves that many depth units closer, so it passes on
     * the depth its G-buffer twin wrote even when the two programs' positions
     * differ by a few ULPs. The G-buffer (MRT) draws keep their depth. */
    float bias_c = s_e2.bias_const, bias_s = s_e2.bias_slope;
    if (__builtin_expect(s_zeq.units != 0.0f, 0) && bias_c == 0.0f && bias_s == 0.0f && n == 1u && zfit &&
        P->rs.depth_test && P->rs.depth_func == 0x0203u && zfit->gw == s_vk.width && zfit->gh == s_vk.height) {
        bias_c = -s_zeq.units;
        s_zeq.draws++;
    }
    const int use_bias = bias_c != 0.0f || bias_s != 0.0f;
    const u32 vk_idx = ((s_e2.depth_clamp && s_vk_depth_clamp_ok) ? 1u : 0u) | (use_bias ? 2u : 0u) |
                       (msn > 1u ? 4u : 0u);                                  /* [aa] the MSAA variant */
    VkPipeline pipe = __builtin_expect(s_rawd.on, 0) ? vk_eng_variant_raw(P, (u32)topology - 1u, vk_idx)   /* (pcr) */
                                                     : vk_eng_variant(P, (u32)topology - 1u, vk_idx);
    if (__builtin_expect(s_rawd.on, 0) && !pipe) { s_rawd.fail = 1; return; }   /* (pcr) draw_raw expands it */
    VkRenderPass rp = msn > 1u ? vk_ms_render_pass(n) : vk_eng_render_pass(n);
    VkFramebuffer fb = msn > 1u ? vk_ms_framebuffer(rp, s_eng_bound.rt, n, zfit, s_eng_bound.depth, w, h)
                                : vk_eng_framebuffer(rp, s_eng_bound.rt, n, dview, dkey, w, h);
    if (!pipe || !rp || !fb) return;
    if (s_ms.n > 1u) {                         /* [aa] counted; a 1x draw marks what it writes */
        if (msn > 1u) s_ms.draw_ms++;
        else { s_ms.draw_1x++; vk_ms_note_1x(P, n, zfit, w, h); }
    }
    VK_BST(2);

    const VkDeviceSize vbytes = !vertices ? 0 : __builtin_expect(s_rawd.on, 0) ? (VkDeviceSize)s_rawd.bytes   /* (pcr) */
                                                                                : (VkDeviceSize)vertex_count * stride;
    const VkDeviceSize ibytes = (indices && index_count) ? (VkDeviceSize)index_count * 4u : 0;
    const int has_idx = index_count && (indices || pib);
    const int batched = vk_batch_on() && vk_batch_shadow();
    VkBuffer vbuf = s_vk.vertices.buf, ibuf = s_e2.indices.buf;
    VkDeviceSize voff = 0, ioff = 0;
    VkDescriptorSet set = s_g.set;
    VkDeviceSize ubase = 0;                    /* the constant window: dynamic offsets */
    VkDeviceSize ps_dyn = s_g.ps_off;          /* (rsx-vtx) the fragment block's own offset */
    int fd_ranged = 0;                         /* (fastdraw) the token wants the ranged constant path */
    if (batched) {
        VkDeviceSize uoff = 0;
        /* The VS file whole (programs index it freely) and the PS bytes bound
         * -- the descriptor ranges cover exactly that much. A ranged VS block
         * (bind_vs_constants_range): the descriptor window still starts at an
         * aligned base and spans the whole file, but only the rows read, the
         * tail and the PS constants are written, and the reservation starts at
         * the first row read -- the rows below it, which the program never
         * reads, may be another draw's bytes. (fastdraw) vk_eng_ub/vk_eng_cwin:
         * this code, shared with the fast record. */
        VkDeviceSize ub, lead;
        const int ranged = vk_eng_ub(&ub, &lead);
        fd_ranged = ranged;
        const u32 epoch0 = s_dset_gen;
        const VkDeviceSize ucur0 = s_batch.ucur;
        if (vk_batch_reserve(vbytes, ibytes, ub - lead, &voff, &ioff, &uoff) ||
            !(set = vk_eng_batch_set(s_batch.uarena.buf)))
            return;
        if (vertices) memcpy((u8*)s_batch.varena.ptr + voff, vertices, (size_t)vbytes);
        if (ibytes) memcpy((u8*)s_batch.iarena.ptr + ioff, indices, (size_t)ibytes);
        VK_BST(3);
        if (ranged) {
            if (vk_eng_cwin(uoff, lead, ub, epoch0, ucur0, &uoff, &ps_dyn)) return;
        } else {
            memcpy((u8*)s_batch.uarena.ptr + uoff, s_batch.shadow, (size_t)ub);
            ps_dyn = uoff + s_g.ps_off;
        }
        ubase = uoff;
        vbuf = vertices ? s_batch.varena.buf : pvb;
        voff = vertices ? voff : pvo;
        ibuf = indices ? s_batch.iarena.buf : pib;
        ioff = indices ? ioff : pio;
    } else {
        if (vertices) {
            if (vk_ensure_vertex_buffer(vbytes)) return;
            memcpy(s_vk.vertices.ptr, vertices, (size_t)vbytes);
            vbuf = s_vk.vertices.buf;
        } else { vbuf = pvb; voff = pvo; }
        if (ibytes) {
            if (vk_eng_ensure_indices(ibytes)) return;
            memcpy(s_e2.indices.ptr, indices, (size_t)ibytes);
            ibuf = s_e2.indices.buf;
        } else if (pib) { ibuf = pib; ioff = pio; }
        vk_eng_write_descriptors();
    }
    VK_BST(4);

    /* Batched, a draw into the framebuffer of the pass left open by the draw
     * before continues that pass: draws inside one pass are ordered against
     * each other's attachment writes by the rasterizer, so the barriers and
     * the pass are paid once per run of draws, not per draw. A draw that
     * samples one of the pass's own targets breaks the run (a new pass behind
     * a barrier), which is what every draw got before. */
    int cont = 0;
    if (batched && s_batch.rp_open && s_batch.rp_fb == fb && s_batch.rp_rp == rp) {
        cont = 1;
        for (u32 u = 0; u < RSX_MAX_TEXTURES && cont; u++) {
            if (!((s_e2.tex_mask >> u) & 1u)) continue;
            u32 t = s_e2.tex[u];
            if (!t || t >= VK_ENG_MAX_OBJ) continue;
            if (s_eobj[t].kind == VK_ENG_VIEW) t = s_eobj[t].surface;
            if (t == s_eng_bound.depth) cont = 0;
            for (u32 i = 0; i < n; i++) if (t == s_eng_bound.rt[i]) cont = 0;
        }
    }
    if (cont) {
        s_batch.merged++;
    } else {
        if (vk_begin()) return;                 /* batched: ends the pass left open */
        if (batched) vk_ms_split();             /* (midsub) no pass open: the frame so far may go to the GPU now */
        /* Unbatched, everything submitted before is complete (each submission
         * is waited on); batched, a global barrier orders this pass after
         * everything recorded before it (it may sample what that rendered).
         * Either way the image barriers order the surfaces it draws into. */
        /* PS3RECOMP_VK_BARRIER_MODE (measurement only, not correct rendering): 1 = no global
         * barrier at an engine pass start, 2 = and no per-target barriers either. */
        static int bm = -1;
        if (bm < 0) { const char* e = getenv("PS3RECOMP_VK_BARRIER_MODE"); bm = e ? atoi(e) : 0; }
        if (__builtin_expect(s_hz_on < 0, 0)) {
            const char* e = getenv("PS3_VK_PASSDEP"); s_hz_on = !(e && *e == '0');
            fprintf(stderr, "[RSX vulkan] engine pass starts with no dependency on the work since the last full barrier skip it: %s (PS3_VK_PASSDEP)\n",
                    s_hz_on ? "on" : "off");
        }
        int indep = 0;
        if (batched) {
            int smp = 0, ww = 0, wr = 0;
            const int other = t_vk_other != s_hz_other_ref || s_hz_other_thr != &t_vk_other;
            for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
                if (!((s_e2.tex_mask >> u) & 1u)) continue;
                const u32 t = hz_surf(s_e2.tex[u]);
                if (t && s_hz_ws[t] == s_hz_ep) smp = 1;
            }
            for (u32 i = 0; i <= n; i++) {
                const u32 a = i < n ? s_eng_bound.rt[i] : s_eng_bound.depth;
                if (!a || a >= VK_HZ_N) continue;
                if (s_hz_ws[a] == s_hz_ep) ww = 1;
                if (s_hz_rs[a] == s_hz_ep) wr = 1;
            }
            indep = s_hz_on > 0 && bm < 1 && !smp && !ww && !wr && !other && s_hz_cb == s_vk.cmd && s_hz_bar_gen == s_hz_gen;
            if (s_bsite_on > 0) {
                static VkFramebuffer last_fb;
                s_hz_n[0]++; if (smp) s_hz_n[1]++; if (ww) s_hz_n[2]++; if (wr) s_hz_n[3]++; if (!smp && !ww && !wr) s_hz_n[4]++;
                if (fb == last_fb) s_hz_n[5]++;
                if (indep) s_hz_n[6]++;
                if (other) s_hz_n[7]++;
                if (other && !smp && !ww && !wr) vk_oline_note(t_vk_other_line);   /* (night) only the other work kept it */
                last_fb = fb;
            }
        }
        if (batched && bm < 1 && !indep) vk_barrier_all();
        if (batched)
            for (u32 i = 0; i <= n; i++) { const u32 a = i < n ? s_eng_bound.rt[i] : s_eng_bound.depth; if (a && a < VK_HZ_N) s_hz_ws[a] = s_hz_ep; }
        if (bm < 2 && !indep)
        for (u32 i = 0; i < n; i++)
            vk_barrier_image(s_eobj[s_eng_bound.rt[i]].im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        if (msn > 1u) {                        /* [aa] the twins the pass draws into */
            if (bm < 2 && !indep)
                for (u32 i = 0; i < n; i++)
                    vk_barrier_image(s_eobj[s_eng_bound.rt[i]].ms.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            s_ms.pass_ms++;
        } else if (s_ms.n > 1u) s_ms.pass_1x++;
        VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = rp, .framebuffer = fb,
                                      .renderArea = { { 0, 0 }, { w, h } } };
#ifdef CP1_GPU_DIAG
        s_gp_rp_id = s_gp_id = (n & 7u) << 26 | (s_eng_bound.depth & 0x1FFFu) << 13 | (s_eng_bound.rt[0] & 0x1FFFu);   /* (cp1/gpu2) */
#endif
        vk_gprof_stamp(GP_GAP, w, h);
        if (__builtin_expect(s_gp.on == 3, 0) && s_gp.frames % 600u == 300u) {   /* (drawmerge) name the passes */
            VK_LOG("[gpu-pass] pass %ux%u: %u target(s) fmt %d %d %d %d, depth fmt %d%s, msaa %u\n", s_gp_pass_ord * 4u, h, n,
                   n > 0 ? (int)s_eobj[s_eng_bound.rt[0]].im.fmt : -1, n > 1 ? (int)s_eobj[s_eng_bound.rt[1]].im.fmt : -1,
                   n > 2 ? (int)s_eobj[s_eng_bound.rt[2]].im.fmt : -1, n > 3 ? (int)s_eobj[s_eng_bound.rt[3]].im.fmt : -1,
                   zfit ? (int)zfit->im.fmt : -1, zfit ? "" : " (scratch)", msn);
        }
        pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        if (batched) { s_batch.rp_open = 1; s_batch.rp_fb = fb; s_batch.rp_rp = rp; s_batch.rp_w = w; s_batch.rp_h = h; }
        if (batched && (indep || s_hz_other_ref + 1u == t_vk_other)) hz_mark_ref();   /* its own pass begin is not other work */
        s_ecs.valid = 0;
    }
    VK_BST(5);
    if (batched) vk_hz_stamp_samples();
#ifdef CP1_GPU_DIAG
    if (__builtin_expect(s_gp.detail >= 3, 0) && s_batch.rp_open) {   /* (gp1) =3: a group of draws ends at a pipeline change */
        const u32 ep = s_e2.pipeline;
        if (s_gpg_draws && ep != s_gpg_pipe) {
            s_gp_id = s_gp_rp_id; s_gp_cur_fp = s_gpg_fp; s_gpg_draws = 0;
            vk_gprof_stamp(GP_DRAWS, s_batch.rp_w, s_batch.rp_h);
        }
        if (ep != s_gpg_pipe) { s_gpg_pipe = ep; s_gpg_fp = g_eng_gp_fph[ep & 32767u]; }
        s_gpg_draws++;
    }
#endif
    const u64 mg_t0 = s_mg.on > 0 ? vk_mg_tsc() : 0;   /* PS3RECOMP_VK_MERGE_STATS */
    static int filt = -1;
    if (filt < 0) { const char* e = getenv("PS3RECOMP_VK_STATE_FILTER"); filt = !(e && e[0] == '0'); }
    const int known = filt && s_ecs.valid;
    u32 rec = 0;   /* (fastdraw) VERIFY: which state this draw recorded (s_fdc.rec) */
    if (!known || s_ecs.pipe != pipe) { pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); rec |= 1u;
#ifdef RX1_DUAL
        /* (gp1) the zd check's change test: a pipeline that can change depth or stencil values, bound with this depth */
        if (s_eng_bound.depth && vk_rs_writes_ds(&P->rs)) s_dual_zw[s_eng_bound.depth & 8191u]++;
#endif
    }
    else s_ecs_skipped++;
    if (P->rs.depth_bounds && s_vk_dbounds_ok) {   /* (M3) every draw: its own bounds, read from its registers */
        float b[2]; rsx_draw_engine_depth_bounds(b); pvkCmdSetDepthBounds(s_vk.cmd, b[0], b[1]);
    }
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    /* [wide] the title's HUD (set_hud 1) into a scaled target: its guest
     * pixels at one scale in the target's 16:9 rectangle (vk_wide_pin_rect),
     * 1 = y's scale, 2 = x's; 0 = x and y at their own scales */
    u32 pin_ox = 0u, pin_oy = 0u;
    const int pin = (s_wide.pin && rt0->scaled) ? vk_wide_pin_rect_t(rt0->scaled == 2, rt0->gw, rt0->gh, rt0->w, rt0->h, &pin_ox, &pin_oy) : 0;
    if (s_e2.have_vp && s_e2.vp[2] > 0.0f && s_e2.vp[3] > 0.0f) {
        const float k = rt0->scaled == 2 ? s_up.ky : rt0->scaled ? s_res.s : 1.0f;   /* [res] the guest's pixels in the target's ([up]) */
        const float kx = rt0->scaled == 2 ? s_up.kx : rt0->scaled ? s_res.sx : 1.0f;   /* [wide] == k at 16:9 */
        if (pin) {
            const float kp = rt0->scaled == 2 ? (pin == 1 ? s_up.ky : s_up.kx) : pin == 1 ? s_res.s : s_res.sx;   /* (ui1) a twin: s_up's */
            vp.x = (float)pin_ox + s_e2.vp[0] * kp; vp.y = (float)pin_oy + s_e2.vp[1] * kp;
            vp.width = s_e2.vp[2] * kp; vp.height = s_e2.vp[3] * kp;
        } else {
            vp.x = s_e2.vp[0] * kx; vp.y = s_e2.vp[1] * k; vp.width = s_e2.vp[2] * kx; vp.height = s_e2.vp[3] * k;
        }
    }
    VkRect2D sc = { { 0, 0 }, { w, h } };
    if (s_e2.have_sc) {                       /* clamped: Vulkan rejects negative or over-size */
        /* [res] both edges rounded as vk_res_px sizes the target, so a
         * scissor that reaches the surface's edge still ends on it (Metal's
         * eng_set_scissor); an empty one stays empty */
        u32 sx = s_e2.sc[0], sy = s_e2.sc[1], sx1 = s_e2.sc[0] + s_e2.sc[2], sy1 = s_e2.sc[1] + s_e2.sc[3];
        if (pin) {   /* [wide] the HUD: both axes at the pin's scale, offset into its rectangle */
            u32 (*const px)(u32) = rt0->scaled == 2 ? (pin == 1 ? vk_up_px : vk_up_px_x) : pin == 1 ? vk_res_px : vk_res_px_x;   /* (ui1) */
            sx1 = pin_ox + (s_e2.sc[2] ? px(sx1) : px(sx));
            sy1 = pin_oy + (s_e2.sc[3] ? px(sy1) : px(sy));
            sx = pin_ox + px(sx); sy = pin_oy + px(sy);
        } else if (rt0->scaled) {   /* [up] a display buffer at its own scale */
            sx1 = s_e2.sc[2] ? vk_res_obj_px_x(rt0, sx1) : vk_res_obj_px_x(rt0, sx);   /* [wide] x apart */
            sy1 = s_e2.sc[3] ? vk_res_obj_px(rt0, sy1) : vk_res_obj_px(rt0, sy);
            sx = vk_res_obj_px_x(rt0, sx); sy = vk_res_obj_px(rt0, sy);
        }
        u32 x0 = sx < w ? sx : w, y0 = sy < h ? sy : h;
        u32 x1 = sx1, y1 = sy1;
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
        sc.extent.width = x1 > x0 ? x1 - x0 : 0; sc.extent.height = y1 > y0 ? y1 - y0 : 0;
    }
    if (!known || memcmp(&s_ecs.vp, &vp, sizeof vp)) { pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp); rec |= 2u; }
    if (!known || memcmp(&s_ecs.sc, &sc, sizeof sc)) { pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc); rec |= 4u; }
    const u32 sref = s_e2.stencil_ref & 0xFFu;
    if (!known || s_ecs.sref != sref) {
        pvkCmdSetStencilReference(s_vk.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, sref); rec |= 8u; }
    int bias_set = known && s_ecs.bias_set;
    if (use_bias && (!bias_set || s_ecs.bc != bias_c || s_ecs.bs != bias_s)) {
        pvkCmdSetDepthBias(s_vk.cmd, bias_c, 0.0f, bias_s);
        bias_set = 1; s_ecs.bc = bias_c; s_ecs.bs = bias_s; rec |= 16u;
    }
    if (!use_bias) {   /* PS3RECOMP_VK_BIAS_RESET: this pipeline's depth bias is static */
        int br = __atomic_load_n(&s_bias_reset, __ATOMIC_RELAXED);
        if (__builtin_expect(br < 0, 0)) br = ps3_toggle_watch(PS3T_VK_BIAS_RESET, vk_bias_reset_set) != 0;
        if (br) bias_set = 0;
    }
    { const u32 dyn[2] = { (u32)ubase, (u32)ps_dyn };
      pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout,
                               0, 1, &set, 2, dyn); }
    if (P->skin) {   /* (m4) the skinning twin's buffers; a twin with no data of its own draws nothing */
        if (!s_skb.pending) { s_skb.n_nodata++; return; }
        pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_skb.pl, 1, 1, &s_skb.set, 2, s_skb.off);
        s_skb.pending = 0; s_skb.n_bound++;
    }
    if (P->fbf_in && s_fbfin_cur && s_ropt.pl) {
        /* [res] PS3RECOMP_VK_FBF=input: the targets as input attachments, and
         * what the draws before this one wrote made visible at each pixel (the
         * render pass's by-region self-dependency) -- what the copy taken
         * before the draw gave, inside the pass */
        pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_ropt.pl, 1, 1, &s_fbfin_cur, 0, NULL);
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT,
                              1, &mb, 0, NULL, 0, NULL);
    }
    int32_t vofs = 0;
    if (__builtin_expect(eg1, 0)) {            /* (edge2) both bindings at their own offsets: no vertexOffset */
        if (vk_edge_rearm(&eg_buf, &eg_off)) { rsx_edge_gpu_count(RSX_EDGE_C_NO_B1, 1); return; }   /* a flush since edge_bind: the job again */
        if (VK_EG_STRIDE0(P->stride)) { pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &vbuf, &voff); s_ecs.vb = vbuf; s_ecs.vo = voff; }
        pvkCmdBindVertexBuffers(s_vk.cmd, 1, 1, &eg_buf, &eg_off);
    } else if (__builtin_expect(s_rawd.on, 0)) {   /* (pcr) draw_raw: one binding per attribute, the formats the guest wrote */
        VkVertexInputBindingDescription2EXT bd[VK_GUEST_ATTRS];
        VkVertexInputAttributeDescription2EXT ad[VK_GUEST_ATTRS];
        VkBuffer bb[VK_GUEST_ATTRS]; VkDeviceSize bo[VK_GUEST_ATTRS];
        const u32 na = s_rawd.n;
        for (u32 i = 0; i < na; i++) {
            const rsx_be_raw_attr* a = &s_rawd.a[i];
            bd[i] = (VkVertexInputBindingDescription2EXT){ .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
                .binding = i, .stride = a->stride, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1 };
            ad[i] = (VkVertexInputAttributeDescription2EXT){ .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                .location = a->slot, .binding = i, .format = vk_raw_format(a->type, a->size), .offset = 0 };
            bb[i] = vbuf; bo[i] = voff + a->offset;
        }
        vk_cmd_setvi(s_vk.cmd, na, bd, na, ad);
        pvkCmdBindVertexBuffers(s_vk.cmd, 0, na, bb, bo);
        s_ecs.vb = VK_NULL_HANDLE; s_ecs.vo = 0;   /* binding 0 is not a classic draw's any more */
    } else
    vofs = vk_bind_vb_at(vbuf, voff, stride, known && !P->skin);     /* (deck) PS3RECOMP_VK_DRAW_OFFSETS; (m4) vertex index = row */
    const u32 ifirst = has_idx ? vk_bind_ib_at(ibuf, ioff, known) : 0u;
    s_ecs.valid = batched;                     /* unbatched, every draw is its own pass */
    s_ecs.pipe = pipe; s_ecs.vp = vp; s_ecs.sc = sc; s_ecs.sref = sref; s_ecs.bias_set = bias_set;
    if (!has_idx && !known) { s_ecs.ib = VK_NULL_HANDLE; s_ecs.io = 0; }
    if (has_idx) {
        pvkCmdDrawIndexed(s_vk.cmd, index_count, 1, ifirst, vofs, 0);
    } else {
        pvkCmdDraw(s_vk.cmd, vertex_count, 1, (u32)vofs, 0);
    }
    if (P->sblend) {                            /* FUNC_ADD_SIGNED: the negative half */
        VkPipeline npipe = vk_eng_variant_ex(P, (u32)topology - 1u, vk_idx, 1);
        if (npipe) {
            pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, npipe);
            s_ecs.pipe = npipe;
            if (has_idx) pvkCmdDrawIndexed(s_vk.cmd, index_count, 1, ifirst, vofs, 0);
            else         pvkCmdDraw(s_vk.cmd, vertex_count, 1, (u32)vofs, 0);
        }
    }
#ifdef R8_CHECK   /* (r8) the R5 check's capture is compiled only into check builds (CEXTRA=-DR8_CHECK): this function keeps its PGO profile */
    if (__builtin_expect(s_r5c.arm != VK_NULL_HANDLE, 0) && set == s_r5c.arm) {   /* (r8) R5 check: this draw */
        u32 kk = 0;
        for (u32 c = 1; c <= RSX_BE_MAX_COLOR_TARGETS && !kk; c++) if (s_e2.rp[c] && s_e2.rp[c] == s_batch.rp_rp) kk = c;
        if (batched && s_batch.rp_open && kk && has_idx && !P->sblend && !P->fbf_in && !P->skin && !P->fbf_mask && s_r5c.ncap < VK_R5C_MAX) {
            vk_r5c_cap* c = &s_r5c.cap[s_r5c.ncap++];
            c->rp = s_batch.rp_rp; c->w = s_batch.rp_w; c->h = s_batch.rp_h; c->k = kk;
            c->pipe = pipe; c->set[0] = set; c->set[1] = s_r5c.fresh; c->dyn[0] = (u32)ubase; c->dyn[1] = (u32)ps_dyn;
            c->vb = s_ecs.vb; c->vo = s_ecs.vo; c->ib = s_ecs.ib; c->io = s_ecs.io;
            c->vp = vp; c->sc = sc; c->sref = sref; c->bias = use_bias; c->bc = bias_c; c->bs = bias_s;
            c->icount = index_count; c->ifirst = ifirst; c->vofs = vofs;
        } else s_r5c.skipped++;
        s_r5c.arm = VK_NULL_HANDLE;
    }
#endif
    VK_BST(6);
    if (__builtin_expect(s_fdc.on, 0)) {   /* (fastdraw) VERIFY: what this draw recorded */
        s_fdc.drawn = 1; s_fdc.cont = cont; s_fdc.known = known; s_fdc.rec = rec;
        s_fdc.special = !batched || P->sblend || P->fbf_in || P->skin || P->fbf_mask;
        s_fdc.pipe = pipe; s_fdc.set = set; s_fdc.vp = vp; s_fdc.sc = sc; s_fdc.sref = sref;
        s_fdc.vb = vbuf; s_fdc.vo = voff; s_fdc.ib = has_idx ? ibuf : VK_NULL_HANDLE; s_fdc.io = has_idx ? ioff : 0;
        s_fdc.icount = index_count;
    }
    /* (fastdraw) the token: this draw is one the next may repeat when it went
     * into the batch's open pass from persistent buffers, through the state
     * filter and a ranged VS block, with nothing special (signed blend, input
     * attachments, target copies, the RT dump), and does not sample a target
     * of its own pass (the next draw would break the pass again) */
    if (s_fdb.on > 0 && batched && filt && fd_ranged && has_idx && !vertices && !indices && pib && !eg1 &&
        !P->sblend && !P->fbf_in && !P->skin && !P->fbf_mask && s_rtd.phase != 1 && s_batch.rp_open &&
        s_batch.rp_fb == fb && s_batch.rp_rp == rp) {
        int self = 0;
        for (u32 u = 0; !cont && u < RSX_MAX_TEXTURES && !self; u++) {   /* as the pass check above */
            if (!((s_e2.tex_mask >> u) & 1u)) continue;
            u32 t = s_e2.tex[u];
            if (!t || t >= VK_ENG_MAX_OBJ) continue;
            if (s_eobj[t].kind == VK_ENG_VIEW) t = s_eobj[t].surface;
            if (t == s_eng_bound.depth) self = 1;
            for (u32 i = 0; i < n; i++) if (t == s_eng_bound.rt[i]) self = 1;
        }
        if (!self) {
            s_fdt.epoch = s_vk_bind_epoch; s_fdt.tex_epoch = s_vk_tex_epoch; s_fdt.pid = s_e2.pipeline; s_fdt.topology = (u32)topology; s_fdt.stride = stride;
            s_fdt.dset_gen = s_dset_gen; s_fdt.eobj_gen = s_eobj_gen; s_fdt.vs_bytes = s_e2.vs_bytes; s_fdt.ps_bytes = s_e2.ps_bytes;
            s_fdt.sref = sref; s_fdt.aniso = vk_postfx_aniso();
            s_fdt.pipe = pipe; s_fdt.rp = rp; s_fdt.fb = fb; s_fdt.set = set; s_fdt.ubuf = s_batch.uarena.buf;
            s_fdt.vp = vp; s_fdt.sc = sc;
            s_fdt.tidx = (u32)topology - 1u; s_fdt.vidx = vk_idx; s_fdt.dm_pipe = VK_NULL_HANDLE;
            s_fdt.valid = 1;
        }
    }
    if (s_mg.on > 0) {   /* PS3RECOMP_VK_MERGE_STATS: counting only */
        s_mg.t_rec += vk_mg_tsc() - mg_t0;
        const vk_mg_draw md = { .pipe = pipe, .vp = vp, .sc = sc, .sref = sref,
                                .d0 = (u32)ubase, .d1 = (u32)ps_dyn, .stride = stride,
                                .bias = use_bias, .idx = has_idx, .bc = bias_c, .bs = bias_s,
                                .set = set, .vb = vbuf, .ib = has_idx ? ibuf : VK_NULL_HANDLE, .vo = voff,
                                .io = has_idx ? ioff : 0, .ic = has_idx ? index_count : vertex_count };
        vk_mg_note(&md, cont, !batched || P->sblend || P->fbf_in || P->skin, !vertices);
    }
    if (batched) {
        s_batch.draws++;                        /* the pass stays open in the batch */
        if (s_rtd.phase == 1) vk_rtd_after_draw(s_eng_bound.rt, n);
        return;
    }
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_submit_and_wait();
}
static void vk_eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                        u32 stride, const u32* indices, u32 index_count)
{
    (void)user;
    if (!vertices) return;
    vk_eng_draw_ex(topology, vertices, VK_NULL_HANDLE, 0, vertex_count, stride, indices, VK_NULL_HANDLE, 0, index_count);
}
static void vk_eng_draw_vbuf(void* user, rsx_topology topology, u32 vb, u32 vertex_count, u32 stride,
                             const u32* indices, u32 index_count)
{
    (void)user;
    VkBuffer b; VkDeviceSize o;
    if (!vk_vb_get(vb, (VkDeviceSize)vertex_count * stride, &b, &o)) return;
    vk_eng_draw_ex(topology, NULL, b, o, vertex_count, stride, indices, VK_NULL_HANDLE, 0, index_count);
}
static void vk_eng_draw_vbuf_ib(void* user, rsx_topology topology, u32 vb, u32 vertex_count, u32 stride,
                                u32 ib, u32 index_count)
{
    (void)user;
    VkBuffer b, ibb; VkDeviceSize o, io;
    if (!index_count || !vk_vb_get(vb, (VkDeviceSize)vertex_count * stride, &b, &o) ||
        !vk_vb_get(ib, (VkDeviceSize)index_count * 4u, &ibb, &io)) return;
    vk_eng_draw_ex(topology, NULL, b, o, vertex_count, stride, NULL, ibb, io, index_count);
}

/* ---- (pcr) PS3_PC_RENDER bit 32: draw_raw ---------------------------------------
 * The engine hands the draw's vertices as the guest wrote them (byte order swapped, one array per attribute,
 * rsx_be_raw_attr) and the GPU converts them: the bound pipeline's twin with dynamic vertex input
 * (vk_eng_variant_raw) reads each attribute in its own format. No twin yet (a pipeline worker builds it; #171), a pipeline
 * that draws twice or copies targets, or no batching: the vertices are expanded here to the float4 layout the
 * pipeline reads and drawn as always (vk_raw_expand), so every draw is drawn. [pcr-raw] counts. */
static u8* s_raw_xbuf;
static u64 s_raw_xcap;
static int vk_raw_expand(const rsx_be_raw_attr* attrs, u32 nattr, const u8* data, u32 vcount, u32 stride)
{
    const u64 need = (u64)vcount * stride;
    if (need > s_raw_xcap) {
        u64 cap = s_raw_xcap ? s_raw_xcap : (1u << 16);
        while (cap < need) cap *= 2u;
        u8* nb = (u8*)realloc(s_raw_xbuf, (size_t)cap);
        if (!nb) return 0;
        s_raw_xbuf = nb; s_raw_xcap = cap;
    }
    for (u32 i = 0; i < nattr; i++) {
        const rsx_be_raw_attr* a = &attrs[i];
        const u8* src = data + a->offset;
        float* dst = (float*)(s_raw_xbuf + (size_t)a->slot * 16u);
        const u32 z = a->size, t = a->type;
        for (u32 v = 0; v < vcount; v++, src += a->stride, dst = (float*)((u8*)dst + stride)) {
            float o[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            for (u32 k = 0; k < z && k < 4u; k++) {
                switch (t) {
                case 1: { s16 q; memcpy(&q, src + k * 2u, 2); o[k] = (float)q / 32767.0f; break; }
                case 2: memcpy(&o[k], src + k * 4u, 4); break;
                case 3: { u16 h; memcpy(&h, src + k * 2u, 2);
                          const u32 sg = (u32)(h >> 15) << 31, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
                          const u32 bits = e == 0 ? sg : e == 31 ? (sg | 0x7F800000u | (m << 13)) : (sg | ((e + 112u) << 23) | (m << 13));
                          memcpy(&o[k], &bits, 4); break; }
                case 4: o[k] = src[k] / 255.0f; break;
                case 5: { s16 q; memcpy(&q, src + k * 2u, 2); o[k] = (float)q; break; }
                case 7: o[k] = (float)src[k]; break;
                default: break;
                }
            }
            memcpy(dst, o, 16);
        }
    }
    return 1;
}
/* GitHub #157 / #162: every attribute's format is one the device reads (and PS3_PC_RAW_FORMATS keeps) */
static int vk_raw_fmts_ok(const rsx_be_raw_attr* attrs, u32 nattr)
{
    for (u32 i = 0; i < nattr; i++) {
        const u32 t = attrs[i].type, z = attrs[i].size;
        if (t > 7u || z < 1u || z > 4u || !(s_raw_fmts & (1u << (t * 4u + z - 1u)))) return 0;
    }
    return 1;
}
static void vk_eng_draw_raw(void* user, rsx_topology topology, const rsx_be_raw_attr* attrs, u32 nattr,
                            const void* data, u32 bytes, u32 vertex_count, const u32* indices, u32 index_count)
{
    (void)user;
    if (!data || !vertex_count || !nattr) return;
    const vk_eng_pipe* P = (s_e2.pipeline && s_e2.pipeline <= VK_ENG_MAX_PIPE) ? &s_epipe[s_e2.pipeline - 1] : NULL;
    if (!P || !P->used || !P->stride) return;
    const u32 stride = P->stride;
    int why = 0;   /* 0 raw; 1 no device support; 2 the pipeline's kind; 3 not batched; 4 shape */
    if (!s_vk_setvi || !s_raw_fmts || !vk_raw_fmts_ok(attrs, nattr)) why = 1;
    else if (P->sblend || P->fbf_in || P->fbf_mask) why = 2;
    else if (!(vk_batch_on() && vk_batch_shadow())) why = 3;
    else if (P->nslots != nattr || stride != nattr * 16u) why = 4;
    if (!why) {
        s_rawd.on = 1; s_rawd.fail = 0; s_rawd.a = attrs; s_rawd.n = nattr; s_rawd.bytes = bytes;
        vk_eng_draw_ex(topology, data, VK_NULL_HANDLE, 0, vertex_count, stride, indices, VK_NULL_HANDLE, 0, index_count);
        s_rawd.on = 0;
        if (!s_rawd.fail) { s_raw_n[0]++; return; }
        why = 5;   /* no twin yet */
    }
    s_raw_n[6]++;   /* expanded */
    if (why == 1) s_raw_n[1]++; else if (why == 2 || why == 4) s_raw_n[2]++; else if (why == 3) s_raw_n[3]++; else s_raw_n[7]++;
    if (!vk_raw_expand(attrs, nattr, (const u8*)data, vertex_count, stride)) return;
    vk_eng_draw_ex(topology, s_raw_xbuf, VK_NULL_HANDLE, 0, vertex_count, stride, indices, VK_NULL_HANDLE, 0, index_count);
}
/* (small spoons 2) draw_raw_ib: draw_raw over a resident index buffer. Only the GPU-converted way (the twin): a draw
 * that would be expanded is left to the engine (0 drawn: the caller's capture keeps it on the engine's path). */
static int s_raw_ib_fail;
static void vk_eng_draw_raw_ib(void* user, rsx_topology topology, const rsx_be_raw_attr* attrs, u32 nattr,
                               const void* data, u32 bytes, u32 vertex_count, u32 ib, u32 index_count)
{
    (void)user;
    s_raw_ib_fail = 1;
    if (!data || !vertex_count || !nattr || !index_count) return;
    const vk_eng_pipe* P = (s_e2.pipeline && s_e2.pipeline <= VK_ENG_MAX_PIPE) ? &s_epipe[s_e2.pipeline - 1] : NULL;
    if (!P || !P->used || !P->stride || !s_vk_setvi || !s_raw_fmts || P->sblend || P->fbf_in || P->fbf_mask ||
        !(vk_batch_on() && vk_batch_shadow()) || P->nslots != nattr || P->stride != nattr * 16u || !vk_raw_fmts_ok(attrs, nattr)) return;
    VkBuffer ibb; VkDeviceSize io;
    if (!vk_vb_get(ib, (VkDeviceSize)index_count * 4u, &ibb, &io)) return;
    s_rawd.on = 1; s_rawd.fail = 0; s_rawd.a = attrs; s_rawd.n = nattr; s_rawd.bytes = bytes;
    vk_eng_draw_ex(topology, data, VK_NULL_HANDLE, 0, vertex_count, P->stride, NULL, ibb, io, index_count);
    s_rawd.on = 0;
    if (!s_rawd.fail) { s_raw_n[0]++; s_raw_ib_fail = 0; }
}
int rsx_vk_raw_ib_failed(void) { return s_raw_ib_fail; }
static u32 vk_eng_raw_formats(void* user) { (void)user; return s_vk_setvi ? s_raw_fmts : 0u; }
static void vk_prep_report(void)
{
    static u64 ph, pm, pr; static u32 pmade, ptaken, pmiss;
    const u64 h = s_texpool_hit - ph, m = s_texpool_miss - pm;
    if (h + m)
        fprintf(stderr, "[tex-prep] 600 frames: %llu new textures, %llu of them reused a released one (%llu with a new view), "
                "%llu made by the driver; pool %u textures / %llu MB; spare 16 MB blocks made %u, taken %u, missed %u\n",
                (unsigned long long)(h + m), (unsigned long long)h, (unsigned long long)(s_texpool_review - pr),
                (unsigned long long)m, s_texpool_n, (unsigned long long)(s_texpool_kb >> 10),
                s_tsp.made - pmade, s_tsp.taken - ptaken, s_tsp.missed - pmiss);
    ph = s_texpool_hit; pm = s_texpool_miss; pr = s_texpool_review;
    pmade = s_tsp.made; ptaken = s_tsp.taken; pmiss = s_tsp.missed;
}
static void vk_raw_report(void)
{
    static u32 nf;
    if (!(++nf % 600u)) vk_prep_report();
    if (nf % 600u || !(s_raw_n[0] | s_raw_n[6])) return;
    fprintf(stderr, "[pcr-raw] backend, 600 frames: %llu GPU-converted draws, %llu expanded (no device %llu, pipeline kind "
            "%llu, unbatched %llu, twin not built yet %llu); twins built %llu, failed %llu\n",
            (unsigned long long)s_raw_n[0], (unsigned long long)s_raw_n[6], (unsigned long long)s_raw_n[1],
            (unsigned long long)s_raw_n[2], (unsigned long long)s_raw_n[3], (unsigned long long)s_raw_n[7],
            (unsigned long long)s_raw_n[4], (unsigned long long)s_raw_n[5]);
    s_raw_n[0] = s_raw_n[1] = s_raw_n[2] = s_raw_n[3] = s_raw_n[6] = s_raw_n[7] = 0;
}

/* ---- (fastdraw) draw_vbuf_ib_again (see s_fdt) -------------------------------- */
static void vk_fd_init(void)
{
    const char* e = getenv("PS3RECOMP_ENG_FASTDRAW");
    const char* b = getenv("PS3RECOMP_VK_FASTDRAW");
    const char* v = getenv("PS3RECOMP_ENG_FASTDRAW_VERIFY");
    s_fdb.on = !(e && e[0] == '0') && !(b && b[0] == '0');
    s_fdb.verify = (s_fdb.on && v && v[0] && v[0] != '0') ? (atoi(v) >= 2 ? 2 : 1) : 0;   /* 2: the fast record run too */
    const char* f2 = getenv("PS3RECOMP_FASTDRAW2");
    s_fdb.two = !(f2 && f2[0] == '0');
    s_fdt.valid = 0;
}
/* 0: the token holds for this draw (what may stop it: g_eng_fd_be's slots);
 * ub / lead: its uniform window (vk_eng_ub) */
static int vk_fd_check(rsx_topology topology, u32 stride, VkDeviceSize* ub_out, VkDeviceSize* lead_out, int* tex_out)
{
    *tex_out = 0;
    if (!s_fdt.valid) return 1;                                         /* the last draw was none to repeat */
    if (s_fdt.epoch != s_vk_bind_epoch || s_e2.pipeline != s_fdt.pid) return 2;   /* a bind or set since */
    if (s_vk_dbounds_ok && s_e2.pipeline && s_epipe[s_e2.pipeline - 1].rs.depth_bounds) return 2;   /* (M3) its bounds: the full path */
    if (s_fdt.tex_epoch != s_vk_tex_epoch) {                            /* (S1) a texture bind since */
        if (!vk_texfast_on()) return 2;
        *tex_out = 1;
    }
    if (!s_batch.recording || !s_batch.rp_open || s_batch.rp_fb != s_fdt.fb || s_batch.rp_rp != s_fdt.rp ||
        !s_ecs.valid || (s_ecs.pipe != s_fdt.pipe && (!s_fdt.dm_pipe || s_ecs.pipe != s_fdt.dm_pipe))) return 3;            /* the pass ended */
    if (s_dset_gen != s_fdt.dset_gen || s_eobj_gen != s_fdt.eobj_gen || s_batch.uarena.buf != s_fdt.ubuf) return 4;
    if ((u32)topology != s_fdt.topology || stride != s_fdt.stride || !s_e2.vs_ranged ||
        s_e2.vs_bytes != s_fdt.vs_bytes || s_e2.ps_bytes != s_fdt.ps_bytes || s_rtd.phase == 1 ||
        vk_postfx_aniso() != s_fdt.aniso) return 5;
    /* room for the uniform window without a flush (vk_batch_reserve's own
     * test for no vertex and no index bytes): a flush would take the set */
    VkDeviceSize ub, lead;
    if (!vk_eng_ub(&ub, &lead) || !s_batch.ualign) return 5;
    *ub_out = ub; *lead_out = lead;
    const VkDeviceSize vc = (s_batch.vcur + 15u) & ~(VkDeviceSize)15u;
    const VkDeviceSize ic = (s_batch.icur + 3u) & ~(VkDeviceSize)3u;
    const VkDeviceSize uc = (s_batch.ucur + s_batch.ualign - 1u) / s_batch.ualign * s_batch.ualign;
    if (!s_batch.varena.buf || !s_batch.iarena.buf || !s_batch.uarena.buf || vc > s_batch.varena.size ||
        ic + 4u > s_batch.iarena.size || uc + (ub - lead) > s_batch.uarena.size || s_batch.dsets >= VK_BATCH_SETS)
        return 6;
    return 0;
}
/* (S1) A texture draw on the token: the units must not sample a target of the token's pass (the body's pass check),
 * then the new units' set (vk_eng_batch_set, as the body finds it: same buffer, block sizes, pipeline) becomes the
 * token's. 0: done; else g_eng_fd_tex's slot of why not (the whole body then: it finds the same set again). */
static int vk_fd_tex_set(void)
{
    const u32 n = s_eng_bound.nrt;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        if (!((s_e2.tex_mask >> u) & 1u)) continue;
        u32 t = s_e2.tex[u];
        if (!t || t >= VK_ENG_MAX_OBJ) continue;
        if (s_eobj[t].kind == VK_ENG_VIEW) t = s_eobj[t].surface;
        if (t == s_eng_bound.depth) return 1;
        for (u32 i = 0; i < n; i++) if (t == s_eng_bound.rt[i]) return 1;
    }
    const VkDescriptorSet set = vk_eng_batch_set(s_batch.uarena.buf);
    if (!set || s_dset_gen != s_fdt.dset_gen || s_eobj_gen != s_fdt.eobj_gen || !s_batch.rp_open) return 2;
    s_fdt.set = set; s_fdt.tex_epoch = s_vk_tex_epoch;
    return 0;
}
/* The fast record: what vk_eng_draw_ex_body records for a draw its token
 * describes -- the arenas' reservation and constant windows (its own code),
 * the pass continued, the descriptor set with this draw's offsets, the
 * buffers where they differ, the draw; pipeline, viewport, scissor, stencil
 * reference and depth bias are the pass's already (s_ecs == the token's). */
static void vk_fd_record(u32 vb, u32 vertex_count, u32 stride, u32 ib, u32 index_count, VkDeviceSize ub, VkDeviceSize lead)
{
    VkBuffer b, ibb; VkDeviceSize o, io;
    if (!index_count || !vk_vb_get(vb, (VkDeviceSize)vertex_count * stride, &b, &o) ||
        !vk_vb_get(ib, (VkDeviceSize)index_count * 4u, &ibb, &io)) return;   /* as draw_vbuf_ib */
    VkDeviceSize vo, iox, uoff, ubase, ps_dyn;
    const u32 epoch0 = s_dset_gen;
    const VkDeviceSize ucur0 = s_batch.ucur;
    if (vk_batch_reserve(0, 0, ub - lead, &vo, &iox, &uoff)) return;   /* vk_fd_check: cannot fail */
    if (vk_eng_cwin(uoff, lead, ub, epoch0, ucur0, &ubase, &ps_dyn)) return;   /* as the body */
    VK_BST(4);
    vk_hz_stamp_samples();                                                /* (small spoons 6) */
    s_batch.merged++;                                                     /* the pass continued */
    const u64 mg_t0 = s_mg.on > 0 ? vk_mg_tsc() : 0;
    /* (drawmerge) PS3_PC_DMERGE bit 1: the token pipeline's draw twin reads the vertex window by instance index */
    VkPipeline tw = VK_NULL_HANDLE; VkDescriptorSet s1 = VK_NULL_HANDLE;
    if (__builtin_expect(s_dmg.on != 0, 0) && (vk_dmg_on() & 1) && s_fdt.pid && s_fdt.pid <= VK_ENG_MAX_PIPE &&
        !s_fdb.verify && !(ubase & 15u)) {
        vk_eng_pipe* P = &s_epipe[s_fdt.pid - 1u];
        if (s_fdt.tidx < VK_ENG_TOPOLOGIES && s_fdt.vidx < 8u && s_fdt.pipe == P->variant[s_fdt.tidx][s_fdt.vidx] &&
            (tw = vk_dmg_twin(P, s_fdt.tidx, s_fdt.vidx)) != VK_NULL_HANDLE && !(s1 = vk_dmg_set1())) tw = VK_NULL_HANDLE;
    }
    if (tw) {
        if (s_ecs.pipe != tw) { pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tw); s_ecs.pipe = tw; s_fdt.dm_pipe = tw; }
        if (!(s_dmg.b_valid && s_dmg.b_cmd == s_vk.cmd && s_dmg.b_set == s_fdt.set && s_dmg.b_d1 == (u32)ps_dyn &&
              s_dmg.b_set1 == s1 && s_dmg.b_dsb == s_vk_dsb_seq && s_dmg.b_dgen == s_dset_gen)) {
            const VkDescriptorSet two[2] = { s_fdt.set, s1 };
            const u32 dyn[2] = { (u32)ubase, (u32)ps_dyn };
            pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_dmg.pl, 0, 2, two, 2, dyn);
            s_dmg.b_valid = 1; s_dmg.b_cmd = s_vk.cmd; s_dmg.b_set = s_fdt.set; s_dmg.b_d1 = (u32)ps_dyn;
            s_dmg.b_set1 = s1; s_dmg.b_dsb = s_vk_dsb_seq; s_dmg.b_dgen = s_dset_gen;
            s_dmg.n_bind++;
        } else s_dmg.n_skip++;
        s_dm.valid = 0;                                                   /* the set-reuse memo: another bind */
        const u32 vcs_b = (u32)(s_vcs[2] + s_vcs[3]);
        const int32_t dvofs = vk_bind_vb_at(b, o, stride, 1);
        const u32 difirst = vk_bind_ib_at(ibb, io, 1);
        vk_dmg_draw(tw, index_count, difirst, dvofs, (u32)(ubase >> 4), (u32)(s_vcs[2] + s_vcs[3]) != vcs_b);
        s_dmg.n_draw++;
        VK_BST(6);
        s_batch.draws++;
        return;
    }
    if (s_ecs.pipe != s_fdt.pipe) {   /* (drawmerge) the twin was bound: the token's own pipeline again */
        pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_fdt.pipe); s_ecs.pipe = s_fdt.pipe;
    }
    { const u32 dyn[2] = { (u32)ubase, (u32)ps_dyn };
      if (!vk_dm_same(dyn))   /* (draw-merge) PS3RECOMP_VK_SET_REUSE: not when this set is bound with these offsets */
          pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout, 0, 1, &s_fdt.set, 2, dyn);
      vk_dm_bound(dyn); }
    const int32_t vofs = vk_bind_vb_at(b, o, stride, 1);              /* (deck) PS3RECOMP_VK_DRAW_OFFSETS */
    const u32 ifirst = vk_bind_ib_at(ibb, io, 1);
    vk_dm_draw(ifirst, index_count, vofs);
    pvkCmdDrawIndexed(s_vk.cmd, index_count, 1, ifirst, vofs, 0);
    vk_dm_drawn();
    VK_BST(6);
    if (s_mg.on > 0) {   /* PS3RECOMP_VK_MERGE_STATS, as the body counts it */
        s_mg.t_rec += vk_mg_tsc() - mg_t0;
        const vk_mg_draw md = { .pipe = s_fdt.pipe, .vp = s_fdt.vp, .sc = s_fdt.sc, .sref = s_fdt.sref,
                                .d0 = (u32)ubase, .d1 = (u32)ps_dyn, .stride = stride,
                                .bias = s_e2.bias_const != 0.0f || s_e2.bias_slope != 0.0f, .idx = 1,
                                .bc = s_e2.bias_const, .bs = s_e2.bias_slope,
                                .set = s_fdt.set, .vb = b, .ib = ibb, .vo = o, .io = io, .ic = index_count };
        vk_mg_note(&md, 1, 0, 1);
    }
    s_batch.draws++;                                                      /* the pass stays open */
}
/* VERIFY=2: the commands a draw records, caught (s_fdcap.fwd: and recorded,
 * else not) -- the fast record's dry run and the whole body's real one are
 * compared command by command. Every command either can record is caught. */
typedef struct { u64 op; u64 a[6]; } vk_fdcmd;   /* no padding: compared with memcmp */
static struct { int fwd; u32 n; vk_fdcmd c[24]; } s_fdcap;
/* Only the verifying thread's commands are caught: another thread recording
 * meanwhile (the present path) goes straight through, recorded as always. */
#ifdef _WIN32
static __declspec(thread) int t_fdcap;
#else
static __thread int t_fdcap;
#endif
static volatile long s_fdcap_foreign;   /* commands of another thread while the catchers were in place */
static void vk_fdcap_foreign(u32 op)
{
    if (__atomic_fetch_add(&s_fdcap_foreign, 1, __ATOMIC_RELAXED) < 4)
#ifdef _WIN32
        fprintf(stderr, "[fastdraw-verify] note: thread %lu recorded command %u while the RSX thread was inside a"
                        " checked draw (passed through, not caught)\n", (unsigned long)GetCurrentThreadId(), op);
#else
        fprintf(stderr, "[fastdraw-verify] note: another thread recorded command %u while the RSX thread was inside a"
                        " checked draw (passed through, not caught)\n", op);
#endif
}
#define VK_FDMINE(op, fwd_call) do { if (!t_fdcap) { vk_fdcap_foreign(op); fwd_call; return; } } while (0)
static void vk_fdcap_add(u32 op, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    if (s_fdcap.n < 24u) { vk_fdcmd* c = &s_fdcap.c[s_fdcap.n]; c->op = op;
        c->a[0] = a0; c->a[1] = a1; c->a[2] = a2; c->a[3] = a3; c->a[4] = a4; c->a[5] = a5; }
    s_fdcap.n++;
}
#define VK_FDH(x) ((u64)(uintptr_t)(x))
static PFN_vkCmdBindDescriptorSets s_fdo_bds; static PFN_vkCmdBindVertexBuffers s_fdo_bvb;
static PFN_vkCmdBindIndexBuffer s_fdo_bib; static PFN_vkCmdDrawIndexed s_fdo_di; static PFN_vkCmdDraw s_fdo_d;
static PFN_vkCmdBindPipeline s_fdo_bp; static PFN_vkCmdSetViewport s_fdo_vp; static PFN_vkCmdSetScissor s_fdo_sc;
static PFN_vkCmdSetStencilReference s_fdo_sr; static PFN_vkCmdSetDepthBias s_fdo_db; static PFN_vkCmdPipelineBarrier s_fdo_pb;
static PFN_vkCmdBeginRenderPass s_fdo_brp; static PFN_vkCmdEndRenderPass s_fdo_erp; static PFN_vkCmdWriteTimestamp s_fdo_ts;
static PFN_vkCmdPushConstants s_fdo_pc;
static void VKAPI_PTR vk_fdc_bds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t f, uint32_t n,
                                 const VkDescriptorSet* sets, uint32_t nd, const uint32_t* d)
{ VK_FDMINE(1, s_fdo_bds(cb, bp, l, f, n, sets, nd, d)); vk_fdcap_add(1, bp, VK_FDH(l), f | ((u64)n << 32), n ? VK_FDH(sets[0]) : 0, nd, nd ? (d[0] | ((u64)(nd > 1 ? d[1] : 0) << 32)) : 0);
  if (s_fdcap.fwd) s_fdo_bds(cb, bp, l, f, n, sets, nd, d); }
static void VKAPI_PTR vk_fdc_bvb(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkBuffer* b, const VkDeviceSize* o)
{ VK_FDMINE(2, s_fdo_bvb(cb, f, n, b, o)); vk_fdcap_add(2, f, n, n ? VK_FDH(b[0]) : 0, n ? o[0] : 0, 0, 0); if (s_fdcap.fwd) s_fdo_bvb(cb, f, n, b, o); }
static void VKAPI_PTR vk_fdc_bib(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t)
{ VK_FDMINE(3, s_fdo_bib(cb, b, o, t)); vk_fdcap_add(3, VK_FDH(b), o, t, 0, 0, 0); if (s_fdcap.fwd) s_fdo_bib(cb, b, o, t); }
static void VKAPI_PTR vk_fdc_di(VkCommandBuffer cb, uint32_t n, uint32_t i, uint32_t f, int32_t vo, uint32_t fi)
{ VK_FDMINE(4, s_fdo_di(cb, n, i, f, vo, fi)); vk_fdcap_add(4, n, i, f, (u64)(u32)vo, fi, 0); if (s_fdcap.fwd) s_fdo_di(cb, n, i, f, vo, fi); }
static void VKAPI_PTR vk_fdc_d(VkCommandBuffer cb, uint32_t n, uint32_t i, uint32_t f, uint32_t fi)
{ VK_FDMINE(5, s_fdo_d(cb, n, i, f, fi)); vk_fdcap_add(5, n, i, f, fi, 0, 0); if (s_fdcap.fwd) s_fdo_d(cb, n, i, f, fi); }
static void VKAPI_PTR vk_fdc_bp(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p)
{ VK_FDMINE(6, s_fdo_bp(cb, bp, p)); vk_fdcap_add(6, bp, VK_FDH(p), 0, 0, 0, 0); if (s_fdcap.fwd) s_fdo_bp(cb, bp, p); }
static void VKAPI_PTR vk_fdc_vp(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkViewport* v)
{ VK_FDMINE(7, s_fdo_vp(cb, f, n, v)); u64 h[3] = { 0, 0, 0 }; if (n) memcpy(h, v, sizeof *v < sizeof h ? sizeof *v : sizeof h);
  vk_fdcap_add(7, f, n, h[0], h[1], h[2], 0); if (s_fdcap.fwd) s_fdo_vp(cb, f, n, v); }
static void VKAPI_PTR vk_fdc_sc(VkCommandBuffer cb, uint32_t f, uint32_t n, const VkRect2D* r)
{ VK_FDMINE(8, s_fdo_sc(cb, f, n, r)); u64 h[2] = { 0, 0 }; if (n) memcpy(h, r, sizeof *r < sizeof h ? sizeof *r : sizeof h);
  vk_fdcap_add(8, f, n, h[0], h[1], 0, 0); if (s_fdcap.fwd) s_fdo_sc(cb, f, n, r); }
static void VKAPI_PTR vk_fdc_sr(VkCommandBuffer cb, VkStencilFaceFlags m, uint32_t r)
{ VK_FDMINE(9, s_fdo_sr(cb, m, r)); vk_fdcap_add(9, m, r, 0, 0, 0, 0); if (s_fdcap.fwd) s_fdo_sr(cb, m, r); }
static void VKAPI_PTR vk_fdc_db(VkCommandBuffer cb, float c, float cl, float sl)
{ VK_FDMINE(10, s_fdo_db(cb, c, cl, sl)); u32 a, b2, c2; memcpy(&a, &c, 4); memcpy(&b2, &cl, 4); memcpy(&c2, &sl, 4);
  vk_fdcap_add(10, a, b2, c2, 0, 0, 0); if (s_fdcap.fwd) s_fdo_db(cb, c, cl, sl); }
static void VKAPI_PTR vk_fdc_pb(VkCommandBuffer cb, VkPipelineStageFlags s0, VkPipelineStageFlags d0, VkDependencyFlags df,
                                uint32_t nm, const VkMemoryBarrier* mb, uint32_t nb, const VkBufferMemoryBarrier* bb,
                                uint32_t ni, const VkImageMemoryBarrier* ib)
{ VK_FDMINE(11, s_fdo_pb(cb, s0, d0, df, nm, mb, nb, bb, ni, ib)); vk_fdcap_add(11, s0, d0, df, nm, nb, ni ? VK_FDH(ib[0].image) : 0); if (s_fdcap.fwd) s_fdo_pb(cb, s0, d0, df, nm, mb, nb, bb, ni, ib); }
static void VKAPI_PTR vk_fdc_brp(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents sc)
{ VK_FDMINE(12, s_fdo_brp(cb, bi, sc)); vk_fdcap_add(12, VK_FDH(bi->renderPass), VK_FDH(bi->framebuffer), sc, 0, 0, 0); if (s_fdcap.fwd) s_fdo_brp(cb, bi, sc); }
static void VKAPI_PTR vk_fdc_erp(VkCommandBuffer cb) { VK_FDMINE(13, s_fdo_erp(cb)); vk_fdcap_add(13, 0, 0, 0, 0, 0, 0); if (s_fdcap.fwd) s_fdo_erp(cb); }
static void VKAPI_PTR vk_fdc_ts(VkCommandBuffer cb, VkPipelineStageFlagBits st, VkQueryPool q, uint32_t i)
{ VK_FDMINE(14, s_fdo_ts(cb, st, q, i)); vk_fdcap_add(14, st, VK_FDH(q), i, 0, 0, 0); if (s_fdcap.fwd) s_fdo_ts(cb, st, q, i); }
static void VKAPI_PTR vk_fdc_pc(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t o, uint32_t n, const void* v)
{ VK_FDMINE(15, s_fdo_pc(cb, l, st, o, n, v)); vk_fdcap_add(15, VK_FDH(l), st, o, n, 0, 0); if (s_fdcap.fwd) s_fdo_pc(cb, l, st, o, n, v); }
/* 1: the catchers in place of the entry points (fwd: and forwarding); 0: back */
static void vk_fdcap_set(int on, int fwd)
{
    s_fdcap.fwd = fwd; s_fdcap.n = 0;
    t_fdcap = on;
#define VK_FDSW(name, stub, save) if (on) { if (p##name != stub) save = p##name; p##name = stub; } else if (p##name == stub) p##name = save;
    VK_FDSW(vkCmdBindDescriptorSets, vk_fdc_bds, s_fdo_bds) VK_FDSW(vkCmdBindVertexBuffers, vk_fdc_bvb, s_fdo_bvb)
    VK_FDSW(vkCmdBindIndexBuffer, vk_fdc_bib, s_fdo_bib) VK_FDSW(vkCmdDrawIndexed, vk_fdc_di, s_fdo_di)
    VK_FDSW(vkCmdDraw, vk_fdc_d, s_fdo_d) VK_FDSW(vkCmdBindPipeline, vk_fdc_bp, s_fdo_bp)
    VK_FDSW(vkCmdSetViewport, vk_fdc_vp, s_fdo_vp) VK_FDSW(vkCmdSetScissor, vk_fdc_sc, s_fdo_sc)
    VK_FDSW(vkCmdSetStencilReference, vk_fdc_sr, s_fdo_sr) VK_FDSW(vkCmdSetDepthBias, vk_fdc_db, s_fdo_db)
    VK_FDSW(vkCmdPipelineBarrier, vk_fdc_pb, s_fdo_pb) VK_FDSW(vkCmdBeginRenderPass, vk_fdc_brp, s_fdo_brp)
    VK_FDSW(vkCmdEndRenderPass, vk_fdc_erp, s_fdo_erp) VK_FDSW(vkCmdWriteTimestamp, vk_fdc_ts, s_fdo_ts)
    VK_FDSW(vkCmdPushConstants, vk_fdc_pc, s_fdo_pc)
#undef VK_FDSW
}
/* What a record leaves in the backend (VERIFY=2 compares the fast record's and the body's). */
typedef struct {
    VkDeviceSize vcur, icur, ucur; u64 merged, draws; u32 dsets;
    int rp_open; VkFramebuffer rp_fb; VkRenderPass rp_rp;
    __typeof__(s_ecs) ecs;
    __typeof__(s_cm) cm;
} vk_fdstate;
static void vk_fdstate_get(vk_fdstate* t)
{
    t->vcur = s_batch.vcur; t->icur = s_batch.icur; t->ucur = s_batch.ucur;
    t->merged = s_batch.merged; t->draws = s_batch.draws; t->dsets = s_batch.dsets;
    t->rp_open = s_batch.rp_open; t->rp_fb = s_batch.rp_fb; t->rp_rp = s_batch.rp_rp;
    t->ecs = s_ecs; t->cm = s_cm;
}
static void vk_fdstate_put(const vk_fdstate* t)
{
    s_batch.vcur = t->vcur; s_batch.icur = t->icur; s_batch.ucur = t->ucur;
    s_batch.merged = t->merged; s_batch.draws = t->draws; s_batch.dsets = t->dsets;
    s_batch.rp_open = t->rp_open; s_batch.rp_fb = t->rp_fb; s_batch.rp_rp = t->rp_rp;
    s_ecs = t->ecs; s_cm = t->cm;
}
static void vk_fd_record(u32 vb, u32 vertex_count, u32 stride, u32 ib, u32 index_count, VkDeviceSize ub, VkDeviceSize lead);

/* VERIFY: the whole body records the draw; what the fast record would have
 * recorded is compared with it (VERIFY=2: the fast record itself is run first,
 * dry, and its commands and the state it leaves are compared with the body's) */
static void vk_fd_verify(void* user, rsx_topology topology, u32 vb, u32 vertex_count, u32 stride, u32 ib, u32 index_count)
{
    /* VERIFY=2: the fast record, dry (its state put back after) */
    const int dry = s_fdb.verify >= 2 && s_mg.on <= 0;
    vk_fdcmd fast_c[24]; u32 fast_n = 0;
    static vk_fdstate st0, st_fast, st_full;
    if (dry) {
        VkDeviceSize ub = 0, lead = 0;
        vk_eng_ub(&ub, &lead);
        vk_fdstate_get(&st0);
        vk_fdcap_set(1, 0);
        vk_fd_record(vb, vertex_count, stride, ib, index_count, ub, lead);
        fast_n = s_fdcap.n; memcpy(fast_c, s_fdcap.c, sizeof fast_c);
        vk_fdstate_get(&st_fast);
        vk_fdstate_put(&st0);
        vk_fdcap_set(1, 1);   /* the body: caught and recorded */
    }
    VkBuffer b = VK_NULL_HANDLE, ibb = VK_NULL_HANDLE; VkDeviceSize o = 0, io = 0;
    const int ok = index_count && vk_vb_get(vb, (VkDeviceSize)vertex_count * stride, &b, &o) &&
                   vk_vb_get(ib, (VkDeviceSize)index_count * 4u, &ibb, &io);
    const VkPipeline pipe = s_fdt.pipe; const VkDescriptorSet set = s_fdt.set;
    const VkViewport vp = s_fdt.vp; const VkRect2D sc = s_fdt.sc; const u32 sref = s_fdt.sref;
    memset(&s_fdc, 0, sizeof s_fdc);
    s_fdc.on = 1;
    vk_eng_draw_vbuf_ib(user, topology, vb, vertex_count, stride, ib, index_count);
    s_fdc.on = 0;
    g_eng_fd_be[8]++;
    if (dry) {   /* VERIFY=2: the two command streams and what each left */
        const u32 full_n = s_fdcap.n;
        vk_fdcap_set(0, 0);
        vk_fdstate_get(&st_full);
        g_eng_fd2[4]++;
        char dw[200]; int dp = 0; dw[0] = 0;
#define FD_DW(cond, name) do { if (cond) dp += snprintf(dw + dp, sizeof dw - (size_t)dp, "%s%s", dp ? " " : "", name); } while (0)
        FD_DW(fast_n != full_n || fast_n > 24u || memcmp(fast_c, s_fdcap.c, (size_t)(fast_n < 24u ? fast_n : 24u) * sizeof fast_c[0]),
              "commands");
        FD_DW(st_fast.vcur != st_full.vcur || st_fast.icur != st_full.icur || st_fast.ucur != st_full.ucur, "arena-cursors");
        FD_DW(st_fast.merged != st_full.merged || st_fast.draws != st_full.draws || st_fast.dsets != st_full.dsets, "batch-counts");
        FD_DW(st_fast.rp_open != st_full.rp_open || st_fast.rp_fb != st_full.rp_fb || st_fast.rp_rp != st_full.rp_rp, "pass");
        FD_DW(memcmp(&st_fast.ecs, &st_full.ecs, sizeof st_fast.ecs), "recorded-state");
        FD_DW(memcmp(&st_fast.cm, &st_full.cm, sizeof st_fast.cm), "constant-windows");
#undef FD_DW
        if (dp) {
            g_eng_fd2[5]++;
            static u32 nd2;
            if (nd2++ < 64u || !(nd2 & 1023u)) {
                fprintf(stderr, "[fastdraw-verify] backend dry #%u: the fast record itself left something else than the whole"
                                " body (%s; commands %u vs %u", nd2, dw, fast_n, full_n);
                for (u32 i = 0; i < fast_n && i < 6u; i++) fprintf(stderr, "%s f%u", i ? "" : ":", (u32)fast_c[i].op);
                for (u32 i = 0; i < full_n && i < 6u; i++) fprintf(stderr, " b%u", (u32)s_fdcap.c[i].op);
                fprintf(stderr, ")\n");
            }
        }
    }
    char w[256]; int wp = 0; w[0] = 0;
#define FD_W(cond, name) do { if (cond) wp += snprintf(w + wp, sizeof w - (size_t)wp, "%s%s", wp ? " " : "", name); } while (0)
    FD_W(ok != s_fdc.drawn, "drawn");
    if (ok && s_fdc.drawn) {
        FD_W(!s_fdc.cont, "pass-not-continued");
        FD_W(!s_fdc.known || s_fdc.special, "special");
        FD_W(s_fdc.rec, "dynamic-state-recorded");
        FD_W(s_fdc.pipe != pipe, "pipeline");
        FD_W(s_fdc.set != set, "descriptor-set");
        FD_W(memcmp(&s_fdc.vp, &vp, sizeof vp), "viewport");
        FD_W(memcmp(&s_fdc.sc, &sc, sizeof sc), "scissor");
        FD_W(s_fdc.sref != sref, "stencil-ref");
        FD_W(s_fdc.vb != b || s_fdc.vo != o || s_fdc.ib != ibb || s_fdc.io != io || s_fdc.icount != index_count, "buffers");
    }
#undef FD_W
    if (!wp) return;
    g_eng_fd_be[7]++;
    static u32 nd;
    if (nd++ >= 64u && (nd & 1023u)) return;
    fprintf(stderr, "[fastdraw-verify] backend #%u: the whole draw differs from the fast record (%s; rec 0x%X)\n", nd, w, s_fdc.rec);
}
static void vk_eng_draw_vbuf_ib_again(void* user, rsx_topology topology, u32 vb, u32 vertex_count, u32 stride,
                                      u32 ib, u32 index_count)
{
    VkDeviceSize ub = 0, lead = 0;
    int tex = 0;
    const int why = s_fdb.on > 0 ? vk_fd_check(topology, stride, &ub, &lead, &tex) : 5;
    if (why) {
        g_eng_fd_be[why]++;
        vk_eng_draw_vbuf_ib(user, topology, vb, vertex_count, stride, ib, index_count);
        return;
    }
    if (tex) {   /* (S1) the new units' set on the token */
        const int tw = vk_fd_tex_set();
        if (tw) {
            g_eng_fd_tex[tw]++;
            vk_eng_draw_vbuf_ib(user, topology, vb, vertex_count, stride, ib, index_count);
            return;
        }
        g_eng_fd_tex[0]++;
    }
    if (s_fdb.verify) { vk_fd_verify(user, topology, vb, vertex_count, stride, ib, index_count); return; }
    g_eng_fd_be[0]++;
    if (__builtin_expect(s_mg.on != 0, 0) && vk_mg_on()) {   /* PS3RECOMP_VK_MERGE_STATS: the backend's draw, timed */
        const u64 t0 = vk_mg_tsc();
        vk_fd_record(vb, vertex_count, stride, ib, index_count, ub, lead);
        s_mg.t_be += vk_mg_tsc() - t0;
        return;
    }
    vk_fd_record(vb, vertex_count, stride, ib, index_count, ub, lead);
}

/* ---- E5: the GPU light path -----------------------------------------------
 * color_snapshot, light_pass, ssao_pass and depth_snapshot_rgba8: what the
 * engine's PS3RECOMP_ENG_GPU_LIGHT and PS3RECOMP_ENG_GPU_SSAO paths run on
 * (rsx_draw_engine.c; eng_gpu_light_on wants light_pass, color_snapshot and
 * depth_snapshot), as the Metal backend has them (rsx_metal_backend.m,
 * eng_color_snapshot .. eng_depth_snapshot_rgba8). The passes are Metal's
 * helper fragment functions ported to GLSL (vulkan/rsx_vk_passes_glsl.h),
 * compiled on first use with glslang like the guest programs, and drawn as
 * full-screen triangles with their constants in a UBO. Metal records a pass
 * into the stream and encodes it later; this backend records, submits and
 * waits at once, as for every other operation -- the call order IS the stream
 * order, and each pass's one UBO and descriptor set can be rewritten on every
 * call (Metal needs a ring of 8 for frames in flight).
 *
 * What a pass hands the engine is a COLOR object: RGBA8, sampleable, and
 * surface_view can cut a crossbar view of it, as Metal's PixelFormatView
 * textures allow. The engine never releases the light and SSAO outputs or the
 * colour copies (they persist and are refilled, as on Metal); it does release
 * a depth decode it has replaced, which `tag` lets the cache notice. */
enum { VK_PASS_LIGHT, VK_PASS_SSAO_HD, VK_PASS_SSAO_AO, VK_PASS_SSAO_BLUR_H, VK_PASS_SSAO_BLUR_V,
       VK_PASS_SSAO_UP, VK_PASS_ZRGBA,
       /* [light] the Lighting page's variants (ps3_lightfx.h). Their pipelines
        * have slots of their own; they record with the sets of the game
        * passes they stand in for (one of the two runs in a frame). */
       VK_PASS_LIGHT_DITHER, VK_PASS_SSAO_UPS, VK_PASS_LFX_HD, VK_PASS_LFX_AO1, VK_PASS_LFX_AO2,
       VK_PASS_LFX_BLUR_H, VK_PASS_LFX_BLUR_V, VK_PASS_TONE,
       /* [res] the upsample at the scaled size (and with the strength) */
       VK_PASS_SSAO_UPSC, VK_PASS_SSAO_UPSCS,
       /* [res] PS3RECOMP_VK_ZDIRECT: the depth decode reading the depth target
        * in place (with / without a stencil aspect), the R32F snapshot pass */
       VK_PASS_ZRGBA_D, VK_PASS_ZRGBA_DN, VK_PASS_ZR32,
       /* (gpu2) PS3RECOMP_VK_LIGHT_CULL: the light pass with its exact early-out (kVkLightCullFS) */
       VK_PASS_LIGHT_CULL, VK_PASS_LIGHT_DITHER_CULL, VK_PASS_LIGHT_TILE, VK_PASS_LIGHT_BOX,
#ifdef RX1_DUAL
       VK_PASS_DUALT_Z, VK_PASS_DUALT_Z32,   /* (gp1) the dual check's test shaders (vk_dual.inc) */
#endif
       VK_PASS_COUNT };
#define VK_PASS_TEXTURES  3u                /* bindings 1..3: MSL texture(0..2) */
#define VK_SSAO_UBO_BYTES 512u              /* the engine's bound (s_gs.consts) */
#define VK_PASS_SPV_WORDS 16384u
#define VK_ZRGBA_MAX      32u
#define VK_ZRGBA_SETS     64u              /* depth decodes (and [res] snapshot passes) one batch can hold */
/* (rsx5) The GPU light and SSAO passes: constant buffers and set groups a
 * batch can hold. With one, a second light pass in a frame's batch flushed and
 * waited for the GPU (5-10 ms: the fight's 13 + 1 ms frame pairs, ~3 a second
 * in the walk). PS3RECOMP_VK_PASS_RING=1 = one (the old flush). */
#define VK_PASS_RING      4u
/* VK_TAG_CSNAP (a colour copy) and VK_CSNAP_MAX: defined above vk_eng_release (rsx5) */
#define VK_TAG_PASS       0xA0000000u       /* a light or SSAO output             */
#define VK_TAG_ZRGBA      0x5A000000u       /* | depth handle: a depth decode     */

static struct {
    int                   tried, ok;
    VkShaderModule        vs, fs[VK_PASS_COUNT];
    VkPipeline            pipe[VK_PASS_COUNT];
    u8                    failed[VK_PASS_COUNT];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set[VK_PASS_COUNT];      /* one per pass */
    VkDescriptorSet       zset[VK_ZRGBA_SETS];     /* the depth decode's, one per decode in a batch */
    VkRenderPass          rp_light, rp_rgba8, rp_r8, rp_r32f, rp_mask, rp_box;   /* (gpu2) the light tiles, boxes */
    vk_buffer             light_ubo, ssao_ubo;
    /* (rsx5) VK_PASS_RING: the 2nd.. light / SSAO pass of one batch */
    VkDescriptorSet       xset[VK_PASS_RING - 1][VK_PASS_COUNT];
    vk_buffer             xlight_ubo[VK_PASS_RING - 1], xssao_ubo[VK_PASS_RING - 1];
    u32                   light_out[2], light_w, light_h;
    VkFramebuffer         light_fb;
    vk_image              ssao_hd, ssao_a, ssao_b; /* R32F half depth, two R8 AO planes */
    u32                   ssao_out, ssao_dims[4];
    /* (ripples) ssao_hd as an engine TEXTURE (a second view of its image,
     * vk_eng_ssao_half_depth), and whether the engine has asked for it */
    u32                   ssao_hd_tex;
    int                   ssao_hd_want;
    VkFramebuffer         ssao_fb[4];              /* hd, a, b, out */
    vk_image              zr32;                    /* the depth decode's R32F copy */
    vk_image              zs8;                     /* ... and its stencil (R8), same size */
    u32                   zr32_w, zr32_h;
    /* [light] PS3RECOMP_SSAO >= 1: full-res linear depth (R32F) and two R8 AO
     * planes, made on first use at the output's size */
    vk_image              lfx_hd, lfx_a, lfx_b;
    VkFramebuffer         lfx_fb[3];               /* hd, a, b */
    u32                   lfx_w, lfx_h;
    /* [light] PS3RECOMP_TONE_* / CLARITY: its constants (one per frame slot,
     * as the other passes') and the frame's framebuffer */
    vk_buffer             tone_ubo;
    VkFramebuffer         tone_fb;
    VkImage               tone_fb_img;
} s_lp;
/* the parked slot's pass UBOs and descriptor sets (see frames in flight) */
static struct {
    VkDescriptorSet set[VK_PASS_COUNT], zset[VK_ZRGBA_SETS];
    vk_buffer       light_ubo, ssao_ubo, tone_ubo;
    VkDescriptorSet xset[VK_PASS_RING - 1][VK_PASS_COUNT];
    vk_buffer       xlight_ubo[VK_PASS_RING - 1], xssao_ubo[VK_PASS_RING - 1];
} s_lp_park[VK_FIF_MAX];
static void vk_lp_swap(u32 out, u32 in)
{
    memcpy(s_lp_park[out].xset, s_lp.xset, sizeof s_lp.xset);
    memcpy(s_lp_park[out].xlight_ubo, s_lp.xlight_ubo, sizeof s_lp.xlight_ubo);
    memcpy(s_lp_park[out].xssao_ubo, s_lp.xssao_ubo, sizeof s_lp.xssao_ubo);
    memcpy(s_lp.xset, s_lp_park[in].xset, sizeof s_lp.xset);
    memcpy(s_lp.xlight_ubo, s_lp_park[in].xlight_ubo, sizeof s_lp.xlight_ubo);
    memcpy(s_lp.xssao_ubo, s_lp_park[in].xssao_ubo, sizeof s_lp.xssao_ubo);
    memcpy(s_lp_park[out].set, s_lp.set, sizeof s_lp.set);
    memcpy(s_lp_park[out].zset, s_lp.zset, sizeof s_lp.zset);
    s_lp_park[out].light_ubo = s_lp.light_ubo; s_lp_park[out].ssao_ubo = s_lp.ssao_ubo;
    s_lp_park[out].tone_ubo = s_lp.tone_ubo;
    memcpy(s_lp.set, s_lp_park[in].set, sizeof s_lp.set);
    memcpy(s_lp.zset, s_lp_park[in].zset, sizeof s_lp.zset);
    s_lp.light_ubo = s_lp_park[in].light_ubo; s_lp.ssao_ubo = s_lp_park[in].ssao_ubo;
    s_lp.tone_ubo = s_lp_park[in].tone_ubo;
}

static struct { u32 depth, w, h, dst; } s_zrgba[VK_ZRGBA_MAX];
static u32 s_zrgba_count;

static VkShaderModule vk_pass_module(const char* glsl, int stage, const char* what)
{
    static u32 spv[VK_PASS_SPV_WORDS];
    char log[2048];
    u32 n = 0;
    if (rsx_glsl_to_spirv(glsl, stage, spv, VK_PASS_SPV_WORDS, &n, log, sizeof log) || !n) {
        VK_LOG("engine: %s shader failed: %s\n", what, log);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)n * 4u, .pCode = spv };
    VkShaderModule m = VK_NULL_HANDLE;
    if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) {
        VK_LOG("engine: %s: vkCreateShaderModule failed\n", what);
        return VK_NULL_HANDLE;
    }
    return m;
}

/* (rsx5) PS3RECOMP_VK_PASS_RING (1..VK_PASS_RING, default VK_PASS_RING). */
static u32 vk_pass_ring(void)
{
    static u32 n;
    if (__builtin_expect(!n, 0)) {
        const char* e = getenv("PS3RECOMP_VK_PASS_RING");
        const long v = e && *e ? atol(e) : (long)VK_PASS_RING;
        n = v < 1 ? 1u : v > (long)VK_PASS_RING ? VK_PASS_RING : (u32)v;
    }
    return n;
}
/* (render spoons 5) the light block's bytes: the whole struct (1020 lights), or the device's uniform range in whole
 * lights when that is smaller (the pass then cuts the count to what fits: vk_eng_light_pass) */
static VkDeviceSize vk_light_ubo_bytes(void)
{
    VkDeviceSize n = sizeof(rsx_gpu_light_params);
    const VkDeviceSize h = offsetof(rsx_gpu_light_params, light), r = sizeof(((rsx_gpu_light_params*)0)->light[0]);
    if (s_g.max_ubo_range && s_g.max_ubo_range < n)
        n = s_g.max_ubo_range < h + r ? h + r : h + (s_g.max_ubo_range - h) / r * r;
    return n;
}
/* What every pass shares: the vertex stage, one set layout (binding 0 the
 * constants, 1..3 the textures, all fragment-stage), its pipeline layout, a
 * set per pass, and the two constant buffers. Tried once. */
static int vk_pass_init(void)
{
    if (s_lp.tried) return s_lp.ok ? 0 : -1;
    s_lp.tried = 1;
    if (!rsx_hlsl_to_spirv_available()) {
        VK_LOG("engine: built without glslang: no GPU light, SSAO or depth-decode passes\n");
        return -1;
    }
    if (!(s_lp.vs = vk_pass_module(kVkPassVS, RSX_SHADER_STAGE_VERTEX, "full-screen pass vertex")))
        return -1;
    VkDescriptorSetLayoutBinding b[1 + VK_PASS_TEXTURES];
    b[0] = (VkDescriptorSetLayoutBinding){ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                                           VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (u32 k = 0; k < VK_PASS_TEXTURES; k++)
        b[1 + k] = (VkDescriptorSetLayoutBinding){ 1 + k, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                                   VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 1 + VK_PASS_TEXTURES, .pBindings = b };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_lp.set_layout) != VK_SUCCESS) return -1;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_lp.set_layout };
    if (pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_lp.pipe_layout) != VK_SUCCESS) return -1;
    const u32 nsl = vk_fif_nslots();   /* (rx1) the slots that exist (was VK_FIF_MAX = 2) */
    VkDescriptorPoolSize ps[2] = {   /* a set group per frame-in-flight slot (+ the VK_PASS_RING groups) */
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, (VK_PASS_COUNT * VK_PASS_RING + VK_ZRGBA_SETS) * nsl },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, (VK_PASS_COUNT * VK_PASS_RING + VK_ZRGBA_SETS) * VK_PASS_TEXTURES * nsl } };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = (VK_PASS_COUNT * VK_PASS_RING + VK_ZRGBA_SETS) * nsl,
                                       .poolSizeCount = 2, .pPoolSizes = ps };
    if (pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_lp.pool) != VK_SUCCESS) return -1;
    VkDescriptorSetLayout layouts[VK_PASS_COUNT];
    for (u32 k = 0; k < VK_PASS_COUNT; k++) layouts[k] = s_lp.set_layout;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_lp.pool, .descriptorSetCount = VK_PASS_COUNT,
                                        .pSetLayouts = layouts };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, s_lp.set) != VK_SUCCESS) return -1;
    { VkDescriptorSetLayout zl[VK_ZRGBA_SETS];
      for (u32 k = 0; k < VK_ZRGBA_SETS; k++) zl[k] = s_lp.set_layout;
      VkDescriptorSetAllocateInfo zai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s_lp.pool, .descriptorSetCount = VK_ZRGBA_SETS,
                                          .pSetLayouts = zl };
      if (pvkAllocateDescriptorSets(s_vk.device, &zai, s_lp.zset) != VK_SUCCESS) return -1; }
    /* Coherent, as every host-written buffer here (vk_invalidate's note). */
    if (vk_create_host_buffer(&s_lp.light_ubo, vk_light_ubo_bytes(),
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_lp.light_ubo.coherent ||
        vk_create_host_buffer(&s_lp.ssao_ubo, VK_SSAO_UBO_BYTES,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_lp.ssao_ubo.coherent ||
        vk_create_host_buffer(&s_lp.tone_ubo, 64, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_lp.tone_ubo.coherent)
        return -1;
    /* the parked slots' own groups (frames in flight; (rx1) every slot but the active one) */
    for (u32 o = 0; o < vk_fif_nslots(); o++) {
      if (o == s_fif_cur) continue;
      VkDescriptorSetAllocateInfo d2 = dai; d2.pSetLayouts = layouts;
      if (pvkAllocateDescriptorSets(s_vk.device, &d2, s_lp_park[o].set) != VK_SUCCESS) return -1;
      VkDescriptorSetLayout zl[VK_ZRGBA_SETS];
      for (u32 k = 0; k < VK_ZRGBA_SETS; k++) zl[k] = s_lp.set_layout;
      VkDescriptorSetAllocateInfo z2 = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                         .descriptorPool = s_lp.pool, .descriptorSetCount = VK_ZRGBA_SETS,
                                         .pSetLayouts = zl };
      if (pvkAllocateDescriptorSets(s_vk.device, &z2, s_lp_park[o].zset) != VK_SUCCESS) return -1;
      if (vk_create_host_buffer(&s_lp_park[o].light_ubo, vk_light_ubo_bytes(),
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_lp_park[o].light_ubo.coherent ||
          vk_create_host_buffer(&s_lp_park[o].ssao_ubo, VK_SSAO_UBO_BYTES,
                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_lp_park[o].ssao_ubo.coherent ||
          vk_create_host_buffer(&s_lp_park[o].tone_ubo, 64, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
          !s_lp_park[o].tone_ubo.coherent)
          return -1;
      /* (rsx5) VK_PASS_RING: the extra light / SSAO groups, both slots ((rx1) the active one's with the first parked) */
      const int first = o == (s_fif_cur ? 0u : 1u);
      for (u32 r = 0; r + 1u < VK_PASS_RING; r++) {
          VkDescriptorSetAllocateInfo x1 = dai; x1.pSetLayouts = layouts;
          if ((first && pvkAllocateDescriptorSets(s_vk.device, &x1, s_lp.xset[r]) != VK_SUCCESS) ||
              pvkAllocateDescriptorSets(s_vk.device, &x1, s_lp_park[o].xset[r]) != VK_SUCCESS) return -1;
          if ((first && (vk_create_host_buffer(&s_lp.xlight_ubo[r], vk_light_ubo_bytes(), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
              !s_lp.xlight_ubo[r].coherent ||
              vk_create_host_buffer(&s_lp.xssao_ubo[r], VK_SSAO_UBO_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
              !s_lp.xssao_ubo[r].coherent)) ||
              vk_create_host_buffer(&s_lp_park[o].xlight_ubo[r], vk_light_ubo_bytes(), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
              !s_lp_park[o].xlight_ubo[r].coherent ||
              vk_create_host_buffer(&s_lp_park[o].xssao_ubo[r], VK_SSAO_UBO_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
              !s_lp_park[o].xssao_ubo[r].coherent)
              return -1;
      } }
    s_lp.ok = 1;
    return 0;
}

/* `n` attachments of one format, no depth; DONT_CARE in (the triangle covers
 * every pixel, as Metal's MTLLoadActionDontCare), STORE out, GENERAL as
 * everywhere in this backend. */
static VkRenderPass vk_pass_render_pass(VkRenderPass* rp, VkFormat fmt, u32 n)
{
    if (*rp || n < 1 || n > 2) return *rp;
    VkAttachmentDescription att[2];
    VkAttachmentReference   ref[2];
    for (u32 i = 0; i < n; i++) {
        att[i] = (VkAttachmentDescription){
            .format = fmt, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
        ref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = n, .pColorAttachments = ref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = n, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, rp) != VK_SUCCESS) *rp = VK_NULL_HANDLE;
    return *rp;
}

/* The full-screen pipeline of pass `which`, built on first use; a failure is
 * logged once and not retried (the engine then falls back, as with Metal's
 * nil pipeline state). */
static VkPipeline vk_pass_pipeline(u32 which, const char* glsl, const char* what, VkRenderPass rp, u32 n_att)
{
    if (s_lp.pipe[which] || s_lp.failed[which] || !rp) return s_lp.pipe[which];
    s_lp.failed[which] = 1;
    if (!s_lp.fs[which] &&
        !(s_lp.fs[which] = vk_pass_module(glsl, RSX_SHADER_STAGE_FRAGMENT, what)))
        return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_lp.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_lp.fs[which], .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba[2] = { { .colorWriteMask = 0xFu }, { .colorWriteMask = 0xFu } };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = n_att, .pAttachments = cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = s_lp.pipe_layout, .renderPass = rp, .subpass = 0 };
    if (vk_sc_create_pipeline(&gci, &s_lp.pipe[which], 3) != VK_SUCCESS) {
        VK_LOG("engine: %s pipeline failed\n", what);
        s_lp.pipe[which] = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    s_lp.failed[which] = 0;
    return s_lp.pipe[which];
}

static VkFramebuffer vk_pass_framebuffer(VkRenderPass rp, const VkImageView* views, u32 n, u32 w, u32 h)
{
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = rp, .attachmentCount = n, .pAttachments = views,
                                    .width = w, .height = h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    return pvkCreateFramebuffer(s_vk.device, &fci, NULL, &fb) == VK_SUCCESS ? fb : VK_NULL_HANDLE;
}

/* Binding 0 the whole of `ubo`, bindings 1..3 the views (the dummy where a
 * pass has fewer). The sampler is the nearest one: every pass reads with
 * texelFetch, which ignores it, as Metal's texture.read() has none. */
/* lay01: the layout textures 0 and 1 are read in (GENERAL; PS3RECOMP_VK_LOOP_COPY=2's depth reads: read-only) */
static void vk_pass_write_set_l(VkDescriptorSet set, const vk_buffer* ubo,
                                VkImageView t0, VkImageView t1, VkImageView t2, VkImageLayout lay01)
{
    const VkImageView v[VK_PASS_TEXTURES] = { t0, t1, t2 };
    VkDescriptorBufferInfo bi = { ubo->buf, 0, ubo->size };
    VkDescriptorImageInfo ii[VK_PASS_TEXTURES];
    VkWriteDescriptorSet w[1 + VK_PASS_TEXTURES];
    w[0] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                   .dstBinding = 0, .descriptorCount = 1,
                                   .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi };
    for (u32 k = 0; k < VK_PASS_TEXTURES; k++) {
        ii[k] = (VkDescriptorImageInfo){ s_vk.sampler, v[k] ? v[k] : s_vk.dummy.view,
                                         (k < 2 && v[k]) ? lay01 : VK_IMAGE_LAYOUT_GENERAL };
        w[1 + k] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                           .dstBinding = 1 + k, .descriptorCount = 1,
                                           .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                           .pImageInfo = &ii[k] };
    }
    pvkUpdateDescriptorSets(s_vk.device, 1 + VK_PASS_TEXTURES, w, 0, NULL);
}
static void vk_pass_write_set(VkDescriptorSet set, const vk_buffer* ubo,
                              VkImageView t0, VkImageView t1, VkImageView t2)
{
    vk_pass_write_set_l(set, ubo, t0, t1, t2, VK_IMAGE_LAYOUT_GENERAL);
}

/* One pass into the command buffer being recorded: ordered after everything
 * before it (the previous pass's writes, the waited-on submissions), then the
 * full-screen triangle over w x h. */
/* (2026-11-29 flight profile) PS3RECOMP_VK_GPU_PROF=2: a backend pass's label carries its call site's line
 * (printed as the width: "bpass <line*4>x<h>") so the passes of one size can be told apart. */
static void vk_pass_record_l(VkRenderPass rp, VkFramebuffer fb, VkPipeline pipe, VkDescriptorSet set,
                             u32 w, u32 h, u32 line)
{
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    if (s_bsite_on > 0) vk_bsite_note("pass_record", (int)line);
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = rp, .framebuffer = fb,
                                  .renderArea = { { 0, 0 }, { w, h } } };
#ifdef CP1_GPU_DIAG
    if (s_gp.detail) {   /* (cp1/gpu2) which pass */
        u32 k = 0; while (k < VK_PASS_COUNT && s_lp.pipe[k] != pipe) k++;
        s_gp_id = 0x40000000u | k;
    }
#endif
    vk_gprof_stamp(GP_BGAP, w, h);
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { w, h } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_lp.pipe_layout,
                             0, 1, &set, 0, NULL);
    pvkCmdDraw(s_vk.cmd, 3, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_gprof_stamp(GP_BPASS, s_gp.on == 2 ? line * 4u : w, h);
}
#define vk_pass_record(rp, fb, pipe, set, w, h) vk_pass_record_l(rp, fb, pipe, set, w, h, (u32)__LINE__)

#ifdef CP1_GPU_DIAG
/* (cp1/gpu2) PS3RECOMP_VK_GPU_PROF=2: one summary line per (interval kind, size, id) */
static const char* const gp_pass_name[VK_PASS_COUNT] = {
    "light", "ssao_hd", "ssao_ao", "ssao_blur_h", "ssao_blur_v", "ssao_up", "zrgba", "light_dither", "ssao_ups",
    "lfx_hd", "lfx_ao1", "lfx_ao2", "lfx_blur_h", "lfx_blur_v", "tone", "ssao_upsc", "ssao_upscs", "zrgba_d",
    "zrgba_dn", "zr32", "light_cull", "light_dither_cull", "light_tile", "light_box" };
static void vk_gprof_print_detail(int k, double F)
{
    const u32 lab = s_gp.klab[k], id = s_gp.kid[k];
    char what[200] = "";
    if (id & 0x40000000u) {
        const u32 p = id & 0xFFu;
        snprintf(what, sizeof what, "be %s", p < VK_PASS_COUNT && gp_pass_name[p] ? gp_pass_name[p] : "?");
    } else if (id) {
        const u32 rt0 = id & 0x1FFFu, z = (id >> 13) & 0x1FFFu, nrt = (id >> 26) & 7u;
        const vk_eng_obj* c = rt0 ? &s_eobj[rt0] : NULL;
        const vk_eng_obj* d = z ? &s_eobj[z] : NULL;
        snprintf(what, sizeof what, "rt h%u c%08X f%d %ux%u n%u | z h%u z%08X f%d %ux%u", rt0, g_eng_gp_guest[rt0],
                 c ? (int)c->fmt : 0, c ? c->w : 0u, c ? c->h : 0u, nrt, z, g_eng_gp_guest[z], d ? (int)d->fmt : 0,
                 d ? d->w : 0u, d ? d->h : 0u);
    }
    fprintf(stderr, "[gpu-prof]   %6.3f ms/frame  %5.1f x  %-5s %4ux%-4u %6.0f drw  %s\n", s_gp.kms[k] / F,
            (double)s_gp.kcnt[k] / F, gp_kind[lab >> 28], ((lab >> 14) & 0x3FFFu) << 2, (lab & 0x3FFFu) << 2,
            s_gp.kdrw[k] / F, what);
}
/* (gp1) PS3RECOMP_VK_GPU_PROF=3: the groups of draws by program, the largest first */
static void vk_gprof_print_groups(double F)
{
    {
        for (int r = 0; r < 300; r++) {
            int best = -1;
            for (u32 k = 0; k < VK_GPG_N; k++) if (s_gpg[k].cnt && (best < 0 || s_gpg[k].ms > s_gpg[best].ms)) best = (int)k;
            if (best < 0 || s_gpg[best].ms / F < 0.002) break;
            const u32 id = s_gpg[best].id, rt0 = id & 0x1FFFu, z = (id >> 13) & 0x1FFFu, nrt = (id >> 26) & 7u;
            const vk_eng_obj* c = rt0 ? &s_eobj[rt0] : NULL;
            fprintf(stderr, "[gpu-prog] %7.4f ms/frame %6.1f x %7.1f drw fp %016llx | rt c%08X %ux%u n%u | z%08X\n",
                    s_gpg[best].ms / F, (double)s_gpg[best].cnt / F, s_gpg[best].drw / F, (unsigned long long)s_gpg[best].fp,
                    g_eng_gp_guest[rt0], c ? c->w : 0u, c ? c->h : 0u, nrt, g_eng_gp_guest[z]);
            s_gpg[best].cnt = 0;
        }
        memset(s_gpg, 0, sizeof s_gpg); s_gpg_used = 0;
    }
}
#endif

/* Frames in flight: park the active slot (its frame is on the GPU), make the
 * other one active, and wait for ITS previous frame -- normally finished while
 * this one was recorded -- then free what that frame held. */
static void vk_fif_advance(void)
{
    vk_r5_frame();                             /* (r8) R5: the next frame's mode (before the slot's completion) */
    if (__builtin_expect(s_sz2_be != NULL, 0)) vk_sz2_frame();   /* (sz2) PS3_DBG_VK_SKIP: sizing only */
    const u32 out = s_fif_cur, in = vk_fif_next(out);   /* (rx1) two slots: out ^ 1 */
    s_aw_use[0] = s_aw_acc[0] + s_batch.vcur; s_aw_use[1] = s_aw_acc[1] + s_batch.icur;   /* (st1) the frame's use, */
    s_aw_use[2] = s_aw_acc[2] + s_batch.ucur; s_aw_acc[0] = s_aw_acc[1] = s_aw_acc[2] = 0;   /* its mid-frame flushes too */
#define FIF_SW(f) s_fif_bs[out].f = s_batch.f; s_batch.f = s_fif_bs[in].f;
    FIF_SW(varena) FIF_SW(iarena) FIF_SW(uarena) FIF_SW(sarena) FIF_SW(garena)
    FIF_SW(dpool) FIF_SW(dsets) FIF_SW(n_dead_fb) FIF_SW(n_dead_img)
    FIF_SW(dead_vb) FIF_SW(n_dead_vb) FIF_SW(cap_dead_vb) FIF_SW(dead_ar)
#undef FIF_SW
    memcpy(s_fif_bs[out].dead_fb, s_batch.dead_fb, sizeof s_batch.dead_fb);
    memcpy(s_batch.dead_fb, s_fif_bs[in].dead_fb, sizeof s_batch.dead_fb);
    /* the counts are swapped already: only the entries in use move (the lists are 48 KB each) */
    memcpy(s_fif_bs[out].dead_img, s_batch.dead_img, s_fif_bs[out].n_dead_img * sizeof s_batch.dead_img[0]);
    memcpy(s_batch.dead_img, s_fif_bs[in].dead_img, s_batch.n_dead_img * sizeof s_batch.dead_img[0]);
    vk_lp_swap(out, in);
    s_dset_gen++;                              /* the cached sets are the parked pool's */
    s_fif_cur = in;
    s_hz_gen++;                                /* (small spoons 6) a new frame's first engine pass: a full barrier */
    s_vk.cmd = s_fif_cmd[in];
    s_vk.fence = s_fif_fence[in];
    if (s_fif_acq[in]) s_vk.sem_acquire = s_fif_acq[in];
    if (__builtin_expect(s_fs.on, 0)) vk_fs_swap(in);   /* (rx1) PS3RECOMP_VK_FIF_STATS */
    if (s_fif_pending[in]) {
        const uint64_t ft0 = ps3_ft_now();
        pvkWaitForFences(s_vk.device, 1, &s_vk.fence, VK_TRUE, UINT64_MAX);
        const uint64_t ft1 = ps3_ft_now();
        s_ha.fif_ns += ft1 - ft0;
        if (PS3_FT_ON()) ps3_ft_span(PS3_FT_GPU_WAIT, 0, 1u, 0, ft0, ft1);
        if (__builtin_expect(s_fs.on, 0)) vk_fs_sync(in, ft1 - ft0, 1);
        s_fif_pending[in] = 0;
        const u64 tb = ps3_ft_now();           /* (rsx5) slow= on the HITCH line */
        vk_batch_completed();                  /* its arenas, sets, dead objects */
        vk_slow_note("batch_done", tb);
        vk_shot_fence_done(s_vk.fence);        /* (rsx5) a screenshot's copy is in its buffer */
    }
    s_ms_n[in] = 0;                            /* (midsub) the slot's frame is complete: its chunk buffers too */
    s_ms_mark = 0;
    /* the cursors and per-batch counters are the open batch's: none is open,
     * and this slot's arenas are idle (never used, or just completed) */
    s_batch.vcur = s_batch.icur = s_batch.ucur = s_batch.scur = s_batch.gcur = 0;
    s_batch.zrgba_pending = 0;
    s_batch.light_pending = s_batch.ssao_pending = 0;
    vk_arena_pregrow();                        /* (st1) PS3RECOMP_VK_ARENA_PREGROW: this slot's arenas, idle now */
}

/* A backend-owned RGBA8 COLOR object (cleared to transparent black). */
static u32 vk_pass_color(void* user, u32 gw, u32 gh, int scaled, u32 tag)
{
    /* [res] gw x gh guest pixels; the image is scaled with the pass's inputs */
    const u32 hd = vk_eng_color_target_make(user, RSX_BE_FMT_R8G8B8A8, gw, gh, scaled, NULL, 0);
    if (hd) s_eobj[hd].tag = tag;
    return hd;
}

/* An intermediate attachment the engine never sees, left in GENERAL. */
static int vk_pass_image(vk_image* im, VkFormat fmt, u32 w, u32 h)
{
    if (vk_create_image(im, fmt, w, h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT) || vk_begin()) {
        vk_destroy_image(im); return -1;
    }
    vk_barrier_image(im->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    if (!s_batch.recording && vk_submit_and_wait()) { vk_destroy_image(im); return -1; }
    return 0;
}

/* rsx_draw_backend.color_snapshot (Metal: eng_color_snapshot): one persistent
 * copy per source surface, refilled by a copy wherever in the stream it is
 * asked for, so the draw after it reads what the passes before it wrote.
 * Kept by source handle; a source recreated at another size gets a new copy
 * (Metal leaves the old one alive; here it is released first -- the engine
 * only holds a copy until its next request for the same surface). */
static u32 vk_eng_color_snapshot(void* user, u32 surface)
{
    const vk_eng_obj* s = vk_eng_get(surface, VK_ENG_COLOR);
    if (!s) return 0;
    if (s->fmt != VK_FORMAT_R8G8B8A8_UNORM) return 0;     /* the one target format (E1) */
    u32 dst = 0, slot = VK_CSNAP_MAX;
    for (u32 i = 0; i < s_csnap_count; i++)
        if (s_csnap[i].src == surface) {
            slot = i;
            const vk_eng_obj* d = vk_eng_get(s_csnap[i].dst, VK_ENG_COLOR);
            if (d && d->tag == VK_TAG_CSNAP && d->w == s->w && d->h == s->h && d->fmt == s->fmt &&
                d->scaled == s->scaled)                     /* [res] */
                dst = s_csnap[i].dst;
            break;
        }
    if (!dst) {
        if (slot < VK_CSNAP_MAX) {                         /* stale: the surface was recreated */
            if (vk_eng_get(s_csnap[slot].dst, VK_ENG_COLOR) &&
                s_eobj[s_csnap[slot].dst].tag == VK_TAG_CSNAP)
                vk_eng_release(user, s_csnap[slot].dst);
            s_csnap[slot].src = s_csnap[slot].dst = 0;
        } else {
            for (u32 i = 0; i < s_csnap_count && slot == VK_CSNAP_MAX; i++)
                if (!s_csnap[i].src) slot = i;
            if (slot == VK_CSNAP_MAX) {
                if (s_csnap_count >= VK_CSNAP_MAX) {
                    rsx_lim_event(RSX_LIM_VK_CSNAP, 0, "colour-copy table full: a draw that reads its own target reads it live");
                    return 0;
                }
                slot = s_csnap_count++;
                rsx_lim_cap(RSX_LIM_VK_CSNAP, VK_CSNAP_MAX); rsx_lim_use(RSX_LIM_VK_CSNAP, s_csnap_count);
            }
        }
        if (!(dst = vk_pass_color(user, s->gw, s->gh, s->scaled, VK_TAG_CSNAP))) return 0;   /* [res] its image is s's size */
        s_csnap[slot].src = surface;
        s_csnap[slot].dst = dst;
    }
    const vk_eng_obj* d = &s_eobj[dst];
    if (vk_begin()) return 0;
    /* (track C) PS3_RSX_BARBATCH: a copy right behind other copies / clears of other images shares
     * the barrier in front of the first of them */
    const int chained = s_batch.recording && vk_bb_chain_ok(s->im.img, d->im.img);
    if (!chained) {
        if (s_batch.recording) vk_barrier_all();
        vk_barrier_image(s->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier_image(d->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    }
    VkImageCopy r = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                      .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                      .extent = { s->w, s->h, 1 } };
    pvkCmdCopyImage(s_vk.cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, d->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    hz_stamp_after(chained, dst, surface); /* (small spoons 8) */
    if (s_batch.recording) vk_bb_chain_add2(s->im.img, d->im.img);
    if (s_batch.recording) return dst;      /* GPU to GPU: stays in the batch */
    return vk_submit_and_wait() ? 0 : dst;
}

/* ---- (fx12) rsx_draw_backend.color_reduce: PS3RECOMP_FX_GLOW ---------------
 * A pass of the game's glow chain (kept at the guest's size) that samples a
 * target drawn larger -- the lit picture at the internal resolution, the
 * particles at PS3RECOMP_FX_RES -- reads this copy of it averaged down to the
 * guest's w x h: halved by bilinear blits (2:1 lands on texel corners, an
 * exact 2x2 average) while more than twice that size, then one bilinear blit
 * of at most 2:1 (every source texel weighs in). Persistent per source,
 * refilled wherever in the stream the engine asks, as color_snapshot is: the
 * draw after it reads what the passes before it wrote. 0 = the image is not
 * larger than w x h (the engine binds the target itself). */
#define VK_RED_MAX   8u
#define VK_RED_STEPS 4u
static struct {
    u32 src, serial;            /* the source target, and its creation (a recycled handle is not it) */
    u32 dst;                    /* w x h, unscaled */
    u32 mid[VK_RED_STEPS], nmid;
    u32 stamp;
} s_red[VK_RED_MAX];
static u32 s_red_clock;
static void vk_red_drop(void* user, u32 i)
{
    if (vk_eng_get(s_red[i].dst, VK_ENG_COLOR) && s_eobj[s_red[i].dst].tag == VK_TAG_REDUCE)
        vk_eng_release(user, s_red[i].dst);
    for (u32 k = 0; k < s_red[i].nmid && k < VK_RED_STEPS; k++)
        if (vk_eng_get(s_red[i].mid[k], VK_ENG_COLOR) && s_eobj[s_red[i].mid[k]].tag == VK_TAG_REDUCE)
            vk_eng_release(user, s_red[i].mid[k]);
    memset(&s_red[i], 0, sizeof s_red[i]);
}
/* vk_eng_release: a source target goes, its copies go with it */
static void vk_red_forget(void* user, u32 src)
{
    for (u32 i = 0; i < VK_RED_MAX; i++)
        if (s_red[i].src == src) vk_red_drop(user, i);
}
static u32 vk_eng_color_reduce(void* user, u32 surface, u32 gw, u32 gh)
{
    const vk_eng_obj* s = vk_eng_get(surface, VK_ENG_COLOR);
    if (!s || !gw || !gh || gw > 4096u || gh > 4096u) return 0;
    if (s->w <= gw && s->h <= gh) return 0;                 /* nothing to average */
    if (s->fmt != VK_FORMAT_R8G8B8A8_UNORM) return 0;       /* the one target format (E1) */
    /* the steps: each axis halved (rounded up) while above twice its size */
    u32 mw[VK_RED_STEPS], mh[VK_RED_STEPS], n = 0, cw = s->w, ch = s->h;
    while ((cw > 2u * gw || ch > 2u * gh) && n < VK_RED_STEPS) {
        if (cw > 2u * gw) cw = (cw + 1u) / 2u;
        if (ch > 2u * gh) ch = (ch + 1u) / 2u;
        mw[n] = cw; mh[n] = ch; n++;
    }
    if (cw > 2u * gw || ch > 2u * gh) return 0;             /* above 32:1: not a case of this game */
    /* the slot: this source's (same creation, same steps), else a free or the oldest one, rebuilt */
    u32 i = VK_RED_MAX, fresh = 0;
    for (u32 k = 0; k < VK_RED_MAX && i == VK_RED_MAX; k++)
        if (s_red[k].src == surface) i = k;
    if (i < VK_RED_MAX) {
        const vk_eng_obj* d = vk_eng_get(s_red[i].dst, VK_ENG_COLOR);
        int ok = s_red[i].serial == s->serial && s_red[i].nmid == n && d && d->tag == VK_TAG_REDUCE &&
                 d->w == gw && d->h == gh;
        for (u32 k = 0; k < n && ok; k++) {
            const vk_eng_obj* m = vk_eng_get(s_red[i].mid[k], VK_ENG_COLOR);
            ok = m && m->tag == VK_TAG_REDUCE && m->w == mw[k] && m->h == mh[k];
        }
        if (!ok) { vk_red_drop(user, i); fresh = 1; }
    } else {
        i = 0;
        for (u32 k = 0; k < VK_RED_MAX; k++) {
            if (!s_red[k].src) { i = k; break; }
            if (s_red[k].stamp < s_red[i].stamp) i = k;
        }
        if (s_red[i].src) vk_red_drop(user, i);
        fresh = 1;
    }
    if (fresh) {
        s_red[i].src = surface; s_red[i].serial = s->serial; s_red[i].nmid = n;
        s_red[i].dst = vk_pass_color(user, gw, gh, 0, VK_TAG_REDUCE);
        int ok = s_red[i].dst != 0;
        for (u32 k = 0; k < n && ok; k++) ok = (s_red[i].mid[k] = vk_pass_color(user, mw[k], mh[k], 0, VK_TAG_REDUCE)) != 0;
        if (!ok) { vk_red_drop(user, i); return 0; }
        static int said;
        if (said++ < 8)
            VK_LOG("engine: [glow] a %ux%u target is read by the glow chain averaged down to %ux%u (%u halving step%s)\n",
                   s->w, s->h, gw, gh, n, n == 1 ? "" : "s");
    }
    s_red[i].stamp = ++s_red_clock;
    if (vk_begin()) return 0;                               /* batched: ends the open pass */
    if (s_batch.recording) vk_barrier_all();
    const vk_eng_obj* a = s;
    for (u32 k = 0; k <= n; k++) {
        const vk_eng_obj* b = &s_eobj[k < n ? s_red[i].mid[k] : s_red[i].dst];
        vk_barrier_image(a->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier_image(b->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkImageBlit r = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                          .srcOffsets = { { 0, 0, 0 }, { (int32_t)a->w, (int32_t)a->h, 1 } },
                          .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                          .dstOffsets = { { 0, 0, 0 }, { (int32_t)b->w, (int32_t)b->h, 1 } } };
        pvkCmdBlitImage(s_vk.cmd, a->im.img, VK_IMAGE_LAYOUT_GENERAL, b->im.img, VK_IMAGE_LAYOUT_GENERAL,
                        1, &r, VK_FILTER_LINEAR);
        a = b;
    }
    if (s_batch.recording) return s_red[i].dst;             /* the draw's pass starts behind a barrier */
    return vk_submit_and_wait() ? 0 : s_red[i].dst;
}

static void vk_pass_drop_light(void)
{
    if (s_lp.light_fb) { vk_batch_flush(); vk_fif_wait_other(); pvkDestroyFramebuffer(s_vk.device, s_lp.light_fb, NULL); }
    s_lp.light_fb = VK_NULL_HANDLE;
    for (u32 k = 0; k < 2; k++) {
        if (vk_eng_get(s_lp.light_out[k], VK_ENG_COLOR) && s_eobj[s_lp.light_out[k]].tag == VK_TAG_PASS)
            vk_eng_release(NULL, s_lp.light_out[k]);
        s_lp.light_out[k] = 0;
    }
    s_lp.light_w = s_lp.light_h = 0;
}

static int vk_pass_out_live(u32 handle)
{
    const vk_eng_obj* o = vk_eng_get(handle, VK_ENG_COLOR);
    return o && o->tag == VK_TAG_PASS;
}

/* (gpu2) the light tiles' mask target and the 4x4 boxes (VK_LIGHT_GLSL): kept, remade with the size */
/* (2026-11-29 flight) texels per tile in the mask, 64 lights each: 8 = 512 = RSX_GPU_LIGHT_MAX (was 4 = 256: the
 * city in flight has 265-414 lights, and those frames fell back to the original shader, ~8 ms at 1080p) */
/* (render spoons 5) 16 = 1024 >= RSX_GPU_LIGHT_MAX (1020). The mask is made 16 parts wide; the shaders use 8 parts a tile
 * while the frame has 512 lights or fewer (the texels past them stay 0 and are never read: the same work as before) */
#define VK_LT_PARTS 16u
static struct { vk_image img, bmin, bmax; VkFramebuffer fb, fbb; u32 w, h, bw, bh; } s_lt;
/* (gpu2) PS3RECOMP_VK_LIGHT_CULL: 1 (default, Windows too since 2026-11-29) the tiled light pass, 0 the original, 2 check */
static __attribute__((noinline)) int vk_light_cull_mode(void)   /* (ft1) noinline: vk_eng_light_pass keeps its PGO profile */
{
    const int lab = g_ps3_lab[PS3_LAB_LIGHT_CULL];   /* (ft1) PS3_LIVEAB's value, if it sets one */
    if (lab >= 0) return lab;
    static int m = -1;
    if (m < 0) {
        const char* e = getenv("PS3RECOMP_VK_LIGHT_CULL");
        /* (2026-11-29) on for Windows too: exact here (mode 2 over flight: 0 diffuse / 130 of 226 M specular pixels,
         * rounding) and the light pass in flight over the city 8.1 -> see design doc section 7 */
        m = (e && *e) ? atoi(e) : 1;
        if (m < 0 || m > 2) m = 1;
        fprintf(stderr, "[RSX vulkan] light pass: %s (PS3RECOMP_VK_LIGHT_CULL=%d)\n",
                m == 0 ? "the original shader" : m == 1 ? "per 16x16 tile, only the lights that can reach it (exact)"
                                                         : "tiled, compared with the original every 60th pass", m);
    }
    return m;
}
/* (gpu2) one image (RGBA8, w x h, layout GENERAL, TRANSFER_SRC) into out: its own submission */
static int vk_lc_read_fmt(VkImage img, u32 w, u32 h, u32 bpt, u8* out);
static int vk_lc_read(VkImage img, u32 w, u32 h, u8* out) { return vk_lc_read_fmt(img, w, h, 4u, out); }
static int vk_lc_read_fmt(VkImage img, u32 w, u32 h, u32 bpt, u8* out)
{
    vk_buffer st = {0};
    if (vk_create_host_buffer(&st, (VkDeviceSize)w * h * bpt, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) { vk_destroy_buffer(&st); return -1; }
    int rc = -1;
    if (!vk_begin()) {
        vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st.buf, .offset = 0, .size = VK_WHOLE_SIZE };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &hb, 0, NULL);
        if (!vk_submit_and_wait()) { vk_invalidate(&st); memcpy(out, st.ptr, (size_t)w * h * bpt); rc = 0; }
    }
    vk_destroy_buffer(&st);
    return rc;
}
/* (gpu2) PS3RECOMP_VK_LIGHT_CULL=2: every 60th light pass, the original shader into scratch targets too,
 * the frame's batch submitted and waited for, the four images read back and compared */
static struct { vk_image img[2]; VkFramebuffer fb; u32 w, h; unsigned long long n, checked, px, diff_d, diff_s; } s_lc;
static void vk_light_cull_check(VkRenderPass rp, VkPipeline orig, VkDescriptorSet set, u32 w, u32 h, int nlights)
{
    if (++s_lc.n % 60u) return;
    if (!s_lc.fb || s_lc.w != w || s_lc.h != h) {
        if (s_lc.fb) { vk_batch_flush(); vk_fif_wait_other(); pvkDestroyFramebuffer(s_vk.device, s_lc.fb, NULL); s_lc.fb = VK_NULL_HANDLE; }
        for (u32 k = 0; k < 2; k++) {
            vk_destroy_image(&s_lc.img[k]);
            if (vk_create_image(&s_lc.img[k], VK_FORMAT_R8G8B8A8_UNORM, w, h,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT) || vk_begin()) return;
            vk_barrier_image(s_lc.img[k].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        }
        const VkImageView v[2] = { s_lc.img[0].view, s_lc.img[1].view };
        if (!(s_lc.fb = vk_pass_framebuffer(rp, v, 2, w, h))) return;
        s_lc.w = w; s_lc.h = h;
    }
    if (vk_begin()) return;
    vk_pass_record(rp, s_lc.fb, orig, set, w, h);
    if (vk_submit_and_wait()) { vk_begin(); return; }
    const size_t bytes = (size_t)w * h * 4u;
    u8* a = (u8*)malloc(bytes * 4u);
    if (!a) { vk_begin(); return; }
    const VkImage im[4] = { s_eobj[s_lp.light_out[0]].im.img, s_eobj[s_lp.light_out[1]].im.img, s_lc.img[0].img, s_lc.img[1].img };
    int ok = 1;
    for (u32 k = 0; k < 4 && ok; k++) ok = !vk_lc_read(im[k], w, h, a + k * bytes);
    if (ok) {
        unsigned long long dd = 0, ds = 0;
        for (size_t i = 0; i < (size_t)w * h; i++) {
            dd += memcmp(a + i * 4u, a + 2u * bytes + i * 4u, 4) != 0;
            ds += memcmp(a + bytes + i * 4u, a + 3u * bytes + i * 4u, 4) != 0;
        }
        s_lc.checked++; s_lc.px += (unsigned long long)w * h; s_lc.diff_d += dd; s_lc.diff_s += ds;
        fprintf(stderr, "[light-cull] check %llu (pass %llu, %d lights, %ux%u): diffuse %llu / specular %llu pixels differ; "
                        "total %llu checks, %llu pixels, %llu / %llu differ\n", s_lc.checked, s_lc.n, nlights, w, h, dd, ds,
                s_lc.checked, s_lc.px, s_lc.diff_d, s_lc.diff_s);
    } else fprintf(stderr, "[light-cull] check: readback failed\n");
    /* (2026-11-29 flight G2) the tiles' kept-light counts: the mask (RG32UI, texel 4t+i = lights 64i..64i+63) */
    if (s_lt.img.img && s_lt.w && s_lt.h) {
        const u32 mw = s_lt.w, mh = s_lt.h, nt = (mw / VK_LT_PARTS) * mh;
        u32* m = (u32*)malloc((size_t)mw * mh * 8u);
        u32* cnt = (u32*)malloc((size_t)nt * 4u);
        if (m && cnt && !vk_lc_read_fmt(s_lt.img.img, mw, mh, 8u, (u8*)m)) {
            u32 hist[9] = {0}; unsigned long long sum = 0; u32 mx = 0;
            for (u32 t = 0; t < nt; t++) {
                const u32 tx = t % (mw / VK_LT_PARTS), ty = t / (mw / VK_LT_PARTS); u32 c = 0;
                const u32 pt = nlights > 512 ? VK_LT_PARTS : 8u;   /* (render spoons 5) the parts the shaders used */
                for (u32 i = 0; i < 2u * pt; i++) c += (u32)__builtin_popcount(m[(size_t)ty * mw * 2u + tx * 2u * pt + i]);
                cnt[t] = c; sum += c; if (c > mx) mx = c;
                hist[c == 0 ? 0 : c <= 4 ? 1 : c <= 8 ? 2 : c <= 16 ? 3 : c <= 32 ? 4 : c <= 64 ? 5 : c <= 128 ? 6 : c <= 256 ? 7 : 8]++;
            }
            fprintf(stderr, "[light-cull] tiles %u, %d lights: kept per tile mean %.1f max %u; tiles by kept 0 %u | 1-4 %u | 5-8 %u | 9-16 %u | 17-32 %u | 33-64 %u | 65-128 %u | 129-256 %u | >256 %u\n",
                    nt, nlights, nt ? (double)sum / nt : 0.0, mx, hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7], hist[8]);
        }
        free(m); free(cnt);
    }
    free(a);
    vk_begin();   /* the frame goes on in a new batch (the light pass's caller expects one open) */
}

/* rsx_draw_backend.light_pass (Metal: eng_light_pass, eng_light_fs): one
 * full-screen pass with two RGBA8 targets, diffuse and specular, kept across
 * frames and remade when the size changes. `normals` is the engine's colour
 * copy, `depth` its depth snapshot (R32F); the u, v the shader divides by are
 * params->width/height, which the engine sets to w, h (no PS3_RES_SCALE here,
 * so Metal's override of them never applies). */
static u32 vk_eng_light_pass(void* user, u32 normals, u32 depth, u32 w, u32 h,
                             const void* params, u32 param_bytes, u32* spec_out)
{
    const VkImageView nv = vk_eng_sample_view(normals), zv = vk_eng_sample_view(depth);
    if (!nv || !zv || !w || !h || w > 4096u || h > 4096u || !params || !spec_out) return 0;
    if (vk_pass_init()) return 0;
    VkRenderPass rp = vk_pass_render_pass(&s_lp.rp_light, VK_FORMAT_R8G8B8A8_UNORM, 2);
    VkPipeline pipe = vk_pass_pipeline(VK_PASS_LIGHT, kVkLightFS, "GPU light", rp, 2);
    if (!pipe) return 0;
    /* [light] PS3RECOMP_LIGHT_DITHER: the same pass with a dithered byte
     * step (rsx_vk_passes_glsl.h); the exact one if it cannot be built. */
    if (ps3_lightfx_get(PS3_LFX_LIGHT_DITHER)) {
        const VkPipeline pd = vk_pass_pipeline(VK_PASS_LIGHT_DITHER, kVkLightDitherFS, "GPU light (dither)", rp, 2);
        if (pd) pipe = pd;
    }
    /* (gpu2) PS3RECOMP_VK_LIGHT_CULL (default 1): the tile pass, then the light pass over each tile's lights
     * only (rsx_vk_passes_glsl.h, VK_LIGHT_GLSL); 0 = the original shader; 2 = the tiled one, and every 60th
     * pass also the original into scratch targets, both read back and compared byte for byte ([light-cull]
     * lines). More than 512 lights (the mask's bits) or a pipeline that cannot be built: the original. */
    const VkPipeline pipe_orig = pipe;
    const int lcull = vk_light_cull_mode();
    VkPipeline ptile = VK_NULL_HANDLE, pbox = VK_NULL_HANDLE;
    VkRenderPass rp_mask = VK_NULL_HANDLE, rp_box = VK_NULL_HANDLE;
    if (lcull && param_bytes >= offsetof(rsx_gpu_light_params, light) &&
        ((const rsx_gpu_light_params*)params)->count <= (float)(64u * VK_LT_PARTS) && ((const rsx_gpu_light_params*)params)->width > 0.0f &&
        ((const rsx_gpu_light_params*)params)->height > 0.0f) {
        const int dith = pipe != s_lp.pipe[VK_PASS_LIGHT];
        const VkPipeline pc = dith ? vk_pass_pipeline(VK_PASS_LIGHT_DITHER_CULL, kVkLightDitherCullFS, "GPU light (dither, tiled)", rp, 2)
                                   : vk_pass_pipeline(VK_PASS_LIGHT_CULL, kVkLightCullFS, "GPU light (tiled)", rp, 2);
        rp_mask = vk_pass_render_pass(&s_lp.rp_mask, VK_FORMAT_R32G32_UINT, 1);
        rp_box = vk_pass_render_pass(&s_lp.rp_box, VK_FORMAT_R32G32B32A32_SFLOAT, 2);
        ptile = rp_mask ? vk_pass_pipeline(VK_PASS_LIGHT_TILE, kVkLightTileFS, "GPU light tiles", rp_mask, 1) : VK_NULL_HANDLE;
        pbox = rp_box ? vk_pass_pipeline(VK_PASS_LIGHT_BOX, kVkLightBoxFS, "GPU light boxes", rp_box, 2) : VK_NULL_HANDLE;
        if (pc && ptile && pbox) pipe = pc; else ptile = VK_NULL_HANDLE;
    }
    /* [res] the pass runs per pixel of its inputs: scaled with the normals copy */
    const int lsc = normals < VK_ENG_MAX_OBJ && s_eobj[normals].scaled;
    const u32 lw = lsc ? vk_res_px_x(w) : w, lh = lsc ? vk_res_px(h) : h;   /* [wide] x apart */
    if (!s_lp.light_fb || s_lp.light_w != w || s_lp.light_h != h ||
        !vk_pass_out_live(s_lp.light_out[0]) || !vk_pass_out_live(s_lp.light_out[1]) ||
        s_eobj[s_lp.light_out[0]].w != lw || s_eobj[s_lp.light_out[0]].h != lh) {
        vk_pass_drop_light();
        for (u32 k = 0; k < 2; k++)
            if (!(s_lp.light_out[k] = vk_pass_color(user, w, h, lsc, VK_TAG_PASS))) { vk_pass_drop_light(); return 0; }
        const VkImageView views[2] = { s_eobj[s_lp.light_out[0]].im.view, s_eobj[s_lp.light_out[1]].im.view };
        if (!(s_lp.light_fb = vk_pass_framebuffer(rp, views, 2, lw, lh))) { vk_pass_drop_light(); return 0; }
        s_lp.light_w = w; s_lp.light_h = h;
    }
    /* Batched, the pass rides in the frame's batch: its outputs are only
     * sampled by later draws (the composite), never read back, so nothing
     * waits for it. Its one UBO and descriptor set may not be rewritten while
     * a recorded pass still reads them -- a second light pass in one batch
     * flushes first (the depth-RGBA8 pass's rule). Unbatched: as before. */
    /* (rsx5) VK_PASS_RING: the k-th light pass of the batch takes the k-th
     * buffer and set (every pass begins behind a full barrier, so the shared
     * outputs are ordered); only past the ring does it flush as before. */
    u32 lk = 0;
    if (s_batch.recording) {
        lk = (u32)s_batch.light_pending;
        if (lk >= vk_pass_ring()) { vk_batch_flush(); lk = 0; }
    }
    vk_buffer* const lubo = lk ? &s_lp.xlight_ubo[lk - 1u] : &s_lp.light_ubo;
    const VkDescriptorSet lset = lk ? s_lp.xset[lk - 1u][VK_PASS_LIGHT] : s_lp.set[VK_PASS_LIGHT];
    const size_t cap = (size_t)lubo->size;
    memset(lubo->ptr, 0, cap);
    memcpy(lubo->ptr, params, param_bytes < cap ? param_bytes : cap);
    if (cap >= offsetof(rsx_gpu_light_params, light)) {   /* (render spoons 5) a block cut to the device's range: the lights that fit */
        rsx_gpu_light_params* gp = (rsx_gpu_light_params*)lubo->ptr;
        const float fit = (float)((cap - offsetof(rsx_gpu_light_params, light)) / sizeof gp->light[0]);
        if (gp->count > fit) gp->count = fit;
    }
    /* [res] u, v = px / size: the scaled size (Metal's eng_light_pass) */
    if (lsc && param_bytes >= offsetof(rsx_gpu_light_params, height) + sizeof(float) &&
        cap >= offsetof(rsx_gpu_light_params, height) + sizeof(float)) {
        rsx_gpu_light_params* gp = (rsx_gpu_light_params*)lubo->ptr;
        gp->width = (float)lw; gp->height = (float)lh;
    }
    /* (gpu2) the 4x4 boxes ((lw/4) x (lh/4), two RGBA32F) and the tiles' mask ((4 tx) x ty RG32UI), kept and
     * remade with the size */
    const u32 ltx = (lw + 15u) / 16u, lty = (lh + 15u) / 16u, lbw = (lw + 3u) / 4u, lbh = (lh + 3u) / 4u;
    if (ptile && (!s_lt.fb || !s_lt.fbb || s_lt.w != VK_LT_PARTS * ltx || s_lt.h != lty || s_lt.bw != lbw || s_lt.bh != lbh)) {
        if (s_lt.fb || s_lt.fbb) {
            vk_batch_flush(); vk_fif_wait_other();
            if (s_lt.fb) pvkDestroyFramebuffer(s_vk.device, s_lt.fb, NULL);
            if (s_lt.fbb) pvkDestroyFramebuffer(s_vk.device, s_lt.fbb, NULL);
            s_lt.fb = s_lt.fbb = VK_NULL_HANDLE;
        }
        vk_destroy_image(&s_lt.img); vk_destroy_image(&s_lt.bmin); vk_destroy_image(&s_lt.bmax);
        s_lt.w = s_lt.h = s_lt.bw = s_lt.bh = 0;
        int bad = vk_pass_image(&s_lt.img, VK_FORMAT_R32G32_UINT, VK_LT_PARTS * ltx, lty) ||
                  vk_pass_image(&s_lt.bmin, VK_FORMAT_R32G32B32A32_SFLOAT, lbw, lbh) ||
                  vk_pass_image(&s_lt.bmax, VK_FORMAT_R32G32B32A32_SFLOAT, lbw, lbh);
        if (!bad) {
            const VkImageView bv[2] = { s_lt.bmin.view, s_lt.bmax.view };
            bad = !(s_lt.fb = vk_pass_framebuffer(rp_mask, &s_lt.img.view, 1, VK_LT_PARTS * ltx, lty)) ||
                  !(s_lt.fbb = vk_pass_framebuffer(rp_box, bv, 2, lbw, lbh));
        }
        if (bad) {
            if (s_lt.fb) pvkDestroyFramebuffer(s_vk.device, s_lt.fb, NULL);
            if (s_lt.fbb) pvkDestroyFramebuffer(s_vk.device, s_lt.fbb, NULL);
            s_lt.fb = s_lt.fbb = VK_NULL_HANDLE;
            vk_destroy_image(&s_lt.img); vk_destroy_image(&s_lt.bmin); vk_destroy_image(&s_lt.bmax);
            ptile = VK_NULL_HANDLE; pipe = pipe_orig;
        } else { s_lt.w = VK_LT_PARTS * ltx; s_lt.h = lty; s_lt.bw = lbw; s_lt.bh = lbh; }
    }
    if (ptile) {
        const VkDescriptorSet bset = lk ? s_lp.xset[lk - 1u][VK_PASS_LIGHT_BOX] : s_lp.set[VK_PASS_LIGHT_BOX];
        const VkDescriptorSet tset = lk ? s_lp.xset[lk - 1u][VK_PASS_LIGHT_TILE] : s_lp.set[VK_PASS_LIGHT_TILE];
        vk_pass_write_set(bset, lubo, VK_NULL_HANDLE, zv, VK_NULL_HANDLE);
        vk_pass_write_set(tset, lubo, s_lt.bmin.view, s_lt.bmax.view, VK_NULL_HANDLE);
        vk_pass_write_set(lset, lubo, nv, zv, s_lt.img.view);
        if (vk_begin()) return 0;
        vk_pass_record(rp_box, s_lt.fbb, pbox, bset, lbw, lbh);
        vk_pass_record(rp_mask, s_lt.fb, ptile, tset, VK_LT_PARTS * ltx, lty);
    } else vk_pass_write_set(lset, lubo, nv, zv, VK_NULL_HANDLE);
    if (vk_begin()) return 0;
    vk_pass_record(rp, s_lp.light_fb, pipe, lset, lw, lh);
    if (lcull == 2 && pipe != pipe_orig) vk_light_cull_check(rp, pipe_orig, lset, lw, lh, (int)((const rsx_gpu_light_params*)params)->count);
    if (s_batch.recording) s_batch.light_pending = (int)lk + 1;
    else if (vk_submit_and_wait()) return 0;
    *spec_out = s_lp.light_out[1];
    return s_lp.light_out[0];
}

/* [light] the full-res AO's own images (PS3RECOMP_SSAO >= 1). */
static void vk_pass_drop_lfx(void)
{
    for (u32 k = 0; k < 3; k++) {
        if (s_lp.lfx_fb[k]) { vk_batch_flush(); vk_fif_wait_other(); pvkDestroyFramebuffer(s_vk.device, s_lp.lfx_fb[k], NULL); }
        s_lp.lfx_fb[k] = VK_NULL_HANDLE;
    }
    vk_destroy_image(&s_lp.lfx_hd);
    vk_destroy_image(&s_lp.lfx_a);
    vk_destroy_image(&s_lp.lfx_b);
    s_lp.lfx_w = s_lp.lfx_h = 0;
}
static int vk_pass_make_lfx(VkRenderPass rp_hd, VkRenderPass rp_ao, u32 w, u32 h)
{
    if (s_lp.lfx_fb[2] && s_lp.lfx_w == w && s_lp.lfx_h == h) return 0;
    vk_pass_drop_lfx();
    if (vk_pass_image(&s_lp.lfx_hd, VK_FORMAT_R32_SFLOAT, w, h) ||
        vk_pass_image(&s_lp.lfx_a, VK_FORMAT_R8_UNORM, w, h) ||
        vk_pass_image(&s_lp.lfx_b, VK_FORMAT_R8_UNORM, w, h)) { vk_pass_drop_lfx(); return -1; }
    s_lp.lfx_fb[0] = vk_pass_framebuffer(rp_hd, &s_lp.lfx_hd.view, 1, w, h);
    s_lp.lfx_fb[1] = vk_pass_framebuffer(rp_ao, &s_lp.lfx_a.view, 1, w, h);
    s_lp.lfx_fb[2] = vk_pass_framebuffer(rp_ao, &s_lp.lfx_b.view, 1, w, h);
    if (!s_lp.lfx_fb[0] || !s_lp.lfx_fb[1] || !s_lp.lfx_fb[2]) { vk_pass_drop_lfx(); return -1; }
    s_lp.lfx_w = w; s_lp.lfx_h = h;
    return 0;
}

/* (ripples, GitHub #18) The SSAO job's first pass writes a half-res linear
 * depth (f32 640x360, label 136) into main memory, and the title reads that
 * buffer elsewhere too: the water-ripple particles (FX_PARTICLE_WATER_RIPPLE)
 * test it against their own depth and discard themselves where the scene is
 * nearer. With the SSAO on the GPU the job does no tile work, the buffer
 * stays as it was (0 over most of the screen), every ripple fragment was
 * discarded and the rings never reached the water's offset map. ssao_hd is
 * the same depth (kVkSsaoHdFS reproduces the job's pass), so the engine binds
 * it there: a TEXTURE object holding a second view of ssao_hd's image (the
 * object owns only the view; the image stays the pass's). */
static void vk_pass_drop_ssao_hd_tex(void)
{
    const u32 t = s_lp.ssao_hd_tex;
    if (t && t < VK_ENG_MAX_OBJ && s_eobj[t].kind == VK_ENG_TEXTURE && s_eobj[t].tag == VK_TAG_PASS)
        vk_eng_release(NULL, t);
    s_lp.ssao_hd_tex = 0;
}
static u32 vk_pass_make_ssao_hd_tex(u32 hw, u32 hh)
{
    if (s_lp.ssao_hd_tex) return s_lp.ssao_hd_tex;
    if (!s_lp.ssao_hd.img) return 0;
    const u32 t = vk_eng_alloc();
    if (!t) return 0;
    vk_eng_obj* o = &s_eobj[t];
    memset(o, 0, sizeof *o);
    const VkComponentMapping id = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                    VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
    if (vk_eng_make_view(s_lp.ssao_hd.img, VK_FORMAT_R32_SFLOAT, 1, 1, id, &o->im.view)) {
        memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_TEXTURE; o->fmt = VK_FORMAT_R32_SFLOAT; o->bpp = 4;
    o->w = o->gw = hw; o->h = o->gh = hh;
    o->tag = VK_TAG_PASS;
    s_lp.ssao_hd_tex = t;
    return t;
}
/* rsx_draw_backend.ssao_half_depth: the last ssao_pass's ssao_hd (the image
 * is filled by every SSAO run: the game's five passes write it first, and the
 * Lighting page's full-res chain, which has its own depth, also runs that one
 * pass once this has been asked for). */
static u32 vk_eng_ssao_half_depth(void* user)
{
    (void)user;
    s_lp.ssao_hd_want = 1;
    return s_lp.ssao_dims[2] ? s_lp.ssao_hd_tex : 0;   /* made with the pass's images (vk_eng_ssao_pass) */
}

static void vk_pass_drop_ssao(void)
{
    for (u32 k = 0; k < 4; k++) {
        if (s_lp.ssao_fb[k]) { vk_batch_flush(); vk_fif_wait_other(); pvkDestroyFramebuffer(s_vk.device, s_lp.ssao_fb[k], NULL); }
        s_lp.ssao_fb[k] = VK_NULL_HANDLE;
    }
    vk_pass_drop_ssao_hd_tex();
    vk_destroy_image(&s_lp.ssao_hd);
    vk_destroy_image(&s_lp.ssao_a);
    vk_destroy_image(&s_lp.ssao_b);
    if (vk_pass_out_live(s_lp.ssao_out)) vk_eng_release(NULL, s_lp.ssao_out);
    s_lp.ssao_out = 0;
    memset(s_lp.ssao_dims, 0, sizeof s_lp.ssao_dims);
    vk_pass_drop_lfx();
}

/* rsx_draw_backend.ssao_pass (Metal: eng_ssao_pass and its ENG_REC_SSAO
 * encode): five full-screen passes over persistent targets -- half depth
 * R32F, two R8 AO planes, the RGBA8 output -- in one submission:
 *   hd <- depth;  a <- (hd, normals);  b <- blur_h(a);  a <- blur_v(b);
 *   out <- up(a, hd, depth)
 * Metal's PS3_RES_SSAO_FULL / ssao_up4s_fs variant exists for PS3_RES_SCALE
 * only, which this backend does not have: the output is always fw x fh. */
static u32 vk_eng_ssao_pass(void* user, u32 depth, u32 normals, const void* consts, u32 const_bytes,
                            u32 fw, u32 fh, u32 hw, u32 hh)
{
    const VkImageView zv = vk_eng_sample_view(depth), nv = vk_eng_sample_view(normals);
    if (!zv || !nv || !consts || !const_bytes || !fw || !fh || !hw || !hh ||
        fw > 4096u || fh > 4096u || hw > 4096u || hh > 4096u) return 0;
    if (vk_pass_init()) return 0;
    VkRenderPass rp_hd  = vk_pass_render_pass(&s_lp.rp_r32f, VK_FORMAT_R32_SFLOAT, 1);
    VkRenderPass rp_ao  = vk_pass_render_pass(&s_lp.rp_r8, VK_FORMAT_R8_UNORM, 1);
    VkRenderPass rp_out = vk_pass_render_pass(&s_lp.rp_rgba8, VK_FORMAT_R8G8B8A8_UNORM, 1);
    const VkPipeline p_hd = vk_pass_pipeline(VK_PASS_SSAO_HD, kVkSsaoHdFS, "SSAO half depth", rp_hd, 1);
    const VkPipeline p_ao = vk_pass_pipeline(VK_PASS_SSAO_AO, kVkSsaoAoFS, "SSAO occlusion", rp_ao, 1);
    const VkPipeline p_bh = vk_pass_pipeline(VK_PASS_SSAO_BLUR_H, kVkSsaoBlurHFS, "SSAO blur h", rp_ao, 1);
    const VkPipeline p_bv = vk_pass_pipeline(VK_PASS_SSAO_BLUR_V, kVkSsaoBlurVFS, "SSAO blur v", rp_ao, 1);
    const VkPipeline p_up = vk_pass_pipeline(VK_PASS_SSAO_UP, kVkSsaoUp4FS, "SSAO upsample", rp_out, 1);
    if (!p_hd || !p_ao || !p_bh || !p_bv || !p_up) return 0;
    /* [res] scaled with the depth it reads: the game's half-res passes stay at
     * hw x hh and read the scaled pixel under each of theirs (rs); the output
     * (and the full-res AO chain) is the scaled size, Metal's ssao_up4s_fs */
    const int ssc = depth < VK_ENG_MAX_OBJ && s_eobj[depth].scaled;
    const u32 ow = ssc ? vk_res_px_x(fw) : fw, oh = ssc ? vk_res_px(fh) : fh;   /* [wide] x apart */
    VkPipeline p_upsc = VK_NULL_HANDLE, p_upscs = VK_NULL_HANDLE;
    if (ssc) {
        p_upsc = vk_pass_pipeline(VK_PASS_SSAO_UPSC, kVkSsaoUpScFS, "SSAO upsample (scaled)", rp_out, 1);
        if (!p_upsc) return 0;
    }

    if (!s_lp.ssao_fb[3] || s_lp.ssao_dims[0] != fw || s_lp.ssao_dims[1] != fh ||
        s_lp.ssao_dims[2] != hw || s_lp.ssao_dims[3] != hh || !vk_pass_out_live(s_lp.ssao_out) ||
        s_eobj[s_lp.ssao_out].w != ow || s_eobj[s_lp.ssao_out].h != oh) {
        vk_pass_drop_ssao();
        if (vk_pass_image(&s_lp.ssao_hd, VK_FORMAT_R32_SFLOAT, hw, hh) ||
            vk_pass_image(&s_lp.ssao_a, VK_FORMAT_R8_UNORM, hw, hh) ||
            vk_pass_image(&s_lp.ssao_b, VK_FORMAT_R8_UNORM, hw, hh) ||
            !(s_lp.ssao_out = vk_pass_color(user, fw, fh, ssc, VK_TAG_PASS))) { vk_pass_drop_ssao(); return 0; }
        s_lp.ssao_fb[0] = vk_pass_framebuffer(rp_hd, &s_lp.ssao_hd.view, 1, hw, hh);
        s_lp.ssao_fb[1] = vk_pass_framebuffer(rp_ao, &s_lp.ssao_a.view, 1, hw, hh);
        s_lp.ssao_fb[2] = vk_pass_framebuffer(rp_ao, &s_lp.ssao_b.view, 1, hw, hh);
        s_lp.ssao_fb[3] = vk_pass_framebuffer(rp_out, &s_eobj[s_lp.ssao_out].im.view, 1, ow, oh);
        if (!s_lp.ssao_fb[0] || !s_lp.ssao_fb[1] || !s_lp.ssao_fb[2] || !s_lp.ssao_fb[3]) {
            vk_pass_drop_ssao(); return 0;
        }
        s_lp.ssao_dims[0] = fw; s_lp.ssao_dims[1] = fh; s_lp.ssao_dims[2] = hw; s_lp.ssao_dims[3] = hh;
        vk_pass_make_ssao_hd_tex(hw, hh);   /* (ripples) 0 = the engine keeps the guest buffer */
    }
    /* Batched: recorded into the frame's batch, as the light pass (one UBO,
     * five sets: a second SSAO in one batch flushes first). */
    /* (rsx5) VK_PASS_RING, as the light pass */
    u32 sk = 0;
    if (s_batch.recording) {
        sk = (u32)s_batch.ssao_pending;
        if (sk >= vk_pass_ring()) { vk_batch_flush(); sk = 0; }
    }
    vk_buffer* const subo = sk ? &s_lp.xssao_ubo[sk - 1u] : &s_lp.ssao_ubo;
    VkDescriptorSet* const sset = sk ? s_lp.xset[sk - 1u] : s_lp.set;
    memset(subo->ptr, 0, VK_SSAO_UBO_BYTES);
    memcpy(subo->ptr, consts, const_bytes < VK_SSAO_UBO_BYTES ? const_bytes : VK_SSAO_UBO_BYTES);
    /* [light] The Lighting page (ps3_lightfx.h): the strength rides after the
     * game's 320 bytes (the block's `lfx`); PS3RECOMP_SSAO >= 1 runs the
     * full-res chain instead of the game's five passes. A pipeline that
     * cannot be built falls back to the game's passes. */
    const int lfx_q = ps3_lightfx_get(PS3_LFX_SSAO);
    const int lfx_str = ps3_lightfx_get(PS3_LFX_SSAO_STRENGTH);
    if (const_bytes <= 320u) {
        const float lv[4] = { (float)lfx_str / 100.0f, (float)lfx_q, 0.0f, 0.0f };
        memcpy((u8*)subo->ptr + 320, lv, sizeof lv);
    }
    /* [res] the block's `res` (rsx_vk_passes_glsl.h, offset 336): xy = the
     * scale between the depth / normals the passes read and the job's pixels
     * (the MSL's `rs`), 1 unscaled -- written after the game's bytes always */
    { const float rv[4] = { ssc ? s_res.sx : 1.0f, ssc ? s_res.s : 1.0f, 0.0f, 0.0f };   /* [wide] x = sx (== s at 16:9) */
      memcpy((u8*)subo->ptr + 336, rv, sizeof rv); }
    if (ssc) {   /* the strength's scaled upsample, as p_upx below */
        if (lfx_str != 100 && const_bytes <= 320u)
            p_upscs = vk_pass_pipeline(VK_PASS_SSAO_UPSCS, kVkSsaoUpScsFS, "SSAO upsample (scaled, strength)", rp_out, 1);
    }
    if (lfx_q >= 1 && const_bytes <= 320u) {
        const VkPipeline l_hd = vk_pass_pipeline(VK_PASS_LFX_HD, kVkLfxHdFS, "SSAO full-res depth", rp_hd, 1);
        const VkPipeline l_ao = lfx_q >= 2 ? vk_pass_pipeline(VK_PASS_LFX_AO2, kVkLfxAo2FS, "SSAO full-res (24)", rp_ao, 1)
                                           : vk_pass_pipeline(VK_PASS_LFX_AO1, kVkLfxAo1FS, "SSAO full-res (12)", rp_ao, 1);
        const VkPipeline l_bh = vk_pass_pipeline(VK_PASS_LFX_BLUR_H, kVkLfxBlurHFS, "SSAO full-res blur h", rp_ao, 1);
        const VkPipeline l_bv = vk_pass_pipeline(VK_PASS_LFX_BLUR_V, kVkLfxBlurVFS, "SSAO full-res blur v", rp_out, 1);
        if (l_hd && l_ao && l_bh && l_bv && !vk_pass_make_lfx(rp_hd, rp_ao, ow, oh)) {   /* [res] ow, oh */
            const VkImageView fhd = s_lp.lfx_hd.view, fa = s_lp.lfx_a.view, fb = s_lp.lfx_b.view;
            const struct { u32 set; VkPipeline pipe; VkRenderPass rp; VkFramebuffer fb;
                           VkImageView t0, t1; } ls[4] = {
                { VK_PASS_SSAO_HD,     l_hd, rp_hd,  s_lp.lfx_fb[0],  zv,  VK_NULL_HANDLE },
                { VK_PASS_SSAO_AO,     l_ao, rp_ao,  s_lp.lfx_fb[1],  fhd, nv },
                { VK_PASS_SSAO_BLUR_H, l_bh, rp_ao,  s_lp.lfx_fb[2],  fa,  fhd },
                { VK_PASS_SSAO_BLUR_V, l_bv, rp_out, s_lp.ssao_fb[3], fb,  fhd } };
            for (u32 k = 0; k < 4; k++)
                vk_pass_write_set(sset[ls[k].set], subo, ls[k].t0, ls[k].t1, VK_NULL_HANDLE);
            if (vk_begin()) return 0;
            /* (ripples) the game's half depth as well, for vk_eng_ssao_half_depth
             * (same set: it reads the same depth through the same block) */
            if (s_lp.ssao_hd_want)
                vk_pass_record(rp_hd, s_lp.ssao_fb[0], p_hd, sset[VK_PASS_SSAO_HD], hw, hh);
            for (u32 k = 0; k < 4; k++)
                vk_pass_record(ls[k].rp, ls[k].fb, ls[k].pipe, sset[ls[k].set], ow, oh);
            if (s_batch.recording) { s_batch.ssao_pending = (int)sk + 1; return s_lp.ssao_out; }
            return vk_submit_and_wait() ? 0 : s_lp.ssao_out;
        }
    }
    const VkPipeline p_upx = lfx_str != 100 && const_bytes <= 320u
        ? vk_pass_pipeline(VK_PASS_SSAO_UPS, kVkSsaoUp4sFS, "SSAO upsample (strength)", rp_out, 1) : VK_NULL_HANDLE;
    const VkImageView hd = s_lp.ssao_hd.view, a = s_lp.ssao_a.view, b = s_lp.ssao_b.view;
    const struct { u32 set; VkPipeline pipe; VkRenderPass rp; VkFramebuffer fb; u32 w, h;
                   VkImageView t0, t1, t2; } steps[5] = {
        { VK_PASS_SSAO_HD,     p_hd, rp_hd,  s_lp.ssao_fb[0], hw, hh, zv, VK_NULL_HANDLE, VK_NULL_HANDLE },
        { VK_PASS_SSAO_AO,     p_ao, rp_ao,  s_lp.ssao_fb[1], hw, hh, hd, nv, VK_NULL_HANDLE },
        { VK_PASS_SSAO_BLUR_H, p_bh, rp_ao,  s_lp.ssao_fb[2], hw, hh, a, hd, VK_NULL_HANDLE },
        { VK_PASS_SSAO_BLUR_V, p_bv, rp_ao,  s_lp.ssao_fb[1], hw, hh, b, hd, VK_NULL_HANDLE },
        { VK_PASS_SSAO_UP,     ssc ? (p_upscs ? p_upscs : p_upsc) : (p_upx ? p_upx : p_up),   /* [res] */
                               rp_out, s_lp.ssao_fb[3], ow, oh, a, hd, zv } };
    for (u32 k = 0; k < 5; k++)
        vk_pass_write_set(sset[steps[k].set], subo, steps[k].t0, steps[k].t1, steps[k].t2);
    if (vk_begin()) return 0;
    for (u32 k = 0; k < 5; k++)
        vk_pass_record(steps[k].rp, steps[k].fb, steps[k].pipe, sset[steps[k].set], steps[k].w, steps[k].h);
    if (s_batch.recording) { s_batch.ssao_pending = (int)sk + 1; return s_lp.ssao_out; }
    return vk_submit_and_wait() ? 0 : s_lp.ssao_out;
}

#ifdef RX1_DUAL
#include "vk_dual.inc"   /* (gp1) the in-run dual-render picture check (check builds only) */
#endif
/* rsx_draw_backend.depth_snapshot_rgba8 (Metal: eng_depth_snapshot_rgba8,
 * eng_depth_rgba8_fs): the depth copied into an R32F scratch, then packed by
 * a full-screen pass into one persistent RGBA8 target per (depth, w, h),
 * re-rendered on every request. The engine releases a decode it replaces (a
 * crop of another size, a recreated zeta) and the slot may then be handed to
 * anything: an entry is reused only while its handle is still a COLOR object
 * carrying this depth's tag. w, h are clamped to the depth target, as
 * vk_eng_depth_snapshot does (Metal makes the w x h target regardless). */
static u32 vk_eng_depth_snapshot_rgba8(void* user, u32 depth, u32 w, u32 h)
{
    const vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || !vk_eng_depth_copyable()) return 0;
    if (w > z->gw) w = z->gw;                       /* [res] guest pixels (the cache's key) */
    if (h > z->gh) h = z->gh;
    if (!w || !h || vk_pass_init()) return 0;
    const u32 gw = w, gh = h;                       /* [res] ... and the image's */
    w = vk_res_obj_px_x(z, gw); h = vk_res_obj_px(z, gh);   /* [wide] x apart */
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    VkRenderPass rp = vk_pass_render_pass(&s_lp.rp_rgba8, VK_FORMAT_R8G8B8A8_UNORM, 1);
    /* [res] PS3RECOMP_VK_ZDIRECT: the pass reads the depth target's own views
     * (the stencil one too when the format has stencil) -- no copies */
    VkPipeline pipe = VK_NULL_HANDLE;
    /* GitHub #27, PS3RECOMP_VK_LOOP_COPY: never in place -- the copies below */
    const int zd = !s_loop.on &&
                   s_ropt.zdirect && z->zv.view && (z->sv.view || !(VK_DS_ASPECT & VK_IMAGE_ASPECT_STENCIL_BIT));
    if (zd) pipe = z->sv.view ? vk_pass_pipeline(VK_PASS_ZRGBA_D, kVkDepthRgba8DFS, "depth-as-RGBA8 (in place)", rp, 1)
                              : vk_pass_pipeline(VK_PASS_ZRGBA_DN, kVkDepthRgba8DnFS, "depth-as-RGBA8 (in place, no stencil)", rp, 1);
    if (!pipe) pipe = vk_pass_pipeline(VK_PASS_ZRGBA, kVkDepthRgba8FS, "depth-as-RGBA8", rp, 1);
    if (!pipe) return 0;
    const int in_place = zd && pipe != s_lp.pipe[VK_PASS_ZRGBA];

    const u32 tag = VK_TAG_ZRGBA | depth;
    u32 dst = 0, slot = VK_ZRGBA_MAX;
#ifdef RX1_DUAL
    int dual_fresh = 0;   /* (gp1) dst made just now: no earlier decode in it */
#endif
    for (u32 i = 0; i < s_zrgba_count; i++)
        if (s_zrgba[i].depth == depth && s_zrgba[i].w == gw && s_zrgba[i].h == gh) {
            slot = i;
            const vk_eng_obj* o = vk_eng_get(s_zrgba[i].dst, VK_ENG_COLOR);
            if (o && o->tag == tag && o->w == w && o->h == h) dst = s_zrgba[i].dst;
            break;
        }
    if (!dst) {
        if (!(dst = vk_pass_color(user, gw, gh, z->scaled, tag))) return 0;
#ifdef RX1_DUAL
        dual_fresh = 1;
#endif
        if (slot == VK_ZRGBA_MAX) {
            if (s_zrgba_count >= VK_ZRGBA_MAX)
                rsx_lim_event(RSX_LIM_VK_ZRGBA, 1, "depth-decode table full: an entry is reused (decoded again next time)");
            slot = s_zrgba_count < VK_ZRGBA_MAX ? s_zrgba_count++ : depth % VK_ZRGBA_MAX;
            rsx_lim_cap(RSX_LIM_VK_ZRGBA, VK_ZRGBA_MAX); rsx_lim_use(RSX_LIM_VK_ZRGBA, s_zrgba_count);
        }
        s_zrgba[slot].depth = depth; s_zrgba[slot].w = gw; s_zrgba[slot].h = gh; s_zrgba[slot].dst = dst;
    }

    VkImageLayout zl = VK_IMAGE_LAYOUT_GENERAL;
    VkImageView zview = VK_NULL_HANDLE, sview = VK_NULL_HANDLE;
    if (in_place) { zview = z->zv.view; sview = z->sv.view; goto decode; }   /* [res] */
    if (!s_lp.zr32.img || s_lp.zr32_w < w || s_lp.zr32_h < h) {
        const u32 nw = w > s_lp.zr32_w ? w : s_lp.zr32_w, nh = h > s_lp.zr32_h ? h : s_lp.zr32_h;
        vk_destroy_image(&s_lp.zr32);
        vk_destroy_image(&s_lp.zs8);
        s_lp.zr32_w = s_lp.zr32_h = 0;
        if (vk_create_image(&s_lp.zr32, VK_FORMAT_R32_SFLOAT, nw, nh,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) { vk_destroy_image(&s_lp.zr32); return 0; }
        /* The stencil byte rides in the decode's blue channel, as Z24S8 read
         * as A8R8G8B8 carries it: the deferred composite tests its bit 7. */
        if ((VK_DS_ASPECT & VK_IMAGE_ASPECT_STENCIL_BIT) &&
            vk_create_image(&s_lp.zs8, VK_FORMAT_R8_UNORM, nw, nh,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) vk_destroy_image(&s_lp.zs8);
        s_lp.zr32_w = nw; s_lp.zr32_h = nh;
        zl = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    if (vk_eng_copy_depth(z, s_lp.zr32.img, zl, w, h)) return 0;
    zview = s_lp.zr32.view;
    if (s_lp.zs8.img && !vk_eng_copy_stencil(z, s_lp.zs8.img, zl, w, h)) sview = s_lp.zs8.view;
    if (s_loop.on) s_loop.copies++;   /* #27 */

decode:;
    s_eobj[dst].loopcp = (u8)(s_loop.on && !in_place);   /* #27: the draws reading it are counted */
    VkFramebuffer fb = vk_pass_framebuffer(rp, &s_eobj[dst].im.view, 1, w, h);
    if (!fb) return 0;
    /* Batched: a descriptor set may not be rewritten while a recorded pass
     * still uses it, so each decode in a batch takes the next set of a ring
     * (the scratch copies are reused safely: every pass is ordered after the
     * one before by barriers); a full ring flushes. Unbatched: slot 0. */
    if (s_batch.recording && s_batch.zrgba_pending >= (int)VK_ZRGBA_SETS) vk_batch_flush();
    const VkDescriptorSet zset = s_lp.zset[s_batch.recording ? (u32)s_batch.zrgba_pending : 0u];
    const int ro = in_place && s_loop.ro;   /* #27, PS3RECOMP_VK_LOOP_COPY=2 */
    vk_pass_write_set_l(zset, &s_lp.ssao_ubo, zview, sview, VK_NULL_HANDLE,
                        ro ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL);
    int rc = vk_begin();
    if (!rc) {
        if (s_batch.recording) vk_barrier_all();
        if (ro) vk_loop_ro(z->im.img, 1);
#ifdef RX1_DUAL
        const int dual_zd = s_batch.recording && vk_dual_zd();   /* (gp1) */
        if (dual_zd) vk_dual_zrgba_before(rp, pipe, zset, w, h, dst, dual_fresh, pipe == s_lp.pipe[VK_PASS_ZRGBA_D], depth, slot);
#endif
        vk_pass_record(rp, fb, pipe, zset, w, h);
#ifdef RX1_DUAL
        if (dual_zd) vk_dual_zrgba_after(w, h, dst);
#endif
        if (ro) vk_loop_ro(z->im.img, 0);
        if (s_batch.recording) {             /* stays in the batch; fb dies with it */
            s_batch.zrgba_pending++;
            vk_batch_retire_fb(fb);
            return dst;
        }
        rc = vk_submit_and_wait();
    }
    pvkDestroyFramebuffer(s_vk.device, fb, NULL);
    return rc ? 0 : dst;
}

/* [res] PS3RECOMP_VK_ZDIRECT: vk_eng_depth_snapshot's R32F copy of the top-left
 * w x h (image pixels) of depth target z, made by a pass that reads the depth
 * view (kVkDepthR32FS) instead of depth -> buffer -> image: the same floats.
 * A new texture every call, as the copy's (the engine owns and releases it);
 * the decodes' set ring. 0 when the pass cannot run (the caller copies). */
static u32 vk_eng_depth_snapshot_pass(void* user, const vk_eng_obj* z, u32 gw, u32 gh, u32 w, u32 h)
{
    if (!z || !z->zv.view || !w || !h || vk_pass_init()) return 0;
    VkRenderPass rp = vk_pass_render_pass(&s_lp.rp_r32f, VK_FORMAT_R32_SFLOAT, 1);
    VkPipeline pipe = vk_pass_pipeline(VK_PASS_ZR32, kVkDepthR32FS, "depth snapshot (in place)", rp, 1);
    if (!pipe) return 0;
    const u32 snap = vk_eng_alloc();
    if (!snap) return 0;
    vk_eng_obj* t = &s_eobj[snap];
    if (vk_create_image(&t->im, VK_FORMAT_R32_SFLOAT, w, h,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&t->im); memset(t, 0, sizeof *t); return 0;
    }
    t->kind = VK_ENG_TEXTURE; t->fmt = VK_FORMAT_R32_SFLOAT; t->bpp = 4; t->w = w; t->h = h;
    t->gw = gw; t->gh = gh; t->scaled = z->scaled;
    VkFramebuffer fb = vk_pass_framebuffer(rp, &t->im.view, 1, w, h);
    if (!fb) { vk_eng_release(user, snap); return 0; }
    if (s_batch.recording && s_batch.zrgba_pending >= (int)VK_ZRGBA_SETS) vk_batch_flush();
    if (vk_begin()) { pvkDestroyFramebuffer(s_vk.device, fb, NULL); vk_eng_release(user, snap); return 0; }
    vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    const VkDescriptorSet zset = s_lp.zset[s_batch.recording ? (u32)s_batch.zrgba_pending : 0u];
    vk_pass_write_set_l(zset, &s_lp.ssao_ubo, z->zv.view, VK_NULL_HANDLE, VK_NULL_HANDLE,
                        s_loop.ro ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL);
    if (s_loop.ro) vk_loop_ro(z->im.img, 1);   /* #27, PS3RECOMP_VK_LOOP_COPY=2 */
    vk_pass_record(rp, fb, pipe, zset, w, h);
#ifdef RX1_DUAL
    if (s_batch.recording && vk_dual_zd()) vk_dual_zr32_after(rp, pipe, zset, w, h, (u32)(z - s_eobj), t);   /* (gp1) */
#endif
    if (s_loop.ro) vk_loop_ro(z->im.img, 0);
    if (s_batch.recording) {                 /* stays in the batch; fb dies with it */
        s_batch.zrgba_pending++;
        vk_batch_retire_fb(fb);
        return snap;
    }
    const int rc = vk_submit_and_wait();
    pvkDestroyFramebuffer(s_vk.device, fb, NULL);
    if (rc) { vk_eng_release(user, snap); return 0; }
    return snap;
}

/* [light] PS3RECOMP_TONE_SHADOWS / _MIDTONES / _HIGHLIGHTS / PS3RECOMP_CLARITY
 * (ps3_lightfx.h): when any is set, the finished frame (the surface the
 * engine presents) is drawn onto the display image through kVkToneFS instead
 * of vk_eng_present's blit -- on the RSX thread, inside the frame's batch,
 * like the light and SSAO passes; the present after it (postfx, window) reads
 * the result. Same size only (a scaled present keeps the blit). 1 = done. */
static int vk_lfx_tone(const vk_eng_obj* src)
{
    const int sh = ps3_lightfx_get(PS3_LFX_TONE_SHADOWS), mt = ps3_lightfx_get(PS3_LFX_TONE_MIDTONES);
    const int hl = ps3_lightfx_get(PS3_LFX_TONE_HIGHLIGHTS), cl = ps3_lightfx_get(PS3_LFX_CLARITY);
    if (!sh && !mt && !hl && !cl) return 0;
    /* [res] onto the display image: the scaled one when on */
    vk_image* const di = vk_disp_img();
    const u32 di_w = vk_disp_w(), di_h = vk_disp_h();
    if (!src || src->w != di_w || src->h != di_h || !src->im.view || vk_pass_init()) return 0;
    VkRenderPass rp = vk_pass_render_pass(&s_lp.rp_rgba8, VK_FORMAT_R8G8B8A8_UNORM, 1);
    VkPipeline pipe = vk_pass_pipeline(VK_PASS_TONE, kVkToneFS, "tone", rp, 1);
    if (!pipe) return 0;
    if (!s_lp.tone_fb || s_lp.tone_fb_img != di->img) {
        if (s_lp.tone_fb) { vk_batch_flush(); vk_fif_wait_other(); pvkDestroyFramebuffer(s_vk.device, s_lp.tone_fb, NULL); }
        s_lp.tone_fb = vk_pass_framebuffer(rp, &di->view, 1, di_w, di_h);
        s_lp.tone_fb_img = s_lp.tone_fb ? di->img : VK_NULL_HANDLE;
        if (!s_lp.tone_fb) return 0;
    }
    /* [menu-e] sz.z: the F2 menu's compare line in pixels (vk_postfx.h; 0 = off) */
    const float tp[8] = { (float)sh / 100.0f, (float)mt / 100.0f, (float)hl / 100.0f, (float)cl / 100.0f,
                          (float)di_w, (float)di_h, vk_postfx_compare_frac() * (float)di_w, 0.0f };
    memcpy(s_lp.tone_ubo.ptr, tp, sizeof tp);
    vk_pass_write_set(s_lp.set[VK_PASS_TONE], &s_lp.tone_ubo, src->im.view, VK_NULL_HANDLE, VK_NULL_HANDLE);
    if (vk_begin()) return 0;
    vk_pass_record(rp, s_lp.tone_fb, pipe, s_lp.set[VK_PASS_TONE], di_w, di_h);
    vk_barrier_all();
    return 1;
}

/* Before the object table goes (vk_eng_shutdown): the passes' own objects.
 * The COLOR handles they made go with the table. */
static void vk_eng5_shutdown(void)
{
    if (s_vk.device) {
        const VkDevice d = s_vk.device;
        if (s_lp.light_fb) pvkDestroyFramebuffer(d, s_lp.light_fb, NULL);
        for (u32 k = 0; k < 4; k++) if (s_lp.ssao_fb[k]) pvkDestroyFramebuffer(d, s_lp.ssao_fb[k], NULL);
        for (u32 k = 0; k < 3; k++) if (s_lp.lfx_fb[k]) pvkDestroyFramebuffer(d, s_lp.lfx_fb[k], NULL);
        if (s_lp.tone_fb) pvkDestroyFramebuffer(d, s_lp.tone_fb, NULL);
        /* (gpu2) the light tiles' targets and the check's scratch */
        if (s_lt.fb) pvkDestroyFramebuffer(d, s_lt.fb, NULL);
        if (s_lt.fbb) pvkDestroyFramebuffer(d, s_lt.fbb, NULL);
        if (s_lc.fb) pvkDestroyFramebuffer(d, s_lc.fb, NULL);
        s_lt.fb = s_lt.fbb = s_lc.fb = VK_NULL_HANDLE;
        vk_destroy_image(&s_lt.img); vk_destroy_image(&s_lt.bmin); vk_destroy_image(&s_lt.bmax);
        vk_destroy_image(&s_lc.img[0]); vk_destroy_image(&s_lc.img[1]);
        vk_destroy_image(&s_lp.lfx_hd);
        vk_destroy_image(&s_lp.lfx_a);
        vk_destroy_image(&s_lp.lfx_b);
        vk_pass_drop_ssao_hd_tex();   /* (ripples) its view before the image */
        vk_destroy_image(&s_lp.ssao_hd);
        vk_destroy_image(&s_lp.ssao_a);
        vk_destroy_image(&s_lp.ssao_b);
        vk_destroy_image(&s_lp.zr32);
        vk_destroy_image(&s_lp.zs8);
        for (u32 k = 0; k < VK_PASS_COUNT; k++) {
            if (s_lp.pipe[k]) pvkDestroyPipeline(d, s_lp.pipe[k], NULL);
            if (s_lp.fs[k])   pvkDestroyShaderModule(d, s_lp.fs[k], NULL);
        }
        if (s_lp.vs) pvkDestroyShaderModule(d, s_lp.vs, NULL);
        VkRenderPass* rps[4] = { &s_lp.rp_light, &s_lp.rp_rgba8, &s_lp.rp_r8, &s_lp.rp_r32f };
        for (u32 k = 0; k < 4; k++) if (*rps[k]) pvkDestroyRenderPass(d, *rps[k], NULL);
        vk_destroy_buffer(&s_lp.light_ubo);
        vk_destroy_buffer(&s_lp.ssao_ubo);
        vk_destroy_buffer(&s_lp.tone_ubo);
        for (u32 r = 0; r + 1u < VK_PASS_RING; r++) { vk_destroy_buffer(&s_lp.xlight_ubo[r]); vk_destroy_buffer(&s_lp.xssao_ubo[r]); }
        if (s_lp.pool)        pvkDestroyDescriptorPool(d, s_lp.pool, NULL);
        if (s_lp.pipe_layout) pvkDestroyPipelineLayout(d, s_lp.pipe_layout, NULL);
        if (s_lp.set_layout)  pvkDestroyDescriptorSetLayout(d, s_lp.set_layout, NULL);
    }
    memset(&s_lp, 0, sizeof s_lp);
    memset(s_csnap, 0, sizeof s_csnap);  s_csnap_count = 0;
    memset(s_zrgba, 0, sizeof s_zrgba);  s_zrgba_count = 0;
}

/* [fx] Image files for texture packs (rsx_draw_engine.c PS3_MODS, PS3_MODS_DUMP):
 * PNG through stb (rsx_image_io.c). */
static int vk_eng_image_load(void* user, const char* path, u8** rgba, u32* w, u32* h)
{
    (void)user;
    unsigned ww = 0, hh = 0;
    const int ok = rsx_image_load_png(path, rgba, &ww, &hh);
    *w = ww; *h = hh;
    return ok;
}
static int vk_eng_image_save(void* user, const char* path, const u8* rgba, u32 w, u32 h, u32 row_bytes)
{
    (void)user;
    return rsx_image_save_png(path, rgba, w, h, row_bytes);
}

/* (rsx5, round 3) the texture calls timed for the HITCH line's slow= field */
static u32 vk_eng_texture_create_t(void* user, rsx_be_format fmt, u32 w, u32 h,
                                   u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    const u64 t0 = ps3_ft_now();
    const u32 hd = vk_eng_texture_create(user, fmt, w, h, mips, faces, remap, rsx_fmt);
    vk_slow_note("tex_create", t0);
    return hd;
}
static void vk_eng_texture_upload_t(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h,
                                    const void* src, u32 row_bytes, u32 rows)
{
    const u64 t0 = ps3_ft_now();
    vk_eng_texture_upload(user, texture, face, mip, w, h, src, row_bytes, rows);
    vk_slow_note("tex_upload", t0);
}
static void vk_eng_texture_release_t(void* user, u32 handle)
{
    const u64 t0 = ps3_ft_now();
    vk_eng_release(user, handle);
    vk_slow_note("tex_release", t0);
}

#include "vk_threaded_be.h"     /* (rsx-par) PS3RECOMP_VK_BT */
static const rsx_draw_backend s_vk_engine_backend = {
    .user                 = NULL,
    .image_load           = vk_eng_image_load,   /* [fx] texture packs */
    .image_save           = vk_eng_image_save,
    .init                 = vk_eng_init,
    .shutdown             = vk_eng_shutdown,
    .submit_and_wait      = vk_eng_submit_and_wait,
    .texture_create       = vk_eng_texture_create_t,
    .texture_upload       = vk_eng_texture_upload_t,
    .texture_create_3d    = vk_eng_texture_create_3d,
    .texture_upload_3d    = vk_eng_texture_upload_3d,
    .texture_release      = vk_eng_texture_release_t,
    .color_target_create  = vk_eng_color_target_create,
    .color_target_release = vk_eng_release,
    .surface_view         = vk_eng_surface_view,
    .depth_target_create  = vk_eng_depth_target_create,
    .depth_target_release = vk_eng_release,
    .depth_snapshot       = vk_eng_depth_snapshot,
    .color_snapshot       = vk_eng_color_snapshot,
    .color_target_create_guest = vk_eng_color_target_create_guest,   /* (fx12) */
    .color_reduce         = vk_eng_color_reduce,                     /* (fx12) */
    .depth_snapshot_rgba8 = vk_eng_depth_snapshot_rgba8,
    .light_pass           = vk_eng_light_pass,
    .ssao_pass            = vk_eng_ssao_pass,
    .ssao_half_depth      = vk_eng_ssao_half_depth,   /* (ripples) */
    .pipeline_create      = vk_eng_pipeline_create,
    .pipeline_release     = vk_eng_pipeline_release,
    .bind_targets         = vk_eng_bind_targets,
    .bind_pipeline        = vk_eng_bind_pipeline,
    .bind_vs_constants    = vk_eng_bind_vs_constants,
    .bind_vs_constants_range = vk_eng_bind_vs_constants_range,
    .bind_ps_constants    = vk_eng_bind_ps_constants,
    .bind_textures        = vk_eng_bind_textures,
    .bind_vertex_textures = vk_eng_bind_vertex_textures,
    .set_viewport         = vk_eng_set_viewport,
    .set_scissor          = vk_eng_set_scissor,
    .set_stencil_ref      = vk_eng_set_stencil_ref,
    .set_depth_bias       = vk_eng_set_depth_bias,
    .set_depth_bounds     = vk_eng_set_depth_bounds,
    .set_depth_clamp      = vk_eng_set_depth_clamp,
    .draw                 = vk_eng_draw,
    .vbuf_create          = vk_eng_vbuf_create,
    .vbuf_release         = vk_eng_vbuf_release,
    .draw_vbuf            = vk_eng_draw_vbuf,
    .draw_vbuf_ib         = vk_eng_draw_vbuf_ib,
    .draw_vbuf_ib_again   = vk_eng_draw_vbuf_ib_again,   /* (fastdraw) */
    .draw_raw             = vk_eng_draw_raw,             /* (pcr) PS3_PC_RENDER bit 32 */
    .raw_formats          = vk_eng_raw_formats,
    .set_skin             = vk_eng_set_skin,             /* (m4) PS3_PC_GPUSKIN */
    .draw_raw_ib          = vk_eng_draw_raw_ib,          /* (small spoons 2) PS3_PC_NP_SKIN */
    .vbuf_prefetch        = vk_eng_vbuf_prefetch,
    .vs_constants_gen     = vk_eng_vs_constants_gen,
    .clear_color          = vk_eng_clear_color,
    .clear_depth_stencil  = vk_eng_clear_depth_stencil,
    .present              = vk_eng_present,
    .readback             = vk_eng_readback,
    .edge_init            = vk_eng_edge_init,     /* (edge2) PS3RECOMP_EDGE_GPU */
    .edge_bind            = vk_eng_edge_bind,
};

static rsx_backend s_vulkan_backend = {
    .userdata           = &s_vk,
    .set_render_target  = vk_cb_track_state,
    .set_vertex_attribs = vk_cb_track_state,
    .set_depth_stencil  = vk_cb_track_state,
    .clear              = vk_cb_clear,
    .draw_arrays        = vk_cb_draw_arrays,
    .draw_indexed       = vk_cb_draw_indexed,
    .bind_texture       = vk_cb_bind_texture,
    .present            = vk_cb_present,
};

/* (sz2, 2026-11-20; SIZING ONLY, default off, a WRONG picture in its on state) PS3_DBG_VK_SKIP=1, or PS3_LIVEAB's
 * switch of that name: the draw engine's four draw entries (draw, draw_vbuf, draw_vbuf_ib, draw_vbuf_ib_again) are
 * swapped for stubs that return at once -- no descriptor set, constant window, bind or vkCmdDraw is recorded for a guest
 * draw; render passes, clears, copies, barriers, the backend's own passes and the present as always: the RSX thread's
 * Vulkan-side cost per draw, measured by its absence. Only when the variable is named (env or PS3_LIVEAB) does the
 * engine get a mutable copy of the table (else nothing changes); the swap happens once a frame on the RSX thread
 * (the slot's turn, vk_sz2_frame), so no draw sees half of it. No recording function is changed (PGO-neutral). */
struct rsx_draw_backend_sz2 { rsx_draw_backend t; };
static struct rsx_draw_backend_sz2 s_sz2_copy;
static void vk_sz2_draw(void* u, rsx_topology t, const void* v, u32 vc, u32 st, const u32* i, u32 ic)
{ (void)u; (void)t; (void)v; (void)vc; (void)st; (void)i; (void)ic; }
static void vk_sz2_draw_vbuf(void* u, rsx_topology t, u32 vb, u32 vc, u32 st, const u32* i, u32 ic)
{ (void)u; (void)t; (void)vb; (void)vc; (void)st; (void)i; (void)ic; }
static void vk_sz2_draw_vbuf_ib(void* u, rsx_topology t, u32 vb, u32 vc, u32 st, u32 ib, u32 ic)
{ (void)u; (void)t; (void)vb; (void)vc; (void)st; (void)ib; (void)ic; }
static const rsx_draw_backend* vk_sz2_install(const rsx_draw_backend* base)
{
    const char* e = getenv("PS3_DBG_VK_SKIP");
    const char* l = getenv("PS3_LIVEAB");
    if (!(e && *e) && !(l && strstr(l, "PS3_DBG_VK_SKIP"))) return base;
    s_sz2_copy.t = *base;
    s_sz2_be = &s_sz2_copy;
    VK_LOG("(sz2) PS3_DBG_VK_SKIP named: the draw entries can be swapped for stubs (sizing only)\n");
    return &s_sz2_copy.t;
}
static __attribute__((noinline)) void vk_sz2_frame(void)
{
    static int env = -1, was = -1;
    if (env < 0) { const char* e = getenv("PS3_DBG_VK_SKIP"); env = e ? atoi(e) : 0; }
    const int lab = g_ps3_lab[PS3_LAB_VKSKIP];
    const int now = lab >= 0 ? lab : env;
    if (now == was) return;
    rsx_draw_backend* t = &s_sz2_be->t;
    if (now) {
        t->draw = vk_sz2_draw; t->draw_vbuf = vk_sz2_draw_vbuf; t->draw_vbuf_ib = vk_sz2_draw_vbuf_ib;
        if (s_vk_engine_backend.draw_vbuf_ib_again) t->draw_vbuf_ib_again = vk_sz2_draw_vbuf_ib;
    } else {
        t->draw = s_vk_engine_backend.draw; t->draw_vbuf = s_vk_engine_backend.draw_vbuf;
        t->draw_vbuf_ib = s_vk_engine_backend.draw_vbuf_ib; t->draw_vbuf_ib_again = s_vk_engine_backend.draw_vbuf_ib_again;
    }
    if (was >= 0 || now)
        fprintf(stderr, "[RSX vulkan] (sz2) PS3_DBG_VK_SKIP=%d: guest draws %s\n", now, now ? "NOT recorded (sizing, wrong picture)" : "recorded");
    was = now;
}

/* [wide] at init, before the window: wide only when the setting asks for it
 * AND the title widened its cameras to match (else the game's 16:9 picture
 * would be stretched across wide targets) AND the engine draws (guest
 * programs: the vtable path never scales). */
static void vk_wide_decide(void)
{
    unsigned n = 16u, d = 9u, cw = 0u, ch = 0u;
    if (!ps3_aspect_wanted(&n, &d)) return;
    if (!vk_env_on("PS3RECOMP_VK_GUEST_PROGRAMS")) {
        VK_LOG("aspect %u:%u: needs the draw engine (PS3RECOMP_VK_GUEST_PROGRAMS=1); 16:9\n", n, d);
        return;
    }
    if (!ps3_aspect_game(&cw, &ch)) {
        VK_LOG("aspect %u:%u: the title did not widen its cameras (no aspect patch for this game or EBOOT); "
               "16:9, not stretched\n", n, d);
        return;
    }
    if (ch != s_vk.height || !cw || cw == s_vk.width || cw * 2u < s_vk.width || cw > 4u * s_vk.width) {
        VK_LOG("aspect %u:%u: the title's cameras see %ux%u, the guest draws %ux%u: 16:9\n", n, d, cw, ch,
               s_vk.width, s_vk.height);
        return;
    }
    s_wide.on = 1;
    s_wide.cw = cw;
}

#include "vk_vram.inc"                     /* (lowend) video memory: accounting, budget, [vram] */
/* (drawmerge) PS3_PC_BARMEM: what the driver says is left in `heap` (VK_EXT_memory_budget); 0 = no numbers */
static int vk_barmem_heap_left(u32 heap, VkDeviceSize* left)
{
    if (!s_vram.budget_ok || !s_vram.props2 || heap >= VK_MAX_MEMORY_HEAPS) return 0;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b;
    memset(&b, 0, sizeof b);
    b.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
    VkPhysicalDeviceMemoryProperties2 p;
    memset(&p, 0, sizeof p);
    p.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    p.pNext = &b;
    s_vram.props2(s_vk.phys, &p);
    if (!b.heapBudget[heap]) return 0;
    *left = b.heapBudget[heap] > b.heapUsage[heap] ? b.heapBudget[heap] - b.heapUsage[heap] : 0;
    return 1;
}

/* ---------------------------------------------------------------------------
 * Public entry points
 * -------------------------------------------------------------------------*/
/* AMD Adrenalin 26.3.1 .. 26.5.x miscompile some shaders on RDNA3/RDNA4 (black spots on faces; RPCS3 wiki
 * "Graphics Driver Issues": fixed in Adrenalin 26.6.1, 2026-06-02). The Windows driver store number
 * (32.0.xxxxx.xxxx) does not order across AMD's branches (26.6.1 is 32.0.31019.2002, an older 25.x
 * can be 32.0.31035.1003), so it is not used. AMD's proprietary driver reports the Adrenalin release in
 * VkPhysicalDeviceDriverProperties.driverInfo ("26.6.1 (LLPC)", AMD GPUOpen "Decoding Radeon Vulkan versions");
 * without it, the Vulkan driverVersion (major<<22 | minor<<12 | patch; 26.6.1 = 2.0.395, GPUOpen version table).
 * Logs it, and says it once in the in-game notice. PS3RECOMP_AMD_DRIVER_NOTICE=0 turns the notice off. */
#define VK_AMD_FIXED_ADRENALIN_Y 26
#define VK_AMD_FIXED_ADRENALIN_M 6
#define VK_AMD_FIXED_ADRENALIN_P 1
#define VK_AMD_FIXED_VKPATCH     395u
static void vk_amd_driver_check(void)
{
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    if (p.vendorID != 0x1002u) return;
    VkPhysicalDeviceDriverPropertiesKHR dr = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES_KHR };
    int have = 0;
    PFN_vkGetPhysicalDeviceProperties2KHR gp2 = (PFN_vkGetPhysicalDeviceProperties2KHR)
        pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceProperties2KHR");
    if (!gp2) gp2 = (PFN_vkGetPhysicalDeviceProperties2KHR)
        pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceProperties2");
    if (gp2 && vk_has_device_extension(s_vk.phys, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME)) {
        VkPhysicalDeviceProperties2KHR p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2_KHR, .pNext = &dr };
        gp2(s_vk.phys, &p2);
        have = 1;
    }
    const unsigned dv = p.driverVersion;
    VK_LOG("AMD driver: %s %s, Vulkan driverVersion %u.%u.%u (0x%08x)\n", have ? dr.driverName : "(unknown)",
           have ? dr.driverInfo : "", dv >> 22, (dv >> 12) & 0x3ffu, dv & 0xfffu, dv);
    /* only AMD's own Windows/Linux driver carries Adrenalin numbers; Mesa RADV does not */
    if (have && strncmp(dr.driverName, "AMD proprietary", 15) != 0 && strncmp(dr.driverName, "AMD open-source", 15) != 0) return;
    int old = -1, y = 0, m = 0, pa = 0;
    if (have && sscanf(dr.driverInfo, "%d.%d.%d", &y, &m, &pa) == 3 && y >= 18 && y <= 99) {
        old = (y * 10000 + m * 100 + pa) <
              (VK_AMD_FIXED_ADRENALIN_Y * 10000 + VK_AMD_FIXED_ADRENALIN_M * 100 + VK_AMD_FIXED_ADRENALIN_P);
        VK_LOG("AMD driver: Adrenalin %d.%d.%d, %s than %d.%d.%d\n", y, m, pa, old ? "older" : "not older",
               VK_AMD_FIXED_ADRENALIN_Y, VK_AMD_FIXED_ADRENALIN_M, VK_AMD_FIXED_ADRENALIN_P);
    } else if ((dv >> 22) == 2u && ((dv >> 12) & 0x3ffu) == 0u) {
        old = (dv & 0xfffu) < VK_AMD_FIXED_VKPATCH;
        VK_LOG("AMD driver: no Adrenalin version in driverInfo; Vulkan 2.0.%u is %s than 26.6.1 (2.0.%u)\n",
               dv & 0xfffu, old ? "older" : "not older", VK_AMD_FIXED_VKPATCH);
    }
    if (old != 1) return;
    VK_LOG("AMD driver older than 26.6.1: known shader bug on Radeon RX 7000/9000 (black spots on faces); update the driver\n");
    const char* off = getenv("PS3RECOMP_AMD_DRIVER_NOTICE");
    if (s_vk.windowed && !(off && off[0] == '0'))
        vk_overlay_notice_for("Your AMD driver is older than 26.6.1, which has a known shader bug on Radeon RX 7000/9000 cards. "
                              "Update your driver if you see black spots on faces.", 14.0);
}

/* (GitHub #151) vkCreateDevice with `s` (a features struct, NULL: none) first in dci's chain. The device creation's
 * fallbacks below rewrite dci.pNext (through chain_rest, or dci.pNext itself), which can drop it: it is put back
 * before every try, unless it is still in the chain. */
static VkResult vk_create_device_with(VkDeviceCreateInfo* dci, void* s)
{
    if (s) {
        const VkBaseInStructure* b = (const VkBaseInStructure*)dci->pNext;
        while (b && b != (const VkBaseInStructure*)s) b = b->pNext;
        if (!b) { ((VkBaseOutStructure*)s)->pNext = (VkBaseOutStructure*)dci->pNext; dci->pNext = s; }
    }
    return pvkCreateDevice(s_vk.phys, dci, NULL, &s_vk.device);
}

static int vk_init_all(u32 width, u32 height, const char* title)
{
    s_vk.width  = width  ? width  : 1280;
    s_vk.height = height ? height : 720;
    vk_wide_decide();                /* [wide] PS3RECOMP_ASPECT, before the window takes its shape */
    s_vk.dump_path = getenv("PS3RECOMP_VK_DUMP");
    /* (rsx5, round 3) the log writer (PS3RECOMP_LOG_ASYNC), the engine's [limits]
     * lines through it, game-side screenshots (before the swapchain: it may need
     * TRANSFER_SRC), the display's power state */
    vk_shot_init();
    { const char* pl = getenv("PS3RECOMP_PLAYLOG"); const char* lm = getenv("PS3RECOMP_LIMITS");
      if (((pl && *pl) || (lm && *lm && *lm != '0') || s_shot.req[0]) && vk_aio_start())
          g_rsx_log_hook = vk_aio_log_hook; }
    vk_disp_watch();

    vk_window_open(title);           /* no-op unless PS3RECOMP_VK_WINDOW is set */
    if (vk_load_library()) return -1;

    /* [up] Vulkan 1.2 when the loader offers it (Streamline/DLSS and FSR 2's
     * Vulkan back end want 1.2; nothing here uses a 1.1/1.2 entry point yet).
     * A 1.0 loader has no vkEnumerateInstanceVersion and refuses an
     * apiVersion above 1.0 (VK_ERROR_INCOMPATIBLE_DRIVER), so it stays 1.0
     * there; PS3RECOMP_VK_API=1.0 keeps 1.0 anywhere (a test switch). */
    s_vk.inst_api = VK_API_VERSION_1_0;
    { PFN_vkEnumerateInstanceVersion ev = (PFN_vkEnumerateInstanceVersion)
          pvkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
      uint32_t lv = 0;
      const char* av = getenv("PS3RECOMP_VK_API");
      if (ev && ev(&lv) == VK_SUCCESS && lv >= VK_API_VERSION_1_2 && !(av && !strcmp(av, "1.0")))
          s_vk.inst_api = VK_API_VERSION_1_2; }
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "ps3recomp", .pEngineName = "ps3recomp RSX",
                              /* (gp2) PS3RECOMP_VK_PS_WAVE32 needs 1.1: raised to it only when the loader has no 1.2 */
                              .apiVersion = vk_w32_instance_api() > s_vk.inst_api ? (s_vk.inst_api = VK_API_VERSION_1_1) : s_vk.inst_api };
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                .pApplicationInfo = &app };
    /* (lowend) VK_KHR_get_physical_device_properties2, when the loader has it:
     * the memory-budget query (vk_vram.inc) goes through its
     * vkGetPhysicalDeviceMemoryProperties2KHR on this 1.0 instance. */
    const char* iexts[33];
    u32 niext = 0;
    if (s_vk.windowed)
        for (u32 k = 0; k < s_vk.inst_ext_count && niext < 16u; k++) iexts[niext++] = s_vk.inst_exts[k];
    int props2 = 0;
    { u32 n = 0;
      if (pvkEnumerateInstanceExtensionProperties(NULL, &n, NULL) == VK_SUCCESS && n) {
          VkExtensionProperties* e = (VkExtensionProperties*)malloc(n * sizeof *e);
          if (e && pvkEnumerateInstanceExtensionProperties(NULL, &n, e) == VK_SUCCESS)
              for (u32 k = 0; k < n && !props2; k++)
                  props2 = !strcmp(e[k].extensionName, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
          free(e);
      } }
    for (u32 k = 0; k < niext && props2 == 1; k++)
        if (!strcmp(iexts[k], VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) props2 = 2;   /* already asked for */
    if (props2 == 1) iexts[niext++] = VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    /* [up] PS3RECOMP_UP_DLSS=1: the instance extensions NGX asks for (vk_dlss.cpp), those the loader has */
    if (vk_dlss_wanted()) {
        const char* want[16];
        const int nw = vk_dlss_instance_exts(want, 16);
        u32 n = 0;
        VkExtensionProperties* e = NULL;
        if (pvkEnumerateInstanceExtensionProperties(NULL, &n, NULL) == VK_SUCCESS && n &&
            (e = (VkExtensionProperties*)malloc(n * sizeof *e)) &&
            pvkEnumerateInstanceExtensionProperties(NULL, &n, e) == VK_SUCCESS)
            for (int w = 0; w < nw && niext < 32u; w++) {
                int have = 0, dup = 0;
                for (u32 k = 0; k < n; k++) have |= !strcmp(e[k].extensionName, want[w]);
                for (u32 k = 0; k < niext; k++) dup |= !strcmp(iexts[k], want[w]);
                if (have && !dup) iexts[niext++] = want[w];
                if (!have) VK_LOG("[dlss] the loader has no %s\n", want[w]);
            }
        free(e);
    }
    ci.enabledExtensionCount   = niext;
    ci.ppEnabledExtensionNames = niext ? iexts : NULL;
    VkResult ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    if (ir != VK_SUCCESS && s_vk.inst_api != VK_API_VERSION_1_0) {   /* [up] never fail over 1.2 */
        VK_LOG("vkCreateInstance at Vulkan 1.2 failed (VkResult %d): 1.0\n", (int)ir);
        s_vk.inst_api = app.apiVersion = VK_API_VERSION_1_0;
        s_w32.api11 = 0;                                              /* (gp2) PS3RECOMP_VK_PS_WAVE32 then off */
        ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    }
    if (ir != VK_SUCCESS && props2 == 1) {        /* (lowend) never fail over the extra extension */
        props2 = 0;
        ci.enabledExtensionCount = --niext;
        ci.ppEnabledExtensionNames = niext ? iexts : NULL;
        ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    }
    if (ir != VK_SUCCESS && s_vk.windowed) {
        vk_window_drop("vkCreateInstance with the surface extensions failed");
        props2 = 0;
        ci.enabledExtensionCount = 0;
        ci.ppEnabledExtensionNames = NULL;
        ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    }
    if (ir != VK_SUCCESS) { VK_LOG("vkCreateInstance failed (VkResult %d)\n", (int)ir); return -1; }
    if (vk_load_instance_functions()) return -1;
    if (props2)
        s_vram.props2 = (PFN_vkGetPhysicalDeviceMemoryProperties2KHR)
            pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceMemoryProperties2KHR");
    if (s_vk.windowed) {
        if (vk_load_wsi_instance_functions()) {
            vk_window_drop("the driver has no surface functions");
        } else if (!SDL_Vulkan_CreateSurface(s_vk.window, s_vk.instance, NULL, &s_vk.surface)) {
            char why[256];
            snprintf(why, sizeof why, "SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
            vk_window_drop(why);
        }
    }
    if (vk_pick_device()) {
        if (!s_vk.windowed) return -1;
        vk_window_drop("no device can present to the window");
        if (vk_pick_device()) return -1;
    }
    /* (lowend) a small card: lighter defaults, before anything reads them (the
     * engine, the targets and postfx come after this). Play only: a headless
     * run is a test (PS3RECOMP_LOWEND=1 still asks for it). */
    { const char* le = getenv("PS3RECOMP_LOWEND");
      if (s_vk.windowed || (le && le[0] == '1' && !le[1])) {
          VkPhysicalDeviceProperties pp;
          pvkGetPhysicalDeviceProperties(s_vk.phys, &pp);
          vk_overlay_lowend_auto(vk_vram_device_local_mb(), pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
                                 pp.deviceName);
      } }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = s_vk.queue_family,
                                    .queueCount = 1, .pQueuePriorities = &prio };
    const char* dev_exts[48];
    u32 ndext = 0;
    /* [aa] PS3RECOMP_MSAA's extensions first (none when it is off): the
     * fallbacks below drop the last one */
    u32 n_ms_ext = vk_ms_device_exts(dev_exts, props2 != 0);
    ndext = n_ms_ext;
    if (s_vk.windowed) dev_exts[ndext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    /* [up] PS3RECOMP_UP_DLSS=1: NGX's device extensions (those the device has), before the ones the
     * fallbacks below drop from the end; dropped as a group if the device will not take them */
    u32 n_dlss_at = ndext, n_dlss = 0;
    int dlss_gpu = vk_postfx_upscaler_setting() == 2;   /* [live] chosen at start, or an NVIDIA GPU (DLSS or Auto may pick it in the game) */
    if (!dlss_gpu && vk_dlss_wanted()) { VkPhysicalDeviceProperties pp; pvkGetPhysicalDeviceProperties(s_vk.phys, &pp); dlss_gpu = pp.vendorID == 0x10DEu; }
    if (vk_dlss_wanted() && dlss_gpu) {
        const char* want[32];
        const int nw = vk_dlss_device_exts(s_vk.instance, s_vk.phys, want, 32);
        for (int w = 0; w < nw && ndext < 40u; w++) {
            int dup = 0;
            for (u32 k = 0; k < ndext; k++) dup |= !strcmp(dev_exts[k], want[w]);
            if (dup) continue;
            if (!vk_has_device_extension(s_vk.phys, want[w])) { VK_LOG("[dlss] the device has no %s\n", want[w]); continue; }
            dev_exts[ndext++] = want[w]; n_dlss++;
        }
    }
    /* [up] AMD FSR 3.1 / 4 (vk_ffxup.cpp): AMD's Vulkan backend picks fp16 and wave64 shader variants whenever the
     * GPU offers them (ffx_vk.cpp GetDeviceCapabilitiesVK reads the extensions the GPU has, not those enabled), so
     * the device turns those features on when FSR may run. Dropped as a group if the device will not take them. */
    u32 n_ffx_at = ndext, n_ffx = 0;
    VkPhysicalDeviceShaderFloat16Int8Features ffx_f16 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES };
    VkPhysicalDeviceSubgroupSizeControlFeaturesEXT ffx_ssc = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT };
    /* (fx2) the Linux build's passes (tools/ffx_linux, DXC): the FP16 ones also use 16-bit integers (shaderInt16, a core
     * feature: set in `want` below), the two pyramid passes compute derivative groups (DXC's quad operations in a compute
     * shader: VK_KHR_compute_shader_derivatives, computeDerivativeGroupLinear) */
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR ffx_csd = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR };
    int ffx_i16 = 0, ffx_gpu16 = 0;
    void* ffx_head = NULL; void** ffx_tail = NULL;   /* the features chain, put first in dci.pNext */
    if ((vk_ffxup_wanted() || vk_fg_wanted()) && props2) {   /* (fx3) frame generation's passes: the same features */
        PFN_vkGetPhysicalDeviceFeatures2 gf2 = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceFeatures2");
        if (!gf2) gf2 = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceFeatures2KHR");
        VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR hcsd = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR };
        VkPhysicalDeviceShaderFloat16Int8Features hf16 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES };
        VkPhysicalDeviceSubgroupSizeControlFeaturesEXT hssc = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT };
        VkPhysicalDeviceFeatures2 hf2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        const int has16 = vk_has_device_extension(s_vk.phys, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
        const int hasss = vk_has_device_extension(s_vk.phys, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
        const int hascsd = vk_has_device_extension(s_vk.phys, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
        /* only the structures of extensions the device has */
        if (hascsd) { hcsd.pNext = hf2.pNext; hf2.pNext = &hcsd; }
        if (has16)  { hf16.pNext = hf2.pNext; hf2.pNext = &hf16; }
        if (hasss)  { hssc.pNext = hf2.pNext; hf2.pNext = &hssc; }
        if (gf2) gf2(s_vk.phys, &hf2);
        ffx_gpu16 = has16 && hf16.shaderFloat16;
        ffx_i16 = gf2 && hf2.features.shaderInt16;   /* set in `want` with the core features below */
        if (has16 && hf16.shaderFloat16 && ndext < 40u) {
            dev_exts[ndext++] = VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME; n_ffx++;
            ffx_f16.shaderFloat16 = VK_TRUE;
            ffx_head = &ffx_f16; ffx_tail = &ffx_f16.pNext;
        }
        if (hasss && hssc.subgroupSizeControl && ndext < 40u) {
            dev_exts[ndext++] = VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME; n_ffx++;
            ffx_ssc.subgroupSizeControl = VK_TRUE;
            ffx_ssc.computeFullSubgroups = hssc.computeFullSubgroups;
            if (ffx_tail) *ffx_tail = &ffx_ssc; else ffx_head = &ffx_ssc;
            ffx_tail = &ffx_ssc.pNext;
        }
        if (hascsd && hcsd.computeDerivativeGroupLinear && ndext < 40u) {
            dev_exts[ndext++] = VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME; n_ffx++;
            ffx_csd.computeDerivativeGroupLinear = VK_TRUE;
            if (ffx_tail) *ffx_tail = &ffx_csd; else ffx_head = &ffx_csd;
            ffx_tail = &ffx_csd.pNext;
        }
        VK_LOG("[fsr3] device features for AMD's FSR shaders: fp16 %s, int16 %s, subgroup size control %s, compute derivatives %s\n",
               ffx_f16.shaderFloat16 ? "on" : "no", ffx_i16 ? "on" : "no", ffx_ssc.subgroupSizeControl ? "on" : "no",
               ffx_csd.computeDerivativeGroupLinear ? "on" : "no");
    }
    /* (fg2) VK_GOOGLE_display_timing where the window system lists it (gamescope's WSI layer: Game Mode), with the frame
     * generation library: the display's real refresh for frame generation's pacing (vk_fg_present.inc fgp_refresh). */
    int fg_gdt = 0;
    if (s_vk.windowed && vk_fg_wanted() && ndext < 40u && vk_has_device_extension(s_vk.phys, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
        dev_exts[ndext++] = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME; fg_gdt = 1;
    }
    /* (input064) PS3_INPUT_PROBE only: present ids + present wait (when a frame is shown).
     * Here, not last: the fallbacks below drop the last extension. */
    u32 ilp_ext_at = 0, n_ilp_ext = 0;
    VkPhysicalDevicePresentIdFeaturesKHR ilp_fid = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .presentId = VK_TRUE };
    VkPhysicalDevicePresentWaitFeaturesKHR ilp_fw = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, .pNext = &ilp_fid, .presentWait = VK_TRUE };
    if (s_vk.windowed && (ilp_on() || vk_fgpw_wanted()) && vk_has_device_extension(s_vk.phys, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
        vk_has_device_extension(s_vk.phys, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
        ilp_ext_at = ndext;
        dev_exts[ndext++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
        dev_exts[ndext++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
        n_ilp_ext = 2;
    }
    /* (pcr) PS3_PC_RENDER bit 32: VK_EXT_vertex_input_dynamic_state for draw_raw's twin pipelines (the guest's
     * vertex formats, read by the GPU). Before float controls and the budget: their fallbacks drop the last one. */
    u32 vid_at = 0, n_vid = 0;
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vid_f = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT, .vertexInputDynamicState = VK_TRUE };
    /* GitHub #157 / #162: on Intel Arc B580 (Xe2) and Arc B390 the sun and the main lighting were gone with v0.6.4
     * (only the sky and the windows lit); PS3_PC_RENDER=12, i.e. bit 32 off, brought it back on both, while an
     * Intel UHD 770 (Xe-LP) draws it right. So on Intel GPUs (vendorID 0x8086) the GPU vertex conversion is off by
     * default: those draws take the CPU float4 fetch, as with PS3_PC_RENDER=12, and every other bit stays.
     * PS3_PC_RAW_INTEL=1 turns it back on there. PS3_PC_RAW_FORMATS=<hex> (test switch, unset = all): only the
     * guest formats in this mask go to the GPU (bit type*4+size-1, the [pcr-raw] formats line; a draw with any
     * other format takes the CPU fetch), to find the one format a driver reads wrong (0x0F0FFFFF: no SCALED
     * formats, types 5 S32K and 7 UB256). */
    int raw_vendor_off = 0;
    { const char* e = getenv("PS3_PC_RAW_INTEL");
      VkPhysicalDeviceProperties rp; pvkGetPhysicalDeviceProperties(s_vk.phys, &rp);
      if (rp.vendorID == 0x8086u && !(e && *e && *e != '0')) raw_vendor_off = 1;
      if (rp.vendorID == 0x8086u)
          VK_LOG("[pcr-raw] Intel GPU: GPU vertex conversion %s (PS3_PC_RAW_INTEL%s; GitHub #157 #162)\n",
                 raw_vendor_off ? "off" : "on", (e && *e) ? " set" : " unset: off on Intel"); }
    { extern int rsx_pcr_mask(void);
      if (raw_vendor_off) { /* logged above */ }
      else if ((rsx_pcr_mask() & 32) && vk_has_device_extension(s_vk.phys, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME)) {
          vid_at = ndext; dev_exts[ndext++] = VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME; n_vid = 1;
      } else if (rsx_pcr_mask() & 32) VK_LOG("[pcr-raw] the device has no VK_EXT_vertex_input_dynamic_state: GPU vertex conversion off\n"); }
    /* (amdnan) PS3RECOMP_VK_NAN_PRESERVE: the guest programs declare
     * SignedZeroInfNanPreserve (rsx_shader_spirv.h). Without it a driver may
     * compile them as if no value were ever NaN or infinite, and the
     * decompiler's NaN handling -- SAT's flush to 0, MIN/MAX's other operand,
     * the IEEE compares, NRM's zero guard, the export guards -- and the
     * game's own NaN filters are then free to vanish or turn around; GitHub
     * #27: flickering black spots on the cutscene faces on AMD's Windows
     * driver (RDNA3), not on NVIDIA or RADV. Default (#27): on for an AMD GPU
     * (vendorID 0x1002), off for every other GPU (their SPIR-V as before);
     * =0 off, =1 on. Needs VK_KHR_shader_float_controls (before the budget
     * extension: a failed device creation drops the last one) and the 32-bit
     * property.
     * PS3RECOMP_VK_DENORM=preserve|ftz (test switch; unset = the driver's own
     * choice, on every GPU): every guest program also declares DenormPreserve
     * (the RSX keeps fp32 denormals, RPCS3 #20078) or DenormFlushToZero (what
     * NVIDIA does) for fp32, when the device offers it. */
    int nanp = 0, denorm = 0, nanp_how;   /* how: 0 default off, 1 AMD default, 2 set on, 3 set off */
    { VkPhysicalDeviceProperties dp;
      pvkGetPhysicalDeviceProperties(s_vk.phys, &dp);
      const char* e = getenv("PS3RECOMP_VK_NAN_PRESERVE");
      const char* all = getenv("PS3RECOMP_AMD_NAN_FIX");   /* =0: every #27 AMD default off */
      const int amd_fix = dp.vendorID == 0x1002u &&
                          !(all && (!*all || !strcmp(all, "0") || !strcmp(all, "off")));
      const int want = e ? (*e && *e != '0') : amd_fix;
      nanp_how = e ? (want ? 2 : 3) : want;
      const char* d = getenv("PS3RECOMP_VK_DENORM");
      const int want_d = !d ? 0 : !strcmp(d, "preserve") ? 1 : !strcmp(d, "ftz") ? 2 : 0;
      const int want_e = vk_edge_wanted();   /* (edge2) PS3RECOMP_EDGE_GPU: the compute pass's fp32 modes */
      if ((want || want_d || want_e) && props2 &&
          vk_has_device_extension(s_vk.phys, VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME)) {
          PFN_vkGetPhysicalDeviceProperties2KHR gp2 = (PFN_vkGetPhysicalDeviceProperties2KHR)
              pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceProperties2KHR");
          VkPhysicalDeviceFloatControlsPropertiesKHR fc = {
              .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES_KHR };
          VkPhysicalDeviceProperties2KHR p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2_KHR,
                                                .pNext = &fc };
          if (gp2) {
              gp2(s_vk.phys, &p2);
              nanp = want && fc.shaderSignedZeroInfNanPreserveFloat32 ? 1 : 0;
              denorm = want_d == 1 ? (fc.shaderDenormPreserveFloat32 ? 1 : 0)
                     : want_d == 2 ? (fc.shaderDenormFlushToZeroFloat32 ? 2 : 0) : 0;
              s_eg.fc_ok = want_e && fc.shaderRoundingModeRTZFloat32 && fc.shaderDenormFlushToZeroFloat32 &&
                           fc.shaderSignedZeroInfNanPreserveFloat32 &&
                           fc.roundingModeIndependence != VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE &&
                           fc.denormBehaviorIndependence != VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE;
              if (want_e && !s_eg.fc_ok)
                  VK_LOG("[edge-gpu] the device has no fp32 round-toward-zero + flush-to-zero shader modes: Edge stays on the SPU\n");
          }
      }
      if (nanp || denorm || s_eg.fc_ok) dev_exts[ndext++] = VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME; }
    /* (lowend) VK_EXT_memory_budget: the heap's use and budget (vk_vram.inc) */
    s_vram.budget_ok = s_vram.props2 && vk_has_device_extension(s_vk.phys, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    if (s_vram.budget_ok) dev_exts[ndext++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME;
    /* (drawmerge) PS3_PC_DMERGE bit 2: runs of draw-twin draws as one indirect-count draw */
    int dmg_dic = 0;
    if ((vk_dmg_on() & 3) == 3 && vk_has_device_extension(s_vk.phys, VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME)) {
        dev_exts[ndext++] = VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME; dmg_dic = 1;
    }
    /* DXT (BC1-3) is how PS3 titles ship most textures; Vulkan gates it
     * behind a feature, enabled only when the device reports it. */
    VkPhysicalDeviceFeatures have, want;
    memset(&want, 0, sizeof want);
    if (ffx_i16) want.shaderInt16 = VK_TRUE;   /* (fx2) AMD's FSR FP16 passes (above); only when FSR may run */
    pvkGetPhysicalDeviceFeatures(s_vk.phys, &have);
    want.textureCompressionBC = have.textureCompressionBC;
    /* User clip planes (rsx_vp_apply_user_clip) write ClipDistance. */
    want.shaderClipDistance = have.shaderClipDistance;
    /* Per-attachment write masks and blend (COLOR_MASK_MRT/BLEND_ENABLE_MRT):
     * without independentBlend every attachment must share one state. */
    want.independentBlend = have.independentBlend;
    s_vk_indep_blend = have.independentBlend ? 1 : 0;
    /* NV4097_SET_ZMIN_MAX_CONTROL: a draw the RSX clamps at the near/far
     * planes instead of clipping (eng_apply_depth_clip). */
    want.depthClamp = have.depthClamp;
    if (dmg_dic) {   /* (drawmerge) */
        if (have.multiDrawIndirect && have.drawIndirectFirstInstance) { want.multiDrawIndirect = VK_TRUE; want.drawIndirectFirstInstance = VK_TRUE; }
        else dmg_dic = 0;
    }
    vk_postfx_device_features(&have, &want);   /* [postfx] samplerAnisotropy */
    s_vk_depth_clamp_ok = have.depthClamp ? 1 : 0;
    { const char* e = getenv("PS3_PC_DEPTH_BOUNDS"); const int use = !(e && e[0] == '0');
      want.depthBounds = (have.depthBounds && use) ? VK_TRUE : VK_FALSE; s_vk_dbounds_ok = want.depthBounds ? 1 : 0;
      g_rsx_dbounds_native = s_vk_dbounds_ok;
      fprintf(stderr, "[RSX vulkan] depth bounds: %s (PS3_PC_DEPTH_BOUNDS)\n",
              s_vk_dbounds_ok ? "the device's own test" : have.depthBounds ? "emulated (switched off)" : "emulated (the device has none)"); }
    /* (GitHub #151) PS3RECOMP_VK_SCALAR_LAYOUT=1 / 0: the device's scalarBlockLayout feature. v0.6.4 lost the device
     * (VK_ERROR_DEVICE_LOST) a few frames in on AMD's Windows driver (reported on RX 9070 XT and RX 6700 XT; tested on
     * an RX 9070 XT, Adrenalin 26.11.2): a black screen with sound. With this feature on (nothing else changed) it
     * plays; none of the
     * other features GPU-AV turns on helped, and validation (core, sync) reported nothing before the loss. The
     * feature only allows more buffer layouts in SPIR-V: no shader or call here changes. Unset: on for an AMD GPU
     * (vendorID 0x1002, as the #27 defaults decide), off for every other GPU (their device as before). Core in
     * Vulkan 1.2: only with a 1.2 instance and device, and only when the device reports it. Put in the chain by
     * vk_create_device_with before each try below; dropped last if the device will not take it. */
    VkPhysicalDeviceScalarBlockLayoutFeatures sbl_f = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES };
    { VkPhysicalDeviceProperties dp;
      pvkGetPhysicalDeviceProperties(s_vk.phys, &dp);
      const char* e = getenv("PS3RECOMP_VK_SCALAR_LAYOUT");
      const int want = (e && *e) ? *e != '0' : dp.vendorID == 0x1002u;
      int has = 0;
      if (want && s_vk.inst_api >= VK_API_VERSION_1_2 && dp.apiVersion >= VK_API_VERSION_1_2) {
          PFN_vkGetPhysicalDeviceFeatures2 gf2 = (PFN_vkGetPhysicalDeviceFeatures2)
              pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceFeatures2");
          VkPhysicalDeviceScalarBlockLayoutFeatures q = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES };
          VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q };
          if (gf2) { gf2(s_vk.phys, &f2); has = q.scalarBlockLayout ? 1 : 0; }
      }
      sbl_f.scalarBlockLayout = (want && has) ? VK_TRUE : VK_FALSE;
      VK_LOG("scalar block layout: %s (PS3RECOMP_VK_SCALAR_LAYOUT%s; GitHub #151)\n",
             sbl_f.scalarBlockLayout ? "on" : !want ? "off" : "off (needs Vulkan 1.2 and the device's feature)",
             (e && *e) ? " set" : dp.vendorID == 0x1002u ? " unset: AMD GPU default" : " unset: not an AMD GPU"); }
    void* const sbl = sbl_f.scalarBlockLayout ? (void*)&sbl_f : NULL;
    s_vk.bc_ok = have.textureCompressionBC ? 1 : 0;
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                               .enabledExtensionCount = ndext,
                               .ppEnabledExtensionNames = ndext ? dev_exts : NULL,
                               .pEnabledFeatures = &want };
    if (n_vid) dci.pNext = &vid_f;         /* (pcr) */
    if (n_ilp_ext) { ilp_fid.pNext = n_vid ? (void*)&vid_f : NULL; dci.pNext = &ilp_fw; }   /* (input064) */
    /* [up] FSR's features first; the fallbacks below then change the rest of the chain through *chain_rest */
    const void** chain_rest = &dci.pNext;
    if (ffx_head) { *ffx_tail = (void*)dci.pNext; dci.pNext = ffx_head; chain_rest = (const void**)ffx_tail; }
#ifdef GP2_PSTATS
    vk_ps_device(s_vk.phys, dev_exts, &ndext, &dci);
#endif
    /* (gp2) PS3RECOMP_VK_PS_WAVE32: its feature first in the chain, its extension last (the first thing a failed
     * creation drops); FSR's subgroup size control, when on, is shared instead of named twice */
    vk_w32_device(s_vk.phys, dev_exts, &ndext, &dci, ffx_ssc.subgroupSizeControl == VK_TRUE);
    if (s_w32.on && !s_w32.shared && chain_rest == &dci.pNext) chain_rest = (const void**)&s_w32.feat.pNext;
    VkResult dr_ = vk_create_device_with(&dci, sbl);
    if (dr_ != VK_SUCCESS && vk_w32_drop(&ndext, &dci)) {   /* (gp2) never fail over it */
        if (chain_rest == (const void**)&s_w32.feat.pNext) chain_rest = &dci.pNext;
        dr_ = vk_create_device_with(&dci, sbl);
    }
    if (dr_ != VK_SUCCESS && n_ilp_ext) {  /* (input064) never fail over the probe (added after DLSS's: drop it first) */
        memmove(dev_exts + ilp_ext_at, dev_exts + ilp_ext_at + 2, (ndext - ilp_ext_at - 2) * sizeof dev_exts[0]);
        ndext -= 2; n_ilp_ext = 0;
        dci.enabledExtensionCount = ndext;
        dci.ppEnabledExtensionNames = ndext ? dev_exts : NULL;
        *chain_rest = n_vid ? (void*)&vid_f : NULL;
        if (n_vid) vid_at -= 2;
        dr_ = vk_create_device_with(&dci, sbl);
    }
    if (dr_ != VK_SUCCESS && n_vid) {      /* (pcr) never fail over the dynamic vertex input */
        VK_LOG("[pcr-raw] the device would not take VK_EXT_vertex_input_dynamic_state (%d): GPU vertex conversion off\n", (int)dr_);
        memmove(dev_exts + vid_at, dev_exts + vid_at + 1, (ndext - vid_at - 1) * sizeof dev_exts[0]);
        ndext -= 1; n_vid = 0;
        dci.enabledExtensionCount = ndext;
        dci.ppEnabledExtensionNames = ndext ? dev_exts : NULL;
        if (n_ilp_ext) ilp_fid.pNext = NULL; else *chain_rest = NULL;
        dr_ = vk_create_device_with(&dci, sbl);
    }
    if (dr_ != VK_SUCCESS && n_ffx) {            /* [up] never fail over FSR's shader features */
        VK_LOG("[fsr3] the device would not take fp16 / subgroup size control / compute derivatives (%d): off\n", (int)dr_);
        ffx_f16.shaderFloat16 = VK_FALSE; ffx_csd.computeDerivativeGroupLinear = VK_FALSE;   /* (fx2) vk_ffxup_init's feats */
        memmove(dev_exts + n_ffx_at, dev_exts + n_ffx_at + n_ffx, (ndext - n_ffx_at - n_ffx) * sizeof dev_exts[0]);
        ndext -= n_ffx; n_ffx = 0;
        if (s_w32.shared) s_w32.on = 0;           /* (gp2) the wave size went with FSR's extension */
        dci.enabledExtensionCount = ndext;
        dci.ppEnabledExtensionNames = ndext ? dev_exts : NULL;
        dci.pNext = *chain_rest; chain_rest = &dci.pNext;
        dr_ = vk_create_device_with(&dci, sbl);
    }
    if (dr_ != VK_SUCCESS && n_dlss) {           /* [up] never fail over DLSS */
        VK_LOG("[dlss] the device would not take NGX's extensions (%d): DLSS off\n", (int)dr_);
        memmove(dev_exts + n_dlss_at, dev_exts + n_dlss_at + n_dlss, (ndext - n_dlss_at - n_dlss) * sizeof dev_exts[0]);
        ndext -= n_dlss; n_dlss = 0;
        dci.enabledExtensionCount = ndext;
        dci.ppEnabledExtensionNames = ndext ? dev_exts : NULL;
        dr_ = vk_create_device_with(&dci, sbl);
    }
    if (dr_ != VK_SUCCESS && n_ms_ext) {         /* [aa] never fail over MSAA */
        VK_LOG("[aa] WARNING: the device would not take MSAA's extensions (%d): MSAA off\n", (int)dr_);
        memmove(dev_exts, dev_exts + n_ms_ext, (ndext - n_ms_ext) * sizeof dev_exts[0]);
        ndext -= n_ms_ext; n_ms_ext = 0; s_ms.exts = 0;
        dci.enabledExtensionCount = ndext;
        dci.ppEnabledExtensionNames = ndext ? dev_exts : NULL;
        dr_ = vk_create_device_with(&dci, sbl);
    }
    if (dr_ != VK_SUCCESS && s_vram.budget_ok) {   /* (lowend) never fail over the budget extension */
        s_vram.budget_ok = 0;
        dci.enabledExtensionCount = --ndext;
        dci.ppEnabledExtensionNames = ndext ? dev_exts : NULL;
        dr_ = vk_create_device_with(&dci, sbl);
    }
    if (dr_ != VK_SUCCESS && (nanp || denorm || s_eg.fc_ok)) {   /* (amdnan) nor over float controls */
        nanp = denorm = 0; s_eg.fc_ok = 0;
        dci.enabledExtensionCount = --ndext;
        dci.ppEnabledExtensionNames = ndext ? dev_exts : NULL;
        dr_ = vk_create_device_with(&dci, sbl);
    }
    if (dr_ != VK_SUCCESS && sbl) {               /* (#151) nor over scalar block layout (first in the chain) */
        VK_LOG("the device would not take scalar block layout (%d): off\n", (int)dr_);
        if (dci.pNext == sbl) dci.pNext = sbl_f.pNext;
        sbl_f.scalarBlockLayout = VK_FALSE;
        dr_ = vk_create_device_with(&dci, NULL);
    }
    VK_CHECK(dr_, "vkCreateDevice");
    if (n_dlss) vk_dlss_init(s_vk.instance, s_vk.phys, s_vk.device, pvkGetInstanceProcAddr, pvkGetDeviceProcAddr);   /* [up] */
    if (vk_ffxup_wanted())   /* [up] AMD FSR 3.1 / 4; (fx2) with what the device got for its passes */
        vk_ffxup_init(s_vk.phys, s_vk.device, pvkGetDeviceProcAddr,
                      (ffx_f16.shaderFloat16 ? VK_FFXUP_F16 : 0u) | (want.shaderInt16 ? VK_FFXUP_I16 : 0u) |
                      (ffx_csd.computeDerivativeGroupLinear ? VK_FFXUP_DERIV : 0u) | (ffx_gpu16 ? VK_FFXUP_GPU_F16 : 0u));
    if (vk_fg_wanted())      /* (fx3) AMD FSR 3 frame generation: its own library, the same device features */
        vk_fg_init(s_vk.phys, s_vk.device, pvkGetDeviceProcAddr,
                   (ffx_f16.shaderFloat16 ? VK_FFXUP_F16 : 0u) | (want.shaderInt16 ? VK_FFXUP_I16 : 0u) |
                   (ffx_csd.computeDerivativeGroupLinear ? VK_FFXUP_DERIV : 0u) | (ffx_gpu16 ? VK_FFXUP_GPU_F16 : 0u));
    { VkPhysicalDeviceProperties dp;   /* [up] the version the device may use */
      pvkGetPhysicalDeviceProperties(s_vk.phys, &dp);
      const u32 dv = VK_MAKE_API_VERSION(0, VK_API_VERSION_MAJOR(dp.apiVersion), VK_API_VERSION_MINOR(dp.apiVersion), 0);
      s_vk.api = dv < s_vk.inst_api ? dv : s_vk.inst_api;
      VK_LOG("Vulkan %u.%u (instance %u.%u, device %u.%u)\n",
             VK_API_VERSION_MAJOR(s_vk.api), VK_API_VERSION_MINOR(s_vk.api),
             VK_API_VERSION_MAJOR(s_vk.inst_api), VK_API_VERSION_MINOR(s_vk.inst_api),
             VK_API_VERSION_MAJOR(dp.apiVersion), VK_API_VERSION_MINOR(dp.apiVersion)); }
    if (n_ilp_ext) {   /* (input064) PS3_INPUT_PROBE */
        s_ilp_wait_fn = (PFN_vkWaitForPresentKHR)pvkGetDeviceProcAddr(s_vk.device, "vkWaitForPresentKHR");
#ifndef _WIN32
        s_ilp_wait_fn = NULL;   /* the waiter thread is Windows-only */
#endif
    }
    ilp_set_present_wait(s_ilp_wait_fn != NULL);
    vk_fgpw_set_fn(n_ilp_ext ? (PFN_vkWaitForPresentKHR)pvkGetDeviceProcAddr(s_vk.device, "vkWaitForPresentKHR") : NULL);   /* (fg2) */
    if (fg_gdt) vk_fg_gdt_set((PFN_vkGetRefreshCycleDurationGOOGLE)pvkGetDeviceProcAddr(s_vk.device, "vkGetRefreshCycleDurationGOOGLE"),
                              (PFN_vkGetPastPresentationTimingGOOGLE)pvkGetDeviceProcAddr(s_vk.device, "vkGetPastPresentationTimingGOOGLE"));
    if (dmg_dic) {   /* (drawmerge) */
        s_vk_diic = (PFN_vkCmdDrawIndexedIndirectCountKHR)pvkGetDeviceProcAddr(s_vk.device, "vkCmdDrawIndexedIndirectCountKHR");
        VK_LOG("[dmerge] indirect-count runs: vkCmdDrawIndexedIndirectCountKHR %s\n", s_vk_diic ? "loaded" : "MISSING");
    } else if ((vk_dmg_on() & 3) == 3) VK_LOG("[dmerge] no VK_KHR_draw_indirect_count / multiDrawIndirect: draws one by one\n");
    if (n_vid) {   /* (pcr) draw_raw: vkCmdSetVertexInputEXT, and which guest formats the device reads as vertex input */
        s_vk_setvi = (PFN_vkCmdSetVertexInputEXT)pvkGetDeviceProcAddr(s_vk.device, "vkCmdSetVertexInputEXT");
        s_raw_fmts = 0;
        if (s_vk_setvi)
            for (u32 t = 1; t <= 7; t++)
                for (u32 z = 1; z <= 4; z++) {
                    const VkFormat f = vk_raw_format(t, z);
                    if (f == VK_FORMAT_UNDEFINED) continue;
                    VkFormatProperties fp; memset(&fp, 0, sizeof fp);
                    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, f, &fp);
                    if (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) s_raw_fmts |= 1u << (t * 4u + z - 1u);
                }
        { const char* fm = getenv("PS3_PC_RAW_FORMATS");   /* GitHub #157 / #162 test switch (see above) */
          if (fm && *fm) { const u32 keep = (u32)strtoul(fm, NULL, 16); s_raw_fmts &= keep;
                           VK_LOG("[pcr-raw] PS3_PC_RAW_FORMATS=0x%08X: only these guest formats go to the GPU\n", keep); } }
        VK_LOG("[pcr-raw] dynamic vertex input on: vkCmdSetVertexInputEXT %s, formats 0x%08X\n",
               s_vk_setvi ? "loaded" : "MISSING", s_raw_fmts);
        if (!s_vk_setvi) s_raw_fmts = 0;
        { extern int g_pcr_raw_ready;   /* GitHub #157 / #162: GPU skinning's default needs the full raw path */
          const char* fm = getenv("PS3_PC_RAW_FORMATS");
          __atomic_store_n(&g_pcr_raw_ready, (s_vk_setvi && s_raw_fmts && !(fm && *fm)) ? 1 : 0, __ATOMIC_RELEASE); }
    }
    if (ilp_on()) VK_LOG("[inprobe] present wait: %s\n", s_ilp_wait_fn ? "VK_KHR_present_wait (shown = on the display)"
                                                                       : "none (stages end at the submit)");
    rsx_spirv_set_nan_preserve(nanp);
    rsx_spirv_set_denorm(denorm);
    {   /* GitHub #27: one startup line for every NaN rule and how it was decided */
        static const char* const how_txt[4] = { "off", "on (AMD default)", "on (set)", "off (set)" };
        char fp[192];
        rsx_fp_nan_rules_describe(fp, sizeof fp);
        VK_LOG("#27 NaN rules: PS3RECOMP_VK_NAN_PRESERVE %s, PS3RECOMP_VK_DENORM %s, %s"
               " (=0 turns one off, =1 on; PS3RECOMP_AMD_NAN_FIX=0 = all AMD defaults off)\n",
               nanp ? how_txt[nanp_how & 3]
                    : (nanp_how == 1 || nanp_how == 2) ? "off (the driver does not offer it)" : how_txt[nanp_how & 3],
               denorm == 1 ? "preserve" : denorm == 2 ? "ftz" : "driver default", fp);
    }
    VK_LOG("GPU memory: %u MB (heap %d)%s\n", vk_vram_device_local_mb(), s_vram.dl_heap,
           s_vram.budget_ok ? ", budget numbers on (VK_EXT_memory_budget)" : ", no budget numbers");
    {   /* (specs, 2026-12-07) one [specs] line: the machine as the OS / CPU / driver report it, and what follows */
        extern void ps3_host_specs_line(const char*, unsigned, int, unsigned, int, int);
        VkPhysicalDeviceProperties sp;
        pvkGetPhysicalDeviceProperties(s_vk.phys, &sp);
        ps3_host_specs_line(sp.deviceName, sp.vendorID, sp.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
                            vk_vram_device_local_mb(), s_vram.budget_ok, vk_overlay_lowend_state());
    }
    if (vk_load_device_functions()) return -1;
#ifdef GP2_PSTATS
    vk_ps_load();
#endif
    vk_ms_device_ready();                         /* [aa] the sample count in effect */
    if (s_vk.windowed && vk_load_wsi_device_functions())
        vk_window_drop("the driver has no swapchain functions");
    pvkGetDeviceQueue(s_vk.device, s_vk.queue_family, 0, &s_vk.queue);
    vk_sc_open(title);               /* the shader + pipeline disk caches */
    vk_postfx_init(s_vk.instance, s_vk.phys, s_vk.device, pvkGetInstanceProcAddr,   /* [postfx] */
                   vk_vram_gdpa, s_sc.pc);                 /* (lowend) its allocations counted */

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = s_vk.queue_family };
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s_vk.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    cai.commandBufferCount = vk_fif_nslots();   /* (rx1) the slots that exist (was VK_FIF_MAX = 2) */
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, s_fif_cmd), "vkAllocateCommandBuffers");
    cai.commandBufferCount = VK_FIF_MAX * VK_MS_MAX;   /* (midsub) here: the pool is the worker's once it records */
    if (pvkAllocateCommandBuffers(s_vk.device, &cai, &s_ms_cb[0][0]) != VK_SUCCESS) memset(s_ms_cb, 0, sizeof s_ms_cb);
    memset(s_ms_n, 0, sizeof s_ms_n);
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    for (u32 k = 0; k < vk_fif_nslots(); k++)
        VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_fif_fence[k]), "vkCreateFence");
    s_fif_cur = 0;
    s_vk.cmd = s_fif_cmd[0];
    s_vk.fence = s_fif_fence[0];

    if (vk_pick_depth_format()) return -1;
    if (vk_create_image(&s_vk.color, VK_FORMAT_R8G8B8A8_UNORM, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT /* [postfx] reads it */, VK_IMAGE_ASPECT_COLOR_BIT)) return -1;
    if (vk_create_image(&s_vk.depth, s_vk.depth_format, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_DS_ASPECT)) return -1;
    if (vk_create_host_buffer(&s_vk.readback, (VkDeviceSize)s_vk.width * s_vk.height * 4u,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return -1;
    if (vk_create_render_pass()) return -1;
    if (vk_create_pipeline_objects()) return -1;
    if (vk_guest_init()) {
        VK_LOG("guest programs: setup failed, fixed-function path only\n");
        vk_guest_shutdown();
    }

    /* Both targets UNDEFINED -> GENERAL once. Colour starts opaque black so a
     * present before the first clear reads defined memory; depth starts at
     * the FAR plane, not zero -- zero is the near plane, and a guest that
     * enables LESS before its first depth clear would draw nothing (the
     * null backend makes the same choice). */
    if (vk_begin()) return -1;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(s_vk.depth.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageSubresourceRange dr = { VK_DS_ASPECT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &dr);
    if (vk_submit_and_wait()) return -1;

    if (s_vk.windowed) {
        VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        int sem_bad = 0;                        /* (rx1) one per slot that exists (vk_fif_nslots) */
        for (u32 k = 0; k < vk_fif_nslots(); k++)
            if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_fif_acq[k]) != VK_SUCCESS) sem_bad = 1;
        if (sem_bad || (s_vk.sem_acquire = s_fif_acq[s_fif_cur], vk_create_swapchain()))
            vk_window_drop("the swapchain could not be created");
    }
    if (s_vk.windowed && s_vk.swapchain) {   /* [overlay] the live settings and the HUD / menu */
        ps3_setting_register("PS3RECOMP_FPS_CAP", vk_set_fps_cap);
        ps3_setting_register("PS3RECOMP_VK_PRESENT", vk_set_present);
        ps3_setting_register("PS3RECOMP_VK_FULLSCREEN", vk_set_fullscreen);
        ps3_setting_register("PS3RECOMP_VK_CAPTURE_FRIENDLY", vk_set_capture_friendly);
        ps3_setting_register("PS3RECOMP_FRAMEGEN", vk_fg_set_opt);   /* (fx3) Frame generation, live */
        const vk_overlay_attach_info oi = {
            vk_qlk_gipa_or(pvkGetInstanceProcAddr), s_vk.instance, s_vk.phys, s_vk.device, s_vk.queue_family, s_vk.queue,
            s_vk.window, s_vk.width, s_vk.height };
        vk_overlay_attach(&oi);
        vk_amd_driver_check();
        ps3_discord_start();                 /* [discord] Rich Presence once the window is up (PS3_DISCORD=0: off) */
    }
    return 0;
}

/* (cpu-compat / GPUs, 2026-11-30) A player's start (PS3RECOMP_VK_WINDOW=1) whose Vulkan cannot start, or that lost
 * its window on the way: say so and stop. It used to log "[rsx] backend init FAILED" (or "continuing headless") and run
 * on with no window at all -- the game "does not open", with a process left behind. Typical: an Intel HD 2000-4600
 * (Sandy Bridge to Haswell) on Windows has no Vulkan driver; an old driver; a remote desktop session. Headless runs
 * (tests) return as before. */
static void vk_init_failed_message(int had_lib, int had_inst, int had_phys, const char* gpu)
{
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    const char* what =
        !had_lib  ? "Windows/Linux has no Vulkan driver for this PC's graphics (no Vulkan loader)." :
        !had_inst ? "the graphics driver would not start Vulkan (it may be too old)." :
        !had_phys ? "no graphics card or chip with a usable Vulkan driver was found." :
                    "the Vulkan driver of the graphics card below failed to start the game.";
    char msg[1024];
    snprintf(msg, sizeof msg,
             "The game could not open its window: %s\n\nGraphics: %s\n\n"
             "The port draws with Vulkan 1.0 or newer. Update the graphics driver (NVIDIA, AMD or Intel's own, "
             "not only Windows Update's). Intel HD Graphics 2000-4600 (2011-2014 processors) have no Vulkan "
             "driver on Windows; on such a PC use the graphics card if there is one. "
             "PS3RECOMP_VK_DEVICE=<n> picks another device (the log lists them).",
             what, gpu && *gpu ? gpu : "(none found)");
    fprintf(stderr, "[RSX vulkan] FATAL for play: %s (graphics: %s)\n", what, gpu && *gpu ? gpu : "none");
    fflush(stderr);
#ifdef _WIN32
    const char* quiet = getenv("PS3_NO_MSGBOX");
    if (!(quiet && *quiet == '1')) MessageBoxA(NULL, msg, "inFAMOUS 2 port", MB_OK | MB_ICONERROR);
    { extern void ps3_stderr_relay_flush(unsigned ms); ps3_stderr_relay_flush(1000); }   /* (open-stall) the lines above reach the log */
    ExitProcess(5);
#else
    fprintf(stderr, "%s\n", msg);
    _exit(5);
#endif
}

int rsx_vulkan_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_vk, 0, sizeof s_vk);
    if (vk_init_all(width, height, title)) {
        char gpu[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE + 32] = "";
        if (s_vk.phys && pvkGetPhysicalDeviceProperties) {
            VkPhysicalDeviceProperties p;
            pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
            snprintf(gpu, sizeof gpu, "%s (Vulkan %u.%u)", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion));
        }
        const int had_lib = s_vk.lib != NULL, had_inst = s_vk.instance != VK_NULL_HANDLE, had_phys = s_vk.phys != VK_NULL_HANDLE;
        rsx_vulkan_backend_shutdown();
        vk_init_failed_message(had_lib, had_inst, had_phys, gpu);
        return -1;
    }
    if (!s_vk.window && vk_env_on("PS3RECOMP_VK_WINDOW")) {   /* a window was asked for and dropped on the way */
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
        char gpu[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE + 64];
        snprintf(gpu, sizeof gpu, "%s (it cannot show a picture in a window here)", p.deviceName);
        vk_init_failed_message(1, 1, 1, gpu);
    }
    /* One path at a time: the FIFO walker feeds both the rsx_state vtable
     * and the register-file engine, so registering both would record every
     * draw twice (the rule the Metal backend's init follows).
     *
     * With guest programs on, the engine is the default -- as it became
     * Metal's once every host mode passed through it. It builds every
     * pipeline from the guest's programs, so without them it has nothing to
     * draw with, and the vtable's fixed-function path stays the default.
     * Either way PS3RECOMP_RSX_ENGINE=dispatch|vtable overrides. */
    /* PS3RECOMP_VK_TEX3D=0 (A/B): no 3D textures -- a volume is its first
     * slice sampled in 2D, as before vk_eng_texture_create_3d. */
    { static rsx_draw_backend no3d, wide, up, jit;
      const rsx_draw_backend* base = &s_vk_engine_backend;
      const char* e = getenv("PS3RECOMP_VK_TEX3D");
      if (e && e[0] == '0') {
          no3d = *base; no3d.texture_create_3d = NULL; no3d.texture_upload_3d = NULL;
          base = &no3d;
          VK_LOG("engine: 3D textures off (PS3RECOMP_VK_TEX3D=0)\n");
      }
      /* [wide] the HUD flags only while the picture is wide: at 16:9 the
       * engine skips its PS3_ASPECT_HUD_AFTER work entirely (no set_hud) */
      if (s_wide.on) { wide = *base; wide.set_hud = vk_eng_set_hud; base = &wide; }
      /* [up] PS3RECOMP_UPSCALE_MODE at 16:9 ((ui1) and wide, PS3RECOMP_UP_WIDE_SPLIT): the composite flag
       * (vk_upscale.inc; nothing happens when the engine's init finds no window size) */
      if ((vk_postfx_upscale_mode() || vk_live_wanted()) && (!s_wide.on || vk_up_wide_split())) {   /* [live] any time: the mode may change */
          up = *base; up.set_composite = vk_eng_set_composite; base = &up;
      }
      /* [up] PS3RECOMP_UP_JITTER=1: the frame's sub-pixel jitter (vk_upscale.inc) */
      if (vk_up_jitter_env()) { jit = *base; jit.get_jitter = vk_eng_get_jitter; base = &jit; }
      /* [up] PS3_UP_CAMERA (the title's camera; the game patch sets it): camera motion vectors at the
       * composite, made only when something asks (PS3RECOMP_UP_MV=1 or PS3RECOMP_UP_MV_DEBUG): no
       * temporal upscaler reads them yet */
      { const char* ce = getenv("PS3_UP_CAMERA");
        const char* mv = getenv("PS3RECOMP_UP_MV"); const char* md = getenv("PS3RECOMP_UP_MV_DEBUG");
        if (ce && *ce && ((mv && *mv == '1') || (md && *md && *md != '0') || vk_postfx_upscaler() == 1 || vk_dlss_wanted() ||
                          (vk_live_wanted() && (!s_wide.on || vk_up_wide_split())))) {   /* [live] FSR 2 / DLSS may be chosen in the game */ if (base != &jit) { jit = *base; base = &jit; } jit.set_camera = vk_eng_set_camera; } }
      base = vk_sz2_install(base);   /* (sz2) PS3_DBG_VK_SKIP named: a mutable copy of what the engine gets (else base) */
      const rsx_draw_backend* bt = vk_bt_install(base);   /* (rsx-par) PS3RECOMP_VK_BT */
      rsx_draw_engine_set_backend(bt ? bt : base); }
    rsx_draw_engine_set_default(s_g.on ? 1 : 0);
    if (rsx_draw_engine_enabled() && rsx_draw_engine_init(s_vk.width, s_vk.height) == 0)
        s_vk.eng_active = 1;
    else {
        vk_res_off();                    /* [res] the vtable path draws at the guest's size */
        rsx_set_backend(&s_vulkan_backend);
    }
    VK_LOG("%s path\n", s_vk.eng_active ? "register-file draw engine" : "vtable");
    VK_LOG("offscreen target %ux%u ready, depth format %d (%s)\n",
           s_vk.width, s_vk.height, (int)s_vk.depth_format, title ? title : "");
    return 0;
}

static int s_vk_holding;   /* the shutdown hold loop is running: Esc ends it (pump_messages) */
void rsx_vulkan_backend_shutdown(void)
{
    vk_tq_stop();                        /* PS3RECOMP_VK_THREADED: drain, real entry points back */
#ifdef _WIN32
    if (s_bt_on)                         /* (rsx-par) PS3RECOMP_VK_BT */
        VK_LOG("backend thread: %llu binds not resent, surface views %llu from the memo / %llu asked\n",
               (unsigned long long)s_bt_dedup_n, (unsigned long long)s_bt_sv_hit, (unsigned long long)s_bt_sv_miss);
#endif
    if (rsx_get_backend() == &s_vulkan_backend) rsx_set_backend(NULL);
    if (s_vk.eng_active) { rsx_draw_engine_shutdown(); s_vk.eng_active = 0; }
    rsx_draw_engine_set_backend(NULL);
    if (s_vk.windowed && s_vk.swapchain && s_vk.presented && s_vk.hold_seconds > 0.0) {
        VK_LOG("holding the last frame on screen for %.1f s "
               "(Esc or closing the window ends it early)\n", s_vk.hold_seconds);
        const Uint64 end = SDL_GetTicks() + (Uint64)(s_vk.hold_seconds * 1000.0);
        s_vk_holding = 1;
        while (s_vk.windowed && SDL_GetTicks() < end) {
            if (rsx_vulkan_backend_pump_messages() != 0) break;
            vk_present_window();         /* FIFO: paced by the display */
        }
        s_vk_holding = 0;
    }
    vk_fgp_flush();                      /* (fx3) frame generation: its presents done, its thread and context gone */
    if (s_vk.device && pvkDeviceWaitIdle) pvkDeviceWaitIdle(s_vk.device);
    vk_fg_teardown();
    if (s_vk.windowed || s_vk.window) vk_window_drop(NULL);
    if (s_vk.device) {
        if (pvkDeviceWaitIdle) pvkDeviceWaitIdle(s_vk.device);
        vk_postfx_shutdown();            /* [postfx] */
        vk_dlss_shutdown();              /* [up] */
        vk_ffxup_shutdown();             /* [up] */
        vk_guest_shutdown();
        for (int i = 0; i < VK_PIPELINE_SLOTS; i++)
            if (s_vk.pipelines[i]) pvkDestroyPipeline(s_vk.device, s_vk.pipelines[i], NULL);
        if (s_vk.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_vk.pipe_layout, NULL);
        if (s_vk.desc_pool)   pvkDestroyDescriptorPool(s_vk.device, s_vk.desc_pool, NULL);
        if (s_vk.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_vk.set_layout, NULL);
        if (s_vk.sampler)     pvkDestroySampler(s_vk.device, s_vk.sampler, NULL);
        for (u32 i = 0; i < s_vk.samp_count; i++)
            pvkDestroySampler(s_vk.device, s_vk.samp_cache[i].s, NULL);
        if (s_vk.vs)          pvkDestroyShaderModule(s_vk.device, s_vk.vs, NULL);
        if (s_vk.fs)          pvkDestroyShaderModule(s_vk.device, s_vk.fs, NULL);
        if (s_vk.framebuffer) pvkDestroyFramebuffer(s_vk.device, s_vk.framebuffer, NULL);
        if (s_vk.render_pass) pvkDestroyRenderPass(s_vk.device, s_vk.render_pass, NULL);
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) vk_destroy_image(&s_vk.tex[u]);
        vk_destroy_image(&s_vk.dummy);
        vk_destroy_image(&s_vk.depth);
        vk_res_off();                    /* [res] the scaled display image */
        vk_destroy_image(&s_vk.color);
        vk_destroy_buffer(&s_vk.vertices);
        vk_destroy_buffer(&s_vk.readback);
        if (s_vk.fence) pvkDestroyFence(s_vk.device, s_vk.fence, NULL);
        if (s_vk.pool)  pvkDestroyCommandPool(s_vk.device, s_vk.pool, NULL);
        vk_sc_close();
        pvkDestroyDevice(s_vk.device, NULL);
    }
    if (s_vk.instance && pvkDestroyInstance) pvkDestroyInstance(s_vk.instance, NULL);
    if (s_vk.lib) dlclose(s_vk.lib);
    free(s_vk.cpu_verts);
    memset(&s_vk, 0, sizeof s_vk);
}

/* ---- PS3RECOMP_PLAYLOG=<file>: a play session's frame record (tools/play.ps1) ----
 * Light enough to leave on while playing: one line per second (fps, frame-time
 * p50/p99/max, frames over 17/25/33/50 ms, guest draws per frame) and one per
 * frame over 50 ms (HITCH), flushed once a second so a killed game loses at
 * most a second; F9 in the game window writes a MARK ("that felt bad").
 * Read by tools/playlog_report.py. */
static struct {
    int    state;                       /* 0 unread, 1 on, -1 off */
    FILE*  f;
    double t0, last, sec_start;
    float  dt[4096];
    u32    n;
    double draw_sum;                    /* guest draws of the frames in dt[] */
    int    mark;
    double hitch_s;                     /* PS3RECOMP_PLAYLOG_HITCH_MS (default 50) */
    double dip_s, dip_next;             /* (#171) PS3RECOMP_PLAYLOG_DIP_MS (default 25; 0 off): DIP lines, at most 2 a second */
    double dip_ema;                     /* the frame time smoothed: a 30 fps movie/loading screen is its pace, not a dip */
    u32    dip_n;                       /* DIP lines written (at most 3000 a session) */
    int    lim_pending;                 /* (rsx5) a limit event this second: one LIMIT line */
} s_pl;
/* (freeze-events) the play log's own cost (vk_playlog_frame, below) */
static struct { u64 ns, frames, rehash, t_first; double clk_ns; u64 last_ns, last_frames, last_rehash, last_t; } s_plc;
/* (rsx5, round 3) The RSX thread builds each frame's lines here and hands
 * them to the log writer (vk_aio): it never writes the file itself -- with
 * PS3RECOMP_LOG_ASYNC=0 it does, as before (the time it takes: io=). */
static char s_plb[32768];
static size_t s_plb_n;
static void plb_printf(const char* fmt, ...)
{
    if (s_plb_n >= sizeof s_plb - 1) return;
    va_list ap; va_start(ap, fmt);
    const int k = vsnprintf(s_plb + s_plb_n, sizeof s_plb - s_plb_n, fmt, ap);
    va_end(ap);
    if (k > 0) s_plb_n += (size_t)k < sizeof s_plb - s_plb_n ? (size_t)k : sizeof s_plb - s_plb_n - 1;
}
/* second = the once-a-second flush is due */
static void plb_hand_over(int second)
{
    if (!s_plb_n && !second) return;
    const u64 t0 = ps3_ft_now();
    vk_aio_write(VK_AIO_PL, s_plb, s_plb_n, second);
    s_plb_n = 0;
    s_io_ns += ps3_ft_now() - t0;
}
/* (rsx5) the session's limits summary, last in the play log; then everything queued */
static void vk_pl_atexit(void)
{
    if (s_pl.state == 1 && s_pl.f) {
        char line[3200];
        int k = snprintf(line, sizeof line, "LIMITS\t");
        k += rsx_lim_format(line + k, (int)sizeof line - k - 1, "session (peak/cap, !full ~live evictions)");
        line[k++] = '\n';
        vk_aio_write(VK_AIO_PL, line, (size_t)k, 1);
    }
    vk_aio_stop();
}
static double vk_pl_now(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}
static int vk_pl_cmp(const void* a, const void* b)
{
    const float x = *(const float*)a, y = *(const float*)b;
    return (x > y) - (x < y);
}
u32 rsx_vulkan_backend_guest_draws(void);
void cellGcm_hattr_take(unsigned long long* drain_ns, unsigned long long* sema_ns, unsigned long long* gaveup);
/* (perf, 2026-11-09) What the RSX thread spent the frame on, for the HITCH line
 * of a frame over 50 ms (PS3RECOMP_PLAYLOG_HITCH_MS): taken -- and cleared --
 * at every present, so a line holds its own frame only. Fields (ms unless said):
 *   draws    guest draws presented                 drain  time inside FIFO drains
 *   sema     the walker parked on a semaphore acquire (n = acquires given up)
 *   flush    mid-frame submit-and-waits: count/ms, @ the longest one's source line
 *   fif      waiting for the previous frame on the GPU
 *   tex      new textures + changed ones re-uploaded / evictions, MB, decode+upload ms
 *   hash     full hashes of new textures   mod  texture-pack images read (n/ms)
 *   texc     textures cached               pipe pipelines built (n/ms)
 *   spv      shader translations (n/ms)    alloc vkAllocateMemory calls
 * The rest of the frame is the RSX thread waiting for commands: the guest's
 * PPU/SPU side was behind. */
void ps3_gfs_take(unsigned long long* n, unsigned long long* bytes, unsigned long long* ns, unsigned long long* max_ns);   /* sys_fs.c (dips) */
void rsx_wt_totals(uint64_t* faults, uint64_t* arms);   /* rsx_wtrack.h (st1) */
static void vk_playlog_attr(int write, double ms)
{
    static unsigned long long l_pipes, l_pipe_ns, l_spv_n, l_spv_ns, l_alloc;
    unsigned long long drain = 0, sema = 0, gaveup = 0;
    cellGcm_hattr_take(&drain, &sema, &gaveup);
    const rsx_hattr h = g_rsx_hattr;
    const unsigned long long cached = g_rsx_hattr.tex_cached;
    memset(&g_rsx_hattr, 0, sizeof g_rsx_hattr);
    g_rsx_hattr.tex_cached = cached;
    const unsigned long long pipes = s_sc.pipes - l_pipes, pipe_ns = s_sc.pipe_ns - l_pipe_ns;
    const unsigned long long spv_n = s_sc.misses - l_spv_n, spv_ns = s_sc.spv_ns - l_spv_ns;
    const unsigned long long alloc = s_alloc_n - l_alloc;
    l_pipes = s_sc.pipes; l_pipe_ns = s_sc.pipe_ns; l_spv_n = s_sc.misses; l_spv_ns = s_sc.spv_ns; l_alloc = s_alloc_n;
    /* (stutter) draws that waited for a pipeline (n/ms) and draws skipped while one was built */
    static unsigned long long l_pw_n, l_pw_ns, l_pskip;
    const unsigned long long pw_n = s_pa.wait_n - l_pw_n, pw_ns = s_pa.wait_ns_sum - l_pw_ns, pskip = s_pa.skip_n - l_pskip;
    l_pw_n = s_pa.wait_n; l_pw_ns = s_pa.wait_ns_sum; l_pskip = s_pa.skip_n;
    const unsigned long long fl_n = s_ha.flush_n, fl_ns = s_ha.flush_ns, fif = s_ha.fif_ns;
    const int fl_line = s_ha.flush_line;
    memset(&s_ha, 0, sizeof s_ha);
    /* (rsx5, round 3) the present's own causes, taken every frame */
    const u64 io = s_io_ns, tqw = s_tqw_ns, slow = s_slow.ns;
    const char* slow_what = s_slow.what ? s_slow.what : "-";
    s_io_ns = 0; s_tqw_ns = 0; s_slow.ns = 0; s_slow.what = NULL;
    const unsigned long long acq = s_pt.acq_max, qp = s_pt.qp_max;
    s_pt.acq_max = 0; s_pt.qp_max = 0;
    const unsigned long long aio = vk_aio_take_max();
    unsigned long long gfs_n, gfs_b, gfs_ns, gfs_max;   /* (dips) guest file reads since the last present */
    ps3_gfs_take(&gfs_n, &gfs_b, &gfs_ns, &gfs_max);
    /* (dips) the process's page faults (soft + hard) since the last present, and its private bytes */
    unsigned long long pf = 0, priv_mb = 0;
#ifdef _WIN32
    { static DWORD l_pf; PROCESS_MEMORY_COUNTERS_EX pm; pm.cb = sizeof pm;
      if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm)) {
          pf = l_pf ? (unsigned long long)(pm.PageFaultCount - l_pf) : 0; l_pf = pm.PageFaultCount;
          priv_mb = (unsigned long long)(pm.PrivateUsage >> 20); } }
#endif
    s_plc.rehash += h.rehash_n;             /* (freeze-events) the re-hash timers' count, every frame */
    /* (st1) eg = Edge's input caches: fills since the last line (count / ms on all threads: mprotect + copy);
     * wt = the write tracker: faults / protect calls since the last line (every cache's: textures, vertices, Edge) */
    static unsigned long long l_eg_n, l_eg_ns, l_wt_f, l_wt_a;
    unsigned long long eg_n, eg_ns, wt_f, wt_a;
    rsx_edge_gpu_fill_totals(&eg_n, &eg_ns);
    { uint64_t f_, a_; rsx_wt_totals(&f_, &a_); wt_f = f_; wt_a = a_; }
    { const unsigned long long a = eg_n, b = eg_ns, c = wt_f, d = wt_a;
      eg_n -= l_eg_n; eg_ns -= l_eg_ns; wt_f -= l_wt_f; wt_a -= l_wt_a;
      l_eg_n = a; l_eg_ns = b; l_wt_f = c; l_wt_a = d; }
    if (!write) {   /* (rsx5) a frame that was not slow: its limit events go on the second's LIMIT line */
        char lim0[256];
        if (rsx_lim_take_frame(lim0, sizeof lim0)[0]) s_pl.lim_pending = 1;
        return;
    }
    /* (rsx5) PS3RECOMP_LIMITS: the structures that overflowed or evicted live
     * entries since the last present (lim=name:count,...; empty = none) */
    char lim[256];
    rsx_lim_take_frame(lim, sizeof lim);
    if (lim[0]) s_pl.lim_pending = 1;
    /* (rsx5, round 3) io = the RSX thread's own log writes (the play log's
     * second, the [limits] lines), aio = the log writer's longest write since
     * the last line (the disk's stall, now off the frame), acq/qp = the longest
     * swapchain acquire / present, tqw = the RSX thread waiting for the
     * recording worker, slow = its longest texture create/upload/release or
     * completed-batch free, disp = the display's power state. */
    plb_printf("\tdraws=%u\tdrain=%.1f\tsema=%.1f/%llu\tflush=%llu/%.1f@%d\tfif=%.1f"
               "\ttex=%llu+%llu/%llu,%.1fMB,%.1f\thash=%.1f\tmod=%llu/%.1f\ttexc=%llu"
               "\tpipe=%llu/%.1f\tspv=%llu/%.1f\talloc=%llu\tlim=%s"
               "\tio=%.1f\taio=%.1f\tacq=%.1f\tqp=%.1f\ttqw=%.1f\tslow=%s:%.1f\tdisp=%s\tpwait=%llu/%.1f\tpskip=%llu"
               "\tgfs=%llu/%llu/%.1f/%.1f\trehash=%llu/%llu,%.1fMB,%.1f\tpf=%llu/%lluMB\teg=%llu/%.1f\twt=%llu/%llu",
            rsx_vulkan_backend_guest_draws(), drain / 1e6, sema / 1e6, gaveup,
            fl_n, fl_ns / 1e6, fl_line, fif / 1e6,
            h.tex_new, h.tex_reup, h.tex_evict, h.tex_bytes / 1048576.0, h.tex_ns / 1e6,
            h.hash_ns / 1e6, h.mod_n, h.mod_ns / 1e6, cached,
            pipes, pipe_ns / 1e6, spv_n, spv_ns / 1e6, alloc, lim,
            io / 1e6, aio / 1e6, acq / 1e6, qp / 1e6, tqw / 1e6, slow_what, slow / 1e6, vk_disp_name(),
            pw_n, pw_ns / 1e6, pskip, gfs_n, gfs_b >> 10, gfs_ns / 1e6, gfs_max / 1e6,
            h.rehash_n, h.rehash_full, h.rehash_bytes / 1048576.0, h.rehash_ns / 1e6, pf, priv_mb, eg_n, eg_ns / 1e6, wt_f, wt_a);
    (void)ms;
}
/* (freeze-events) the play log's own cost, measured in the run: the time vk_playlog_frame takes on the presenting
 * thread, plus the re-hash timers it turns on (g_rsx_hattr_on: two clock reads per re-hashed texture, priced once at
 * the open). A [playlog] cost line every 60 s and at exit: us per frame and the share of the mean frame. */
static void vk_playlog_cost_line(const char* when, double now_s)
{
    const u64 f = s_plc.frames - s_plc.last_frames;
    const double span = now_s - (double)s_plc.last_t / 1e9;
    if (!f || span <= 0.0) return;
    const double own = (double)(s_plc.ns - s_plc.last_ns) / 1e3 / (double)f;
    const double tim = (double)(s_plc.rehash - s_plc.last_rehash) * 2.0 * s_plc.clk_ns / 1e3 / (double)f;
    const double frame_us = span * 1e6 / (double)f;
    plb_printf("COST\t%.2f\t%.2f\t%.2f\t%.1f\n", now_s - s_pl.t0, own, tim, frame_us);
    char line[256];
    const int k = snprintf(line, sizeof line, "[playlog] cost (%s): %.2f us/frame in the log + %.2f us/frame of re-hash timers = %.3f%%"
                           " of the mean frame (%.0f us, %llu frames)\n", when, own, tim, 100.0 * (own + tim) / frame_us, frame_us,
                           (unsigned long long)f);
    if (k > 0) vk_aio_write(VK_AIO_ERR, line, (size_t)k, 1);
    s_plc.last_ns = s_plc.ns; s_plc.last_frames = s_plc.frames; s_plc.last_rehash = s_plc.rehash; s_plc.last_t = (u64)(now_s * 1e9);
}
static void vk_playlog_frame_(void);
static void vk_playlog_frame(void)
{
    const u64 t0 = ps3_ft_now();
    vk_playlog_frame_();
    if (s_pl.state != 1) return;
    const u64 t1 = ps3_ft_now();
    s_plc.ns += t1 - t0; s_plc.frames++;
    if (!s_plc.t_first) {                    /* price one clock read (what the re-hash timers pay) */
        s_plc.t_first = t1; s_plc.last_t = t1;
        const u64 a = ps3_ft_now();
        for (int i = 0; i < 1000; i++) (void)ps3_ft_now();
        s_plc.clk_ns = (double)(ps3_ft_now() - a) / 1001.0;
    }
    if ((double)(t1 - s_plc.last_t) >= 60e9) vk_playlog_cost_line("60 s", (double)t1 / 1e9);
}
static void vk_playlog_frame_(void)
{
    if (s_pl.state == 0) {
        const char* path = getenv("PS3RECOMP_PLAYLOG");
        s_pl.state = -1;
        if (path && *path && (s_pl.f = fopen(path, "w")) != NULL) {
            s_pl.state = 1;
            g_rsx_hattr_on = 1;              /* (dips) time the cached-texture re-hash too */
            s_pl.t0 = vk_pl_now();
            const char* hm = getenv("PS3RECOMP_PLAYLOG_HITCH_MS");
            s_pl.hitch_s = (hm && atof(hm) > 0.0) ? atof(hm) / 1000.0 : 0.050;
            const char* dm = getenv("PS3RECOMP_PLAYLOG_DIP_MS");
            s_pl.dip_s = (dm && *dm) ? atof(dm) / 1000.0 : 0.025;
            fprintf(s_pl.f, "#t_s	fps	p50_ms	p99_ms	max_ms	n17	n25	n33	n50	draws_per_frame\n");
            fprintf(s_pl.f, "# t0 %.6f (the clock of t_s: CLOCK_MONOTONIC / QueryPerformanceCounter seconds; st1: perf -k CLOCK_MONOTONIC lines up)\n", s_pl.t0);
            fflush(s_pl.f);
            s_aio.f[VK_AIO_PL] = s_pl.f;     /* (rsx5) the log writer owns the file from here */
            vk_aio_start();
            atexit(vk_pl_atexit);
            ps3_hc_session(path, s_pl.t0);  /* the hitch catcher: hitches.tsv beside it, same clock */
        }
    }
    if (s_pl.state != 1) return;
    const double now = vk_pl_now();
    ps3_hc_frame(now);                       /* the frame clock the hitch catcher's watchdog reads */
    if (s_pl.last == 0.0) { s_pl.last = s_pl.sec_start = now; vk_playlog_attr(0, 0.0); return; }
    const double dt = now - s_pl.last;
    s_pl.last = now;
    const double dip_ema = s_pl.dip_ema;   /* (#171) before this frame */
    s_pl.dip_ema = s_pl.dip_ema * 0.95 + 0.05 * (dt < 0.1 ? dt : 0.1);
    if (s_pl.n < sizeof s_pl.dt / sizeof s_pl.dt[0]) {
        s_pl.dt[s_pl.n++] = (float)(dt * 1000.0);
        /* the draw engine's count is per frame (the last presented one), not a
         * running total: sum it per frame. Differencing it as a total printed
         * garbage (148102288 draws/frame) whenever a frame drew fewer. */
        s_pl.draw_sum += (double)rsx_vulkan_backend_guest_draws();
    }
    /* HITCH <t> <ms>, then what the frame was spent on (vk_playlog_attr: extra
     * tab-separated name=value fields; tools/playlog_report.py reads the first 3) */
    if (dt > s_pl.hitch_s) {
        plb_printf("HITCH	%.2f	%.1f", now - s_pl.t0, dt * 1000.0);
        vk_playlog_attr(1, dt * 1000.0);
        plb_printf("\n");
    } else if (s_pl.dip_s > 0.0 && dt > s_pl.dip_s && dt > dip_ema * 1.4 && now >= s_pl.dip_next && s_pl.dip_n < 3000u) {
        /* (#171) DIP <t> <ms> main=<work>/<slice>: a frame between the dip and the hitch threshold (the small
         * stutters a player feels, which no HITCH line covered; at most 2 a second): the same fields as HITCH,
         * plus the game's own last frame on main (its work and its loader slice, ms; inf2_frame.c). */
        extern double inf2_frame_last_ms(double* slice_ms);
        double sl = 0.0;
        const double wk = inf2_frame_last_ms(&sl);
        s_pl.dip_next = now + 0.5; s_pl.dip_n++;
        plb_printf("DIP	%.2f	%.1f	main=%.1f/%.1f", now - s_pl.t0, dt * 1000.0, wk, sl);
        vk_playlog_attr(1, dt * 1000.0);
        plb_printf("\n");
    } else {
        vk_playlog_attr(0, 0.0);
    }
    if (s_pl.mark) { plb_printf("MARK	%.2f\n", now - s_pl.t0); s_pl.mark = 0; }
#ifdef _WIN32
    if (InterlockedExchange(&s_disp_changed, 0)) plb_printf("DISPLAY\t%.2f\t%s\n", now - s_pl.t0, vk_disp_name());
#endif
    if (now - s_pl.sec_start < 1.0 || !s_pl.n) { plb_hand_over(0); return; }
    if (s_pl.lim_pending) {   /* (rsx5) the counts so far of every structure that hit a wall */
        s_pl.lim_pending = 0;
        plb_printf("LIMIT\t%.2f\t", now - s_pl.t0);
        if (s_plb_n < sizeof s_plb - 3200u) {
            s_plb_n += (size_t)rsx_lim_format(s_plb + s_plb_n, 3150, "events (peak/cap, !full ~live evictions)");
            plb_printf("\n");
        }
    }
    u32 c17 = 0, c25 = 0, c33 = 0, c50 = 0;
    for (u32 i = 0; i < s_pl.n; i++) {
        const float d = s_pl.dt[i];
        c17 += d > 17.5f; c25 += d > 25.0f; c33 += d > 33.4f; c50 += d > 50.0f;
    }
    qsort(s_pl.dt, s_pl.n, sizeof s_pl.dt[0], vk_pl_cmp);
    const double span = now - s_pl.sec_start;
    plb_printf("%.1f	%.1f	%.1f	%.1f	%.1f	%u	%u	%u	%u	%.0f\n",
               now - s_pl.t0, s_pl.n / span, s_pl.dt[s_pl.n / 2], s_pl.dt[(s_pl.n * 99) / 100],
               s_pl.dt[s_pl.n - 1], c17, c25, c33, c50, s_pl.draw_sum / s_pl.n);
    plb_hand_over(1);                        /* (rsx5) the second's flush: the writer does it */
    s_pl.draw_sum = 0.0;
    s_pl.n = 0;
    s_pl.sec_start = now;
}

/* (freeze-events) PS3_SLOWFRAME (include/ps3emu/ps3_slowframe.h): main's slow-frame line goes out through the log
 * writer like every line here -- stderr, and the play log as "SLOW	<t>	<ms>	..." when it is on. */
void rsx_vk_log_lines(const char* err_line, unsigned err_n, const char* pl_line, unsigned pl_n)
{
    if (err_n) vk_aio_write(VK_AIO_ERR, err_line, err_n, 1);
    if (pl_n && s_pl.state == 1) vk_aio_write(VK_AIO_PL, pl_line, pl_n, 0);
}
double rsx_vk_playlog_t0(void) { return s_pl.state == 1 ? s_pl.t0 : 0.0; }
/* a test screenshot in progress: its state (1 asked, 2 armed, 3 copied, 4 encoding), clip frames left << 4,
 * PNG encoders running << 12 */
int rsx_vk_shot_state(void)
{
    const int st = __atomic_load_n(&s_shot.state, __ATOMIC_RELAXED);
    const int cl = s_clip.left > 255 ? 255 : s_clip.left;
    const int en = __atomic_load_n(&s_shot_enc, __ATOMIC_RELAXED);
    return st | (cl << 4) | ((en > 15 ? 15 : en) << 12);
}

/* ---- window events and the mouse (cellPad.c owns the decisions) -----------
 * Esc does not quit and does not open the in-game menu (F2 does): it is the
 * game's START (the pause menu) unless the player's [keyboard] leaves it
 * unbound, and then it only releases the captured mouse
 * (cellPad_host_window_event). The mouse is also free while the F2 menu is
 * open and when the window loses the focus (Alt+Tab).
 * Quit = closing the window or Alt+F4 (SDL turns both into SDL_EVENT_QUIT).
 * PS3_ESC=quit restores Esc = quit; while the last frame is held on screen
 * after the game ended (PS3RECOMP_VK_HOLD) Esc still ends it.
 * The mouse is captured (cursor hidden, kept in the window) only after a
 * click in the window, and only while the window has the focus and no menu
 * is open; the motion itself comes from raw input on cellPad's own thread. */
int  cellPad_host_window_event(int ev);          /* 1 click, 2 Esc; 1 = the window's (not the game's) */
void cellPad_host_window_focus(int focused);
int  cellPad_host_capture_wanted_now(void);      /* 0 none, 1 motion only, 2 hold the cursor */
void cellPad_host_set_mouse_captured(int on);
static int s_cap_state;                          /* what the window applied (0/1/2) */

static int vk_esc_quits(void)
{
    static int q = -1;
    if (q < 0) { const char* e = getenv("PS3_ESC"); q = (e && !strcmp(e, "quit")) ? 1 : 0; }
    return q;
}

#if !defined(_WIN32) && !defined(__APPLE__)
/* ---- the keyboard and mouse on Linux (work/crossplat/REPORT.md, section 3) --
 * Windows reads them on cellPad's own thread (the keys by position at each
 * poll, the mouse through raw input); here they come from this window's SDL
 * events, under the same rules (cellPad.c):
 *   keys    SDL scancode (a USB position) -> the macOS key code cellPad's maps
 *           use (pad_remap.h's prm_sdl_scan_mac, + the window keys it leaves
 *           out), into g_pad_host_keys; only with PS3_KBM on and no menu open,
 *           and all released when the window loses the focus or a menu opens
 *           (the menu takes the key-ups)
 *   mouse   relative motion x16 into g_pad_mouse_dx/dy (1/16 px, as the raw
 *           input's lLastX * 16), buttons (prm_mouse_from_sdl) into
 *           g_pad_mouse_buttons, wheel notches x16 into g_pad_mouse_wheel (+ =
 *           away from the player, whatever the scroll setting); only while the
 *           window holds the mouse (s_cap_state) or PS3_KBM_TEST=1. The click
 *           that captures the mouse is the capture's own, as on Windows.
 *   capture "hold" also turns on SDL's relative mode, so the camera keeps
 *           turning when the hidden cursor would reach the window's edge. */
#define VK_LNX_INPUT 1
#include "../input/pad_remap.h"   /* prm_sdl_scan_mac, prm_mouse_from_sdl */
extern volatile uint32_t g_pad_host_keys[4];
extern volatile int32_t  g_pad_mouse_dx, g_pad_mouse_dy, g_pad_mouse_wheel;
extern volatile uint32_t g_pad_mouse_buttons;
int cellPad_host_overlay_open(void);
int ps3_pad_kbm_on(void);
int ps3_pad_kbm_test(void);

/* Keys cellPad's Windows reader sees that the remap table leaves out (it lists
 * only what the menu lets a player bind): Esc, Alt, F1-F3, F9, F11. */
static const unsigned short vk_lnx_scan_extra[][2] = {
    {41, 0x35}, {226, 0x3A}, {230, 0x3D}, {58, 0x7A}, {59, 0x78}, {60, 0x63}, {66, 0x65}, {68, 0x67},
};
static int vk_lnx_mac_key(int sc)
{
    for (size_t i = 0; i < sizeof prm_sdl_scan_mac / sizeof prm_sdl_scan_mac[0]; i++)
        if (prm_sdl_scan_mac[i][0] == sc) return prm_sdl_scan_mac[i][1];
    for (size_t i = 0; i < sizeof vk_lnx_scan_extra / sizeof vk_lnx_scan_extra[0]; i++)
        if (vk_lnx_scan_extra[i][0] == sc) return vk_lnx_scan_extra[i][1];
    return -1;
}
static void vk_lnx_keys_release(void)
{
    for (int i = 0; i < 4; i++) __atomic_store_n(&g_pad_host_keys[i], 0u, __ATOMIC_RELAXED);
}
static int vk_lnx_mouse_counts(void)
{
    return ps3_pad_kbm_on() && (s_cap_state != 0 || ps3_pad_kbm_test());
}
/* 1 = the event is handled here (the pump's own branches skip it). */
static int vk_lnx_input(const SDL_Event* e)
{
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const int k = vk_lnx_mac_key((int)e->key.scancode);
        if (k >= 0 && k < 128) {
            const uint32_t bit = 1u << (k & 31);
            if (e->type == SDL_EVENT_KEY_UP)
                __atomic_and_fetch(&g_pad_host_keys[k >> 5], ~bit, __ATOMIC_RELAXED);
            /* (a repeat sets nothing: a key held since a menu was open stays the menu's) */
            else if (!e->key.repeat && ps3_pad_kbm_on() && !cellPad_host_overlay_open())
                __atomic_or_fetch(&g_pad_host_keys[k >> 5], bit, __ATOMIC_RELAXED);
        }
        return 0;                            /* Esc and F9 still reach the pump's branches */
    }
    case SDL_EVENT_MOUSE_MOTION:
        /* SDL3's motion is in fractions of a pixel: 1/16 px kept, the rest carried to the next event */
        if (vk_lnx_mouse_counts()) {
            static float cx, cy;
            cx += e->motion.xrel * 16.0f; cy += e->motion.yrel * 16.0f;
            const int32_t dx = (int32_t)cx, dy = (int32_t)cy;
            cx -= (float)dx; cy -= (float)dy;
            if (dx) __atomic_add_fetch(&g_pad_mouse_dx, dx, __ATOMIC_RELAXED);
            if (dy) __atomic_add_fetch(&g_pad_mouse_dy, dy, __ATOMIC_RELAXED);
        }
        return 1;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (!cellPad_host_window_event(1) && vk_lnx_mouse_counts())
            __atomic_or_fetch(&g_pad_mouse_buttons, prm_mouse_from_sdl(e->button.button), __ATOMIC_RELAXED);
        return 1;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        __atomic_and_fetch(&g_pad_mouse_buttons, ~prm_mouse_from_sdl(e->button.button), __ATOMIC_RELAXED);
        return 1;
    case SDL_EVENT_MOUSE_WHEEL:
        /* whole notches, as SDL2 gave them: SDL3's fractions of a notch (smooth wheels) add up first */
        if (vk_lnx_mouse_counts()) {
            static float acc;
            acc += e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e->wheel.y : e->wheel.y;
            const int y = (int)acc;
            acc -= (float)y;
            if (y) __atomic_add_fetch(&g_pad_mouse_wheel, (int32_t)y * 16, __ATOMIC_RELAXED);
        }
        return 1;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        vk_lnx_keys_release();
        return 0;
    default:
        return 0;
    }
}
#endif

static void vk_mouse_capture_sync(void)
{
    if (!s_vk.window) return;
    const int focused = (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    cellPad_host_window_focus(focused);
    const int want = cellPad_host_capture_wanted_now();
    if (want == s_cap_state) return;
    if (want == 2) {
        SDL_SetWindowMouseGrab(s_vk.window, true);   /* SDL re-clips/unclips it on focus changes */
        SDL_HideCursor();
#ifdef VK_LNX_INPUT
        SDL_SetWindowRelativeMouseMode(s_vk.window, true);   /* unbounded motion (XInput2 raw / Wayland relative) */
#endif
    } else if (s_cap_state == 2) {
#ifdef VK_LNX_INPUT
        SDL_SetWindowRelativeMouseMode(s_vk.window, false);
#endif
        SDL_SetWindowMouseGrab(s_vk.window, false);
        SDL_ShowCursor();
        if (focused) {                               /* give the cursor back in the middle */
            int w = 0, h = 0;
            SDL_GetWindowSize(s_vk.window, &w, &h);
            SDL_WarpMouseInWindow(s_vk.window, (float)(w / 2), (float)(h / 2));
        }
    }
    s_cap_state = want;
    cellPad_host_set_mouse_captured(want != 0);
}

/* SDL's queue is taken out under cellPad's lock and the events are handled after it is
 * released. Kept with SDL3 (the port links SDL3 itself now, and SDL3 locks its own joystick
 * list), so the pump, cellPad's controller thread and cellAudio's init still never run SDL at
 * once. The history: sdl2-compat (SteamOS's SDL2) rebuilds its joystick list, which has no lock, for
 * every joystick / gamepad ADDED or REMOVED event a poll converts, and cellPadInit's
 * SDL_InitSubSystem on a game thread queues those while this pump runs (a double free in
 * that list: "malloc(): unaligned tcache chunk detected", 2026-11-18), as does cellPad's
 * controller thread, whose passes call SDL_NumJoysticks and run SDL's device detection
 * (cellPad.c, cellPad_host_sdl_trylock: the lock of SDL's joystick list). A pass that finds
 * the lock held is skipped. Windows: no lock (cellPad's SDL runs on its own thread there, as
 * it did with SDL2). */
#if !defined(_WIN32)
int  cellPad_host_sdl_trylock(void);
void cellPad_host_sdl_unlock(void);
static int  vk_sdl_trylock(void) { return cellPad_host_sdl_trylock(); }
static void vk_sdl_unlock(void)  { cellPad_host_sdl_unlock(); }
#else
static int  vk_sdl_trylock(void) { return 1; }
static void vk_sdl_unlock(void)  { }
#endif

int rsx_vulkan_backend_pump_messages(void)
{
    if (!s_vk.windowed) return 0;
    int quit = 0;
    SDL_Event evq[64];
    int nev = 0, next = 0;
    vk_overlay_poll();                       /* [overlay] the L3+R3 hold, a test's timed menu */
    for (;;) {
        if (next == nev) {                   /* the next batch, if the last one was full */
            if (nev && nev < (int)(sizeof evq / sizeof evq[0])) break;
            nev = next = 0;
            if (!vk_sdl_trylock()) break;    /* cellPad is in SDL: the next pass */
            while (nev < (int)(sizeof evq / sizeof evq[0]) && SDL_PollEvent(&evq[nev])) nev++;
            vk_sdl_unlock();
            if (!nev) break;
        }
        SDL_Event e = evq[next++];
        if (vk_overlay_event(&e)) continue;  /* [overlay] F1/F2/Alt+Enter; all input while the menu is open */
#ifdef VK_LNX_INPUT
        if (vk_lnx_input(&e)) continue;      /* Linux: the keys and the mouse into cellPad's state */
#endif
        if (e.type == SDL_EVENT_QUIT) quit = 1;
        else if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_ESCAPE) {
            if (s_vk_holding || vk_esc_quits()) quit = 1;
            /* Esc is the game's (START by default, read by cellPad); bound to no
             * control it releases the captured mouse. The PC menu is F2 [overlay]. */
            else if (!e.key.repeat) cellPad_host_window_event(2);
        }
        else if (e.type == SDL_EVENT_KEY_DOWN && e.key.key == SDLK_F9 && !e.key.repeat) {
            s_pl.mark = 1;
            /* (minimap) PS3RECOMP_ENG_HUDLOG_KEY=1: this frame's HUD draws too */
            __atomic_store_n(&g_rsx_hudlog_key, 1, __ATOMIC_RELEASE);
        }
        else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) cellPad_host_window_event(1);
    }
#ifdef VK_LNX_INPUT
    if (cellPad_host_overlay_open()) vk_lnx_keys_release();   /* the menu took the key-ups */
#endif
    vk_mouse_capture_sync();
    return quit ? -1 : 0;
}

#include "vk_upscale_live.inc"                      /* [live] RENDER_SCALE / UPSCALE_MODE / UPSCALER in the game */

/* (ft1) PS3_LIVEAB: the frame for the in-run A/B (and its HUD switch); one test of a global while it is off */
void vk_overlay_liveab_hud(void);   /* vk_overlay.cpp */
static __attribute__((noinline)) void vk_liveab_frame(void)
{
    if (__builtin_expect(g_ps3_liveab_on, 0)) {
        vk_overlay_liveab_hud();
        ps3_liveab_present(rsx_vulkan_backend_guest_draws());
    }
}
void rsx_vulkan_backend_present(void)
{
    vk_shot_arm();                   /* (rsx5) a test's screenshot request: its buffer */
    if (s_vk.eng_active) rsx_draw_engine_present();
    else                 vk_cb_present(&s_vk, 0);
    if (s_bt_on) vk_tq_sync();       /* (rsx-par) PS3RECOMP_VK_BT: the engine's present queued work; idle before the below */
    g_vk_frame_serial++;
    vk_raw_report();                 /* (pcr) [pcr-raw] */
    vk_live_tick();                  /* [live] a resolution / upscaler change: rebuilt here, between frames */
    vk_sc_tick();                    /* save the pipeline cache once a burst ends */
    { static u32 nf;                 /* (rsx5) PS3RECOMP_LIMITS: the object table's use (a scan) */
      if (++nf % 120u == 0u) {
          u32 live = 0;
          for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) live += s_eobj[i].kind != VK_ENG_FREE;
          rsx_lim_cap(RSX_LIM_VK_OBJ, VK_ENG_MAX_OBJ - 1u); rsx_lim_use(RSX_LIM_VK_OBJ, live);
          rsx_lim_cap(RSX_LIM_VK_FB, VK_ENG_FB_CACHE); rsx_lim_use(RSX_LIM_VK_FB, s_e2.fb_count);
      } }
    { const u64 t0 = ps3_ft_now();   /* (rsx5) the [limits] print: io= with the writer off */
      rsx_lim_frame();
      s_io_ns += ps3_ft_now() - t0; }
    vk_playlog_frame();
    vk_seq_frame();                  /* (st1) PS3RECOMP_SHOT_SEQ (a call, no branch) */
    vk_fgcap_frame();                /* (fg2) PS3RECOMP_FG_CAP (a call, no branch) */
    ps3_rl_ach_frame();              /* RecompLauncher achievements: a no-op unless it started the game */
    vk_liveab_frame();               /* (ft1) PS3_LIVEAB (a call, no branch here: the function keeps its PGO profile) */
}

u32 rsx_vulkan_backend_debug_color(void) { return s_vk.clear_argb; }

u32 rsx_vulkan_backend_readback_center(void)
{
    if (s_vk.eng_active) return rsx_draw_engine_readback_center();
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_guest_draws(void)
{
    return s_vk.eng_active ? rsx_draw_engine_guest_draws() : s_g.last_draws;
}

#ifndef _WIN32
/* (rsx-par) vk_vb_lock off Windows: recursive, as the Windows CRITICAL_SECTION
 * is (vk_eng_vbuf_release's free takes it again). Here at the end so the lines
 * above keep their numbers: vk_batch_flush() / vk_submit_and_wait() tag each
 * call site with its __LINE__. */
static pthread_once_t  s_vb_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t s_vb_mx;
static void vk_vb_mx_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s_vb_mx, &a);
    pthread_mutexattr_destroy(&a);
}
static void vk_vb_lock(void) { pthread_once(&s_vb_once, vk_vb_mx_init); pthread_mutex_lock(&s_vb_mx); }
static void vk_vb_unlock(void) { pthread_mutex_unlock(&s_vb_mx); }
#endif

#endif /* !_WIN32 || PS3RECOMP_RSX_VULKAN */
