/*
 * (fx3, 2026-12-11) Frame generation's present: AMD FSR 3 frame generation (vk_fg.cpp) shown by the port itself.
 * Included once by rsx_vulkan_backend.c, before the presents. PS3RECOMP_FRAMEGEN=1 (Graphics > Frame generation,
 * settings.ini; read again whenever the menu changes it), default 0: with it off nothing here runs and every present
 * is as before (the library may be loaded; the queue lock below is not taken).
 *
 * Per real frame, when its composite prepared the frame's inputs (vk_upscale.inc vk_fg_inputs):
 *   - the post chain's picture (pf_img: what the window gets, before the port's overlay) is copied at its shown size into
 *     fg_src, and AMD's frame generation makes fg_out, the frame half way between the last picture and this one;
 *   - TWO swapchain images are acquired: the generated frame goes into one, the real frame into the other (the blit as
 *     before), and the port's overlay (menu, FPS HUD) is drawn on BOTH, after generation: it is never interpolated
 *     (vk_overlay_draw builds it once for the real frame; vk_overlay_draw_again records the same UI on the other);
 *   - one submit (the frame's, as before) signals both images' semaphores;
 *   - the two presents are the pacing thread's (s_fgp): it waits for the frame's fence (the GPU done), presents the
 *     generated frame at max(GPU done, last real present + T/2), then the real one T/2 later, T = the real frames'
 *     average interval (an EMA of the frames' submit times; the frame cap paces those). So the game's threads never
 *     wait for a present, and the shown frames come at an even T/2.
 * A frame without a prepare (menus, loading, movies, the first frame, a size change) is shown alone, as before.
 * The pacing thread presents on the game's one queue: from its start every vkQueueSubmit / vkQueuePresentKHR /
 * vkDeviceWaitIdle of the port (backend, post chain, overlay) runs under s_qlk_m (installed only when the library is
 * here; off until frame generation first runs).
 * Measuring: every 10 s (and at the end) a "[fg]" line: real and shown frames per second, the shown frames' intervals
 * (median / p95 / p99 / max), the fence wait; PS3RECOMP_FG_TRACE=<file>: one line per present (time, kind, scheduled).
 * PS3RECOMP_FG_SEQ=gen|real: PS3RECOMP_SHOT_SEQ captures the generated frame (fg_out) or the real one as shown (fg_src)
 * instead of the display image (a picture check). PS3RECOMP_FG_PACE=0: both presents at once (no pacing; a check).
 */
#if defined(__linux__)
#include <pthread.h>

/* ---- the queue lock -------------------------------------------------------------------------------------------- */
static pthread_mutex_t s_qlk_m = PTHREAD_MUTEX_INITIALIZER;
static volatile int s_qlk_on;          /* from the pacing thread's start on */
static int s_qlk_installed;            /* 1 device functions, 2 the present */
static PFN_vkQueueSubmit s_qlk_submit;
static PFN_vkDeviceWaitIdle s_qlk_dwi;
static PFN_vkQueuePresentKHR s_qlk_present;
static PFN_vkQueueWaitIdle s_qlk_qwi;
static VKAPI_ATTR VkResult VKAPI_CALL vk_qlk_submit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f)
{
    if (!s_qlk_on) return s_qlk_submit(q, n, s, f);
    pthread_mutex_lock(&s_qlk_m); const VkResult r = s_qlk_submit(q, n, s, f); pthread_mutex_unlock(&s_qlk_m); return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL vk_qlk_dwi(VkDevice d)
{
    if (!s_qlk_on) return s_qlk_dwi(d);
    pthread_mutex_lock(&s_qlk_m); const VkResult r = s_qlk_dwi(d); pthread_mutex_unlock(&s_qlk_m); return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL vk_qlk_qwi(VkQueue q)
{
    if (!s_qlk_on) return s_qlk_qwi(q);
    pthread_mutex_lock(&s_qlk_m); const VkResult r = s_qlk_qwi(q); pthread_mutex_unlock(&s_qlk_m); return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL vk_qlk_present(VkQueue q, const VkPresentInfoKHR* pi)
{
    if (!s_qlk_on) return s_qlk_present(q, pi);
    pthread_mutex_lock(&s_qlk_m); const VkResult r = s_qlk_present(q, pi); pthread_mutex_unlock(&s_qlk_m); return r;
}
/* after the device functions are loaded, before the recorder saves vkQueueSubmit (vk_load_device_functions) */
static void vk_qlk_install_device(void)
{
    if (!vk_fg_wanted() || (s_qlk_installed & 1)) return;
    s_qlk_submit = pvkQueueSubmit; pvkQueueSubmit = vk_qlk_submit;
    s_qlk_dwi = pvkDeviceWaitIdle; pvkDeviceWaitIdle = vk_qlk_dwi;
    s_qlk_qwi = (PFN_vkQueueWaitIdle)pvkGetDeviceProcAddr(s_vk.device, "vkQueueWaitIdle");
    s_qlk_installed |= 1;
}
static void vk_qlk_install_wsi(void)
{
    if (!vk_fg_wanted() || (s_qlk_installed & 2) || !pvkQueuePresentKHR) return;
    s_qlk_present = pvkQueuePresentKHR; pvkQueuePresentKHR = vk_qlk_present;
    s_qlk_installed |= 2;
}
/* the other modules' loaders (vk_postfx.c through vk_vram_gdpa; the overlay and ImGui through vk_qlk_gipa): the same */
static PFN_vkVoidFunction vk_qlk_proc(const char* name)
{
    if (!name || !(s_qlk_installed & 1)) return NULL;
    if (!strcmp(name, "vkQueueSubmit")) return (PFN_vkVoidFunction)vk_qlk_submit;
    if (!strcmp(name, "vkDeviceWaitIdle")) return (PFN_vkVoidFunction)vk_qlk_dwi;
    if (!strcmp(name, "vkQueueWaitIdle") && s_qlk_qwi) return (PFN_vkVoidFunction)vk_qlk_qwi;
    if (!strcmp(name, "vkQueuePresentKHR") && (s_qlk_installed & 2)) return (PFN_vkVoidFunction)vk_qlk_present;
    return NULL;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_qlk_gipa(VkInstance inst, const char* name)
{
    const PFN_vkVoidFunction f = vk_qlk_proc(name);
    return f ? f : pvkGetInstanceProcAddr(inst, name);
}
static PFN_vkGetInstanceProcAddr vk_qlk_gipa_or(PFN_vkGetInstanceProcAddr d) { return (s_qlk_installed & 1) ? vk_qlk_gipa : d; }

/* ---- (fg2) what goes to the display: a present log, present wait, the presented images ------------------------- *
 * Diagnostics, all off by default (one load and a return in each hook):
 *   PS3RECOMP_FG_PLOG=<file>  one line per vkQueuePresentKHR of the port (frame generation on or off):
 *       "p <present n> <frame n> <kind: 0 generated, 1 real after a generated one, 2 real alone> <swapchain image>
 *        <call start ns> <call end ns> <present id> <VkResult> <scheduled ns> <the frame's submit ns>"   (ns = ps3_ft_now)
 *     and per generated frame "g <frame n> <AMD frame id> <reset asked> <ids not consecutive> <prepares so far>";
 *   PS3RECOMP_FG_PWAIT=1 (with the log; Linux): VK_KHR_present_id + VK_KHR_present_wait, every present gets an id and a
 *     waiter thread waits for each in turn: "w <present id> <done ns> <VkResult>" = when the window system says the image
 *     was shown (two ids done in the same refresh: the first was replaced before scan-out);
 *   PS3RECOMP_FG_CAP=<dir>[,<count>[,<skip>]]  the swapchain images themselves as handed to vkQueuePresentKHR (after the
 *     port's overlay), <count> images (default 120) in present order from the <skip>-th shown frame (default 0) after the
 *     trigger (PS3RECOMP_SHOT_SEQ's rise 1: the first frame of over 2500 guest draws after 120 quiet frames): copied in
 *     the frame's command buffer, kept in memory, written at the end as <dir>/c<n>.ppm + <dir>/images.tsv
 *     ("<n> <frame n> <kind> <swapchain image>"), so no disk writes happen while it captures. */
static struct {
    int on;                            /* -1 unread */
    FILE* f;
    pthread_mutex_t m;
    u64 n;                             /* presents logged */
    int pwait;                         /* PS3RECOMP_FG_PWAIT asked (the extensions are enabled when the device has them) */
    PFN_vkWaitForPresentKHR wait_fn;
    u64 next_id;
    /* the waiter: present ids in order */
    struct { u64 id; VkSwapchainKHR sc; } q[256];
    volatile u32 qw, qr;
    pthread_t th; int th_on;
    pthread_mutex_t qm; pthread_cond_t qcv;
} s_fgpl = { .on = -1, .m = PTHREAD_MUTEX_INITIALIZER, .qm = PTHREAD_MUTEX_INITIALIZER, .qcv = PTHREAD_COND_INITIALIZER };
static u32 s_fgx_frame;                /* the presenting thread's shown-frame number (vk_fg_record_gen counts) */
static int vk_fgpl_on(void)
{
    if (s_fgpl.on < 0) {
        const char* e = getenv("PS3RECOMP_FG_PLOG");
        s_fgpl.on = 0;
        if (e && *e) {
            s_fgpl.f = fopen(e, "w");
            s_fgpl.on = s_fgpl.f != NULL;
            if (!s_fgpl.f) VK_LOG("[fg] PS3RECOMP_FG_PLOG: cannot write %s\n", e);
            const char* w = getenv("PS3RECOMP_FG_PWAIT");
            s_fgpl.pwait = s_fgpl.on && w && *w == '1';
        }
    }
    return s_fgpl.on;
}
/* asked before vkCreateDevice: enable VK_KHR_present_id + present_wait */
static int vk_fgpw_wanted(void) { return vk_fgpl_on() && s_fgpl.pwait; }
static PFN_vkGetRefreshCycleDurationGOOGLE s_fg_gdt_refresh;
static PFN_vkGetPastPresentationTimingGOOGLE s_fg_gdt_past;
static void fgpl_past(VkSwapchainKHR sc);
static void vk_fgpw_set_fn(PFN_vkWaitForPresentKHR fn)
{
    s_fgpl.wait_fn = vk_fgpw_wanted() ? fn : NULL;
    if (vk_fgpl_on()) VK_LOG("[fg] present log on%s\n", s_fgpl.wait_fn ? ", present wait (VK_KHR_present_wait): when each image was shown"
                                                      : s_fgpl.pwait ? ", present wait asked but not available" : "");
}
/* (fg2) VK_GOOGLE_display_timing (enabled where listed, with the FG library): the refresh for the pacing; the past present
 * times for PS3RECOMP_FG_PLOG (only with PS3RECOMP_FG_PWAIT) */
static void vk_fg_gdt_set(PFN_vkGetRefreshCycleDurationGOOGLE rf, PFN_vkGetPastPresentationTimingGOOGLE past)
{
    s_fg_gdt_refresh = rf;
    s_fg_gdt_past = vk_fgpw_wanted() ? past : NULL;
    /* gamescope's WSI layer: its past times polled on the presenting thread after each present, and no present wait (a
     * waiter thread on its swapchain beside the presents ended the game within a minute in fg2's first gamescope runs) */
    if (s_fg_gdt_past) s_fgpl.wait_fn = NULL;
    if (rf) VK_LOG("[fg] VK_GOOGLE_display_timing: the display's refresh from the window system%s\n",
                   s_fg_gdt_past ? "; the present log gets each image's actual present time" : "");
}
static void* fgpw_thread(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "fg_pwait");
    for (;;) {
        pthread_mutex_lock(&s_fgpl.qm);
        while (s_fgpl.qr == s_fgpl.qw) pthread_cond_wait(&s_fgpl.qcv, &s_fgpl.qm);
        const u32 r = s_fgpl.qr;
        const u64 id = s_fgpl.q[r & 255u].id; const VkSwapchainKHR sc = s_fgpl.q[r & 255u].sc;
        pthread_mutex_unlock(&s_fgpl.qm);
        const VkResult res = s_fgpl.wait_fn(s_vk.device, sc, id, 200000000ull);
        const u64 t = ps3_ft_now();
        if (s_fgpl.wait_fn) fprintf(s_fgpl.f, "w\t%llu\t%llu\t%d\n", (unsigned long long)id, (unsigned long long)t, (int)res);
        pthread_mutex_lock(&s_fgpl.qm);
        s_fgpl.qr = r + 1u;
        pthread_cond_broadcast(&s_fgpl.qcv);
        pthread_mutex_unlock(&s_fgpl.qm);
    }
    return NULL;
}
/* before a swapchain goes: the waiter done with its ids (it waits on the swapchain) */
static void vk_fgpw_drain(void)
{
    if (!s_fgpl.th_on) return;
    pthread_mutex_lock(&s_fgpl.qm);
    while (s_fgpl.qr != s_fgpl.qw) pthread_cond_wait(&s_fgpl.qcv, &s_fgpl.qm);
    pthread_mutex_unlock(&s_fgpl.qm);
}
/* a present: its id (0 = none), chained into pi (VK_KHR_present_id; and VK_GOOGLE_display_timing's present id where the
 * window system has it: gamescope's WSI layer then says when each image really went to the display) */
typedef struct { VkPresentIdKHR id; VkPresentTimesInfoGOOGLE ti; VkPresentTimeGOOGLE t; } vk_fgpl_ids;
static void vk_fgpl_pre(VkPresentInfoKHR* pi, vk_fgpl_ids* st, u64* idv)
{
    *idv = 0;
    if (s_fgpl.on <= 0 || (!s_fgpl.wait_fn && !s_fg_gdt_past)) return;
    *idv = ++s_fgpl.next_id;
    if (s_fgpl.wait_fn) {
        st->id.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR; st->id.pNext = pi->pNext; st->id.swapchainCount = 1; st->id.pPresentIds = idv;
        pi->pNext = &st->id;
    }
    if (s_fg_gdt_past) {
        st->t.presentID = (uint32_t)*idv; st->t.desiredPresentTime = 0;
        st->ti.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE; st->ti.pNext = pi->pNext; st->ti.swapchainCount = 1; st->ti.pTimes = &st->t;
        pi->pNext = &st->ti;
    }
}
/* the waiter: VK_GOOGLE_display_timing's past presents ("t <present id> <actual ns> <earliest ns> <margin ns> <desired>") */
static void fgpl_past(VkSwapchainKHR sc)
{
    if (!s_fg_gdt_past) return;
    VkPastPresentationTimingGOOGLE pt[64];
    uint32_t n = 64;
    if (s_fg_gdt_past(s_vk.device, sc, &n, pt) < 0) return;
    static uint32_t last;                     /* (the layer may give the same entries again: each id once) */
    for (uint32_t i = 0; i < n && i < 64u; i++)
        if (pt[i].presentID > last && (last = pt[i].presentID, 1))
        fprintf(s_fgpl.f, "t\t%u\t%llu\t%llu\t%llu\t%llu\n", pt[i].presentID, (unsigned long long)pt[i].actualPresentTime,
                (unsigned long long)pt[i].earliestPresentTime, (unsigned long long)pt[i].presentMargin, (unsigned long long)pt[i].desiredPresentTime);
}
static void vk_fgpl_post(int kind, u32 frame, u32 idx, u64 t0, u64 t1, u64 id, VkResult r, u64 sched, VkSwapchainKHR sc, u64 tsub)
{
    if (s_fgpl.on <= 0) return;
    pthread_mutex_lock(&s_fgpl.m);
    fprintf(s_fgpl.f, "p\t%llu\t%u\t%d\t%u\t%llu\t%llu\t%llu\t%d\t%llu\t%llu\n", (unsigned long long)s_fgpl.n++, frame, kind, idx,
            (unsigned long long)t0, (unsigned long long)t1, (unsigned long long)id, (int)r, (unsigned long long)sched,
            (unsigned long long)tsub);
    pthread_mutex_unlock(&s_fgpl.m);
    if (s_fg_gdt_past) fgpl_past(sc);   /* the presenting thread itself: the swapchain is its own here */
    if (!id || !s_fgpl.wait_fn || (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)) return;
    if (!s_fgpl.th_on) { s_fgpl.th_on = pthread_create(&s_fgpl.th, NULL, fgpw_thread, NULL) == 0; if (!s_fgpl.th_on) return; }
    pthread_mutex_lock(&s_fgpl.qm);
    if (s_fgpl.qw - s_fgpl.qr < 256u) { s_fgpl.q[s_fgpl.qw & 255u].id = id; s_fgpl.q[s_fgpl.qw & 255u].sc = sc; s_fgpl.qw++; }
    pthread_cond_broadcast(&s_fgpl.qcv);
    pthread_mutex_unlock(&s_fgpl.qm);
}

#define FGCAP_SLOTS 12
static struct {
    int on;                            /* -1 unread */
    char dir[400];
    u32 count, skip, quiet, shown;
    volatile int active;               /* the trigger seen (the RSX thread) */
    int bufs;                          /* the slot buffers made */
    u32 w, h, taken, missed;
    struct { vk_buffer buf; VkFence fence; u32 n, frame, kind, idx; volatile int state; } s[FGCAP_SLOTS];
    unsigned char** ram;               /* count copies, as the swapchain holds them */
    u32* meta;                         /* frame, kind, image per copy */
    volatile u32 copied;
    int bgra, written;
} s_fgcap = { .on = -1 };
static int vk_fgcap_wanted(void)
{
    if (s_fgcap.on < 0) {
        const char* e = getenv("PS3RECOMP_FG_CAP");
        s_fgcap.on = 0;
        if (!e || !*e) return 0;
        char tmp[400]; snprintf(tmp, sizeof tmp, "%s", e);
        s_fgcap.count = 120u; s_fgcap.skip = 0u;
        char* c1 = strchr(tmp, ',');
        if (c1) { *c1 = 0; s_fgcap.count = (u32)strtoul(c1 + 1, NULL, 10);
                  char* c2 = strchr(c1 + 1, ','); if (c2) s_fgcap.skip = (u32)strtoul(c2 + 1, NULL, 10); }
        if (!s_fgcap.count || s_fgcap.count > 2000u) s_fgcap.count = 120u;
        snprintf(s_fgcap.dir, sizeof s_fgcap.dir, "%s", tmp);
        s_fgcap.ram = (unsigned char**)calloc(s_fgcap.count, sizeof *s_fgcap.ram);
        s_fgcap.meta = (u32*)calloc((size_t)s_fgcap.count * 3u, sizeof *s_fgcap.meta);
        s_fgcap.on = s_fgcap.ram && s_fgcap.meta;
        VK_LOG("[fgcap] the presented images: %u from shown frame %u after the trigger -> %s\n", s_fgcap.count, s_fgcap.skip, s_fgcap.dir);
    }
    return s_fgcap.on;
}
/* The RSX thread, after each present: the trigger, then the slot buffers (once) */
static __attribute__((noinline)) void vk_fgcap_frame(void)
{
    if (s_fgcap.on == 0) return;
    if (!vk_fgcap_wanted() || s_fgcap.active) return;
    const u32 d = rsx_vulkan_backend_guest_draws();
    if (d > 2500u && s_fgcap.quiet >= 120u) {
        s_fgcap.w = s_vk.sc_extent.width; s_fgcap.h = s_vk.sc_extent.height;
        s_fgcap.bgra = s_shot.sc_bgra;
        int ok = s_shot.can_read_sc;
        for (int k = 0; k < FGCAP_SLOTS && ok; k++)
            ok = vk_seq_host_cached(&s_fgcap.s[k].buf, (VkDeviceSize)s_fgcap.w * s_fgcap.h * 4u) == 0;
        if (!ok) { VK_LOG("[fgcap] no host buffers or the swapchain cannot be read: off\n"); s_fgcap.on = 0; return; }
        VK_LOG("[fgcap] trigger: %u draws after %u quiet frames; swapchain %ux%u\n", d, s_fgcap.quiet, s_fgcap.w, s_fgcap.h);
        __atomic_store_n(&s_fgcap.active, 1, __ATOMIC_RELEASE);
        return;
    }
    if (d > 2500u) s_fgcap.quiet = 0;
    else if (d < 500u) s_fgcap.quiet++;
    else if (s_fgcap.quiet < 120u) s_fgcap.quiet = 0;
}
static void fgcap_copy(VkCommandBuffer cmd, u32 img, u32 kind, VkFence fence)
{
    int k = 0;
    while (k < FGCAP_SLOTS && __atomic_load_n(&s_fgcap.s[k].state, __ATOMIC_ACQUIRE) != 0) k++;
    if (k == FGCAP_SLOTS) { s_fgcap.missed++; s_fgcap.taken++; return; }
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[img], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { s_fgcap.w, s_fgcap.h, 1 } };
    pvkCmdCopyImageToBuffer(cmd, s_vk.sc_images[img], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_fgcap.s[k].buf.buf, 1, &region);
    VkBufferMemoryBarrier hb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_fgcap.s[k].buf.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 1, &hb, 1, &b);
    s_fgcap.s[k].fence = fence; s_fgcap.s[k].n = s_fgcap.taken++; s_fgcap.s[k].frame = s_fgx_frame;
    s_fgcap.s[k].kind = kind; s_fgcap.s[k].idx = img;
    __atomic_store_n(&s_fgcap.s[k].state, 1, __ATOMIC_RELEASE);
}
/* The presenting thread, both pictures done (in PRESENT_SRC): copy them, in the order they will be presented */
static __attribute__((noinline)) void vk_fgcap_record(VkCommandBuffer cmd, u32 idx, int gi, VkFence fence)
{
    if (s_fgcap.on <= 0 || !__atomic_load_n(&s_fgcap.active, __ATOMIC_ACQUIRE)) return;
    if (s_fgcap.shown++ < s_fgcap.skip || s_fgcap.taken >= s_fgcap.count) return;
    if (s_vk.sc_extent.width != s_fgcap.w || s_vk.sc_extent.height != s_fgcap.h) { s_fgcap.missed++; return; }
    if (gi >= 0) fgcap_copy(cmd, (u32)gi, 0u, fence);
    if (s_fgcap.taken < s_fgcap.count) fgcap_copy(cmd, idx, gi >= 0 ? 1u : 2u, fence);
}
static void* fgcap_write(void* arg)
{
    (void)arg;
    char p[480];
    snprintf(p, sizeof p, "%s/images.tsv", s_fgcap.dir);
    FILE* t = fopen(p, "w");
    const size_t px = (size_t)s_fgcap.w * s_fgcap.h;
    unsigned char* rgb = (unsigned char*)malloc(px * 3u);
    u32 nw = 0;
    for (u32 n = 0; n < s_fgcap.count; n++) {
        if (!s_fgcap.ram[n]) continue;
        if (t) fprintf(t, "%u\t%u\t%u\t%u\n", n, s_fgcap.meta[3 * n], s_fgcap.meta[3 * n + 1], s_fgcap.meta[3 * n + 2]);
        if (rgb) {
            const unsigned char* src = s_fgcap.ram[n];
            for (size_t i = 0; i < px; i++) {
                const unsigned char* q = src + i * 4u;
                rgb[3 * i] = s_fgcap.bgra ? q[2] : q[0]; rgb[3 * i + 1] = q[1]; rgb[3 * i + 2] = s_fgcap.bgra ? q[0] : q[2];
            }
            snprintf(p, sizeof p, "%s/c%05u.ppm", s_fgcap.dir, n);
            FILE* f = fopen(p, "wb");
            if (f) { fprintf(f, "P6\n%u %u\n255\n", s_fgcap.w, s_fgcap.h); fwrite(rgb, 1, px * 3u, f); fclose(f); nw++; }
        }
        free(s_fgcap.ram[n]); s_fgcap.ram[n] = NULL;
    }
    if (t) fclose(t);
    free(rgb);
    VK_LOG("[fgcap] done: %u images written to %s (%u missed: no free copy)\n", nw, s_fgcap.dir, s_fgcap.missed);
    return NULL;
}
/* The RSX thread, after waiting for `fence` (vk_shot_fence_done): the copies made under it to memory */
static __attribute__((noinline)) void vk_fgcap_fence_done(VkFence fence)
{
    if (s_fgcap.on <= 0 || !s_fgcap.active) return;
    for (int k = 0; k < FGCAP_SLOTS; k++) {
        if (__atomic_load_n(&s_fgcap.s[k].state, __ATOMIC_ACQUIRE) != 1 || s_fgcap.s[k].fence != fence) continue;
        vk_invalidate(&s_fgcap.s[k].buf);
        const u32 n = s_fgcap.s[k].n;
        if (n < s_fgcap.count) {
            const size_t sz = (size_t)s_fgcap.w * s_fgcap.h * 4u;
            s_fgcap.ram[n] = (unsigned char*)malloc(sz);
            if (s_fgcap.ram[n]) memcpy(s_fgcap.ram[n], s_fgcap.s[k].buf.ptr, sz);
            s_fgcap.meta[3 * n] = s_fgcap.s[k].frame; s_fgcap.meta[3 * n + 1] = s_fgcap.s[k].kind; s_fgcap.meta[3 * n + 2] = s_fgcap.s[k].idx;
        }
        s_fgcap.copied++;
        __atomic_store_n(&s_fgcap.s[k].state, 0, __ATOMIC_RELEASE);
    }
    if (!s_fgcap.written && s_fgcap.taken >= s_fgcap.count && s_fgcap.copied + s_fgcap.missed >= s_fgcap.count) {
        s_fgcap.written = 1;
        pthread_t th;
        if (pthread_create(&th, NULL, fgcap_write, NULL) == 0) pthread_detach(th);
    }
}

/* ---- the option ------------------------------------------------------------------------------------------------ */
static volatile int s_fg_opt_dirty = 1;
static int s_fg_opt;                   /* PS3RECOMP_FRAMEGEN, as the presenting thread last read it */
static volatile int s_fg_on_now;       /* the option on and the library ready (the composite reads it: a frame late) */
static int vk_fg_set_opt(const char* v) { (void)v; s_fg_opt_dirty = 1; return 1; }
/* the swapchain's extra image while frame generation is picked (vk_create_swapchain); read from the variable: the first
 * swapchain is made before the first present reads the option */
static int s_fg_opt_known;             /* the presenting thread has read the option once */
static int s_fg_was_on;                /* frame generation ran in this session: the swapchain keeps its extra images */
static int vk_fg_fifo(void);
static int vk_fg_sc_extra(void)
{
    /* (fg2) with FIFO: two more again. A FIFO image stays busy until the next one is on the screen; the pacing thread's
     * two jobs hold four, the screen one or two: with six images the presenting thread's acquire waited for a refresh and the
     * game's frames came in steps of 11 ms (the Deck preset uncapped: 36 real a second instead of 45). PS3RECOMP_FG_SCX=<n>. */
    static int scx = -2;
    if (scx == -2) { const char* x = getenv("PS3RECOMP_FG_SCX"); scx = x && *x ? atoi(x) : -1; }
    if (s_fg_block) return 0;   /* (hotfix) blocked for this session */
    const int more = scx >= 0 ? scx : vk_fg_fifo() ? 4 : 2;   /* (the backend takes at most 8 images) */
    if (s_fg_opt_known) return (s_fg_opt || s_fg_was_on) && vk_fg_ready() ? more : 0;   /* the option as in effect (the menu, an A/B) */
    const char* e = getenv("PS3RECOMP_FRAMEGEN");
    return (e && *e && *e != '0' && vk_fg_ready()) ? more : 0;
}

/* (fg2) the swapchain's present mode while frame generation is on: FIFO (PS3RECOMP_FG_FIFO, default 1; 0 = the Present mode
 * setting as before). Mailbox shows the newest image at each refresh and drops one that waited: a generated frame presented
 * less than a refresh before its real one was never seen (fx3's cap 60 on the 90 Hz panel: about 1 in 4). FIFO shows each
 * in its own refresh; the pacing thread keeps them at least a refresh apart, so its queue stays empty (no added wait). */
static int vk_fg_fifo_sw(void) { static int sw = -1; if (sw < 0) { const char* e = getenv("PS3RECOMP_FG_FIFO"); sw = !(e && *e == '0'); } return sw; }
static int vk_fg_fifo(void)
{
    if (!vk_fg_fifo_sw() || !vk_fg_ready() || s_fg_block) return 0;
    if (s_fg_opt_known) return s_fg_opt;
    const char* e = getenv("PS3RECOMP_FRAMEGEN");
    return e && *e && *e != '0';
}
/* (fg2) frame generation on, three frame slots: before the next frame is recorded, the frame before this one done on the GPU
 * (as PS3RECOMP_VK_FRAMES=2): the CPU at most one frame ahead. With the GPU the bound (render scale 1.5) the third slot queued
 * a whole frame more in front of the GPU, and frame generation's own half frame came on top (the player's log: the real frame
 * shown 57-62 ms after its submit). PS3RECOMP_FG_FIF2=0: off. */
static void vk_fg_fif2_wait(void)
{
    static int sw = -1;
    if (sw < 0) { const char* e = getenv("PS3RECOMP_FG_FIF2"); sw = !(e && *e == '0'); }
    if (!sw || !s_fg_on_now || s_fif != 3) return;
    const u32 o = vk_fif_next(s_fif_cur);               /* the slot of the frame before the one just presented */
    if (!s_fif_pending[o]) return;
#ifndef VK_TQ_NO_ASYNC_PRESENT
    vk_tq_present_wait(s_tq_pres_sent > 1u ? s_tq_pres_sent - 1u : 0u);   /* its present submitted (its fence means it) */
#endif
    pvkWaitForFences(s_vk.device, 1, &s_fif_fence[o], VK_TRUE, 250000000ull);
}

/* ---- the pacing thread ----------------------------------------------------------------------------------------- */
#define FGP_HIST 1024u
#define VK_FGP_ALONE 0xFFFFFFFFu   /* a job's gen: a frame shown alone */
static struct {
    int started;
    pthread_t th;
    pthread_mutex_t m;
    pthread_cond_t cv;
    int quit;
    /* the jobs: a frame's two presents (a ring; the presenting thread waits only when it is full: at most the frame slots
     * - 1 jobs, so a slot's fence is never reset while this thread may still wait on it) */
    struct { VkFence fence; u32 gen, real; VkSwapchainKHR sc; u64 t_submit; u32 frame; float iv_ms; } q[4];
    u32 head, tail, cap;
    volatile int lost;                 /* a present said OUT_OF_DATE / SUBOPTIMAL: the presenting thread rebuilds */
    double t_ms;                       /* T: the real frames' interval (EMA) */
    u64 last_submit, last_real, last_shown;
    /* stats (the pacing thread's; printed by it) */
    u64 n_gen, n_real, n_solo, win_t0, win_gen, win_real, win_solo;
    float iv[FGP_HIST]; u32 n_iv;      /* shown-frame intervals in the window, ms */
    double fence_ms; u32 n_fence;
    double lat_ms; u32 n_lat;          /* the real frame shown after its submit (ms): frame generation's added wait */
    FILE* trace;
    int pace;
    /* (fg2) the display: its refresh (ns; 0 unknown) and where it came from; frames whose half interval was shorter than
     * a refresh (the generated and the real frame then each get one refresh: the display's limit); the job ring's depth */
    u64 refresh_ns; const char* refresh_src; VkSwapchainKHR refresh_sc;
    u64 n_held, win_held;
    int fixed_pace;                    /* PS3RECOMP_FG_PACE2 (default 1): the frame's own interval and the refresh; 0 = fx3's */
} s_fgp = { .m = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static u64 fgp_now(void) { return ps3_ft_now(); }
static void fgp_sleep_until(u64 t)
{
    for (;;) {
        const u64 n = fgp_now();
        if (n >= t) return;
        const u64 left = t - n;
        if (left > 300000ull) {        /* sleep to ~0.2 ms before, then a short spin */
            struct timespec ts = { 0, 0 };
            const u64 s = left - 200000ull;
            ts.tv_sec = (time_t)(s / 1000000000ull); ts.tv_nsec = (long)(s % 1000000000ull);
            nanosleep(&ts, NULL);
        } else {
            for (int k = 0; k < 64; k++) __builtin_ia32_pause();
        }
    }
}
/* behind: the next frame is queued AND its GPU work is done (it waits for this thread). A next frame merely queued is the
 * normal case at a frame cap (its submit comes T after this one's, while the GPU's latency plus T/2 is longer): cutting the
 * sleep then put the real frame ~5 ms after the generated one and the generated ~17 ms after the real (the first cap-45 runs). */
static int fgp_behind(void)
{
    const u32 h = __atomic_load_n(&s_fgp.head, __ATOMIC_ACQUIRE), t = __atomic_load_n(&s_fgp.tail, __ATOMIC_ACQUIRE);
    if (t - h <= 1u) return 0;
    const VkFence f = s_fgp.q[(h + 1u) % s_fgp.cap].fence;
    return !f || pvkGetFenceStatus(s_vk.device, f) == VK_SUCCESS;
}
static void fgp_sleep_paced(u64 t)
{
    while (fgp_now() < t) {
        if (fgp_behind()) return;          /* catch up */
        const u64 n = fgp_now();
        fgp_sleep_until(t - n > 1000000ull ? n + 1000000ull : t);
    }
}
static double s_fgx_acq_avg_ms(void);   /* (fg2) the presenting thread's acquires (reset by the report) */
static double s_fgx_acq_max_ms(void);
static int fgp_cmp(const void* a, const void* b) { const float x = *(const float*)a, y = *(const float*)b; return x < y ? -1 : x > y; }
static void fgp_report(u64 now, int final)
{
    const double s = (double)(now - s_fgp.win_t0) / 1e9;
    if (s <= 0.0) return;
    float med = 0, p95 = 0, p99 = 0, mx = 0;
    if (s_fgp.n_iv) {
        qsort(s_fgp.iv, s_fgp.n_iv, sizeof s_fgp.iv[0], fgp_cmp);
        const u32 n = s_fgp.n_iv;
        med = s_fgp.iv[n / 2]; p95 = s_fgp.iv[(u32)((n - 1) * 0.95)]; p99 = s_fgp.iv[(u32)((n - 1) * 0.99)]; mx = s_fgp.iv[n - 1];
    }
    const double acq_avg = s_fgx_acq_avg_ms(), acq_max = s_fgx_acq_max_ms();   /* (fg2) in this order: the second resets */
    fprintf(stderr, "[RSX vulkan] [fg] %s%.1f s: real %.1f fps, shown %.1f fps (generated %llu, real %llu, alone %llu); "
            "shown intervals ms median %.2f p95 %.2f p99 %.2f max %.2f; T %.2f ms; GPU done %.2f ms and the real frame "
            "shown %.2f ms after its submit (avg); display %.1f Hz (%s), %llu frames held to it; acquire %.2f ms avg, %.1f max\n",
            final ? "last " : "", s, (double)(s_fgp.win_real + s_fgp.win_solo) / s,
            (double)(s_fgp.win_gen + s_fgp.win_real + s_fgp.win_solo) / s,
            (unsigned long long)s_fgp.win_gen, (unsigned long long)s_fgp.win_real, (unsigned long long)s_fgp.win_solo,
            med, p95, p99, mx, s_fgp.t_ms, s_fgp.n_fence ? s_fgp.fence_ms / s_fgp.n_fence : 0.0,
            s_fgp.n_lat ? s_fgp.lat_ms / s_fgp.n_lat : 0.0,
            s_fgp.refresh_ns ? 1e9 / (double)s_fgp.refresh_ns : 0.0, s_fgp.refresh_src ? s_fgp.refresh_src : "unknown",
            (unsigned long long)s_fgp.win_held, acq_avg, acq_max);
    s_fgp.win_t0 = now; s_fgp.win_gen = s_fgp.win_real = s_fgp.win_solo = 0; s_fgp.n_iv = 0; s_fgp.win_held = 0;
    s_fgp.fence_ms = 0.0; s_fgp.n_fence = 0; s_fgp.lat_ms = 0.0; s_fgp.n_lat = 0;
}
/* a shown frame: kind 0 generated, 1 real (with a generated one), 2 real alone (the presenting thread's) */
static void fgp_note(int kind, u64 t, u64 sched)
{
    if (s_fgp.last_shown && s_fgp.n_iv < FGP_HIST) s_fgp.iv[s_fgp.n_iv++] = (float)((double)(t - s_fgp.last_shown) / 1e6);
    s_fgp.last_shown = t;
    if (kind == 0) { s_fgp.n_gen++; s_fgp.win_gen++; }
    else if (kind == 1) { s_fgp.n_real++; s_fgp.win_real++; }
    else { s_fgp.n_solo++; s_fgp.win_solo++; }
    if (s_fgp.trace) fprintf(s_fgp.trace, "%llu\t%d\t%llu\n", (unsigned long long)t, kind, (unsigned long long)sched);
    if (!s_fgp.win_t0) s_fgp.win_t0 = t;
    else if (t - s_fgp.win_t0 >= 10000000000ull) fgp_report(t, 0);
}
static VkResult fgp_present(VkSwapchainKHR sc, u32 idx, int kind, u32 frame, u64 sched, u64 tsub)
{
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx,
    };
    vk_fgpl_ids pid; u64 idv;
    vk_fgpl_pre(&pi, &pid, &idv);                              /* (fg2) PS3RECOMP_FG_PLOG / _PWAIT */
    const u64 t0 = s_fgpl.on > 0 ? fgp_now() : 0;
    const VkResult r = pvkQueuePresentKHR(s_vk.queue, &pi);   /* the wrapper: under the queue lock */
    if (s_fgpl.on > 0) vk_fgpl_post(kind, frame, idx, t0, fgp_now(), idv, r, sched, sc, tsub);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) s_fgp.lost = 1;
    else if (r != VK_SUCCESS) VK_LOG("[fg] vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
    return r;
}
/* (fg2) the display's refresh for the pacing (the least time between two presents), learnt per swapchain:
 * PS3RECOMP_FG_REFRESH=<Hz>; else VK_GOOGLE_display_timing's refresh cycle where the window system has it (gamescope's WSI
 * layer: Game Mode, the refresh it really runs at); else SDL's mode of the window's display. Returns the refresh in ns, 0
 * when unknown (then no minimum). The game itself is held 0.5 % slower than half of it (vk_fg_cap_period), so a display a
 * little slower than its nominal rate cannot grow a FIFO queue, and a frame that waited for its turn is caught up. */
static u64 fgp_refresh(VkSwapchainKHR sc)
{
    if (sc != s_fgp.refresh_sc) {
        s_fgp.refresh_sc = sc;
        u64 r = 0; const char* src = NULL;
        const char* e = getenv("PS3RECOMP_FG_REFRESH");
        if (e && atof(e) > 1.0) { r = (u64)(1e9 / atof(e)); src = "PS3RECOMP_FG_REFRESH"; }
        if (!r && s_fg_gdt_refresh && sc) {
            VkRefreshCycleDurationGOOGLE rc = { 0 };
            if (s_fg_gdt_refresh(s_vk.device, sc, &rc) == VK_SUCCESS && rc.refreshDuration > 2000000ull && rc.refreshDuration < 100000000ull) {
                r = rc.refreshDuration; src = "the window system's refresh cycle";
            }
        }
        if (!r && s_vk.window) {
            const SDL_DisplayID di = SDL_GetDisplayForWindow(s_vk.window);
            const SDL_DisplayMode* dm = di ? SDL_GetCurrentDisplayMode(di) : NULL;
            if (dm && dm->refresh_rate > 20.0f) { r = (u64)(1e9 / (double)dm->refresh_rate); src = "the display's mode"; }
        }
        s_fgp.refresh_ns = r; s_fgp.refresh_src = src;
        VK_LOG("[fg] the display refreshes at %.2f Hz (%s): frame generation shows at most that many frames a second, so the game "
               "runs at most half of it while frame generation is on\n", r ? 1e9 / (double)r : 0.0, src ? src : "unknown: no limit");
    }
    return s_fgp.refresh_ns;
}
static void* fgp_thread(void* arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "fg_present");
    pthread_mutex_lock(&s_fgp.m);
    for (;;) {
        while (s_fgp.head == s_fgp.tail && !s_fgp.quit) pthread_cond_wait(&s_fgp.cv, &s_fgp.m);
        if (s_fgp.head == s_fgp.tail) break;   /* quit, nothing left */
        const u32 k = s_fgp.head % s_fgp.cap;
        const VkFence fence = s_fgp.q[k].fence; const u32 gi = s_fgp.q[k].gen, ri = s_fgp.q[k].real;
        const VkSwapchainKHR sc = s_fgp.q[k].sc; const u64 ts = s_fgp.q[k].t_submit; const u32 fno = s_fgp.q[k].frame;
        const float ivj = s_fgp.q[k].iv_ms;
        pthread_mutex_unlock(&s_fgp.m);
        if (gi == VK_FGP_ALONE) {          /* a frame shown alone: at once */
            const u64 t = fgp_now();
            fgp_present(sc, ri, 2, fno, t, ts);
            fgp_note(2, t, t);
            s_fgp.last_real = t;
            pthread_mutex_lock(&s_fgp.m);
            __atomic_store_n(&s_fgp.head, s_fgp.head + 1u, __ATOMIC_RELEASE);
            pthread_cond_broadcast(&s_fgp.cv);
            continue;
        }
        /* the GPU done with the frame (both pictures in their images) */
        const u64 tw = fgp_now();
        pvkWaitForFences(s_vk.device, 1, &fence, VK_TRUE, 250000000ull);
        const u64 done = fgp_now();
        s_fgp.fence_ms += (double)(done - (ts < tw ? ts : tw)) / 1e6; s_fgp.n_fence++;   /* from the submit */
        u64 half = (u64)(s_fgp.t_ms * 0.5 * 1e6), rmin = 0;
        if (s_fgp.fixed_pace) {
            /* (fg2) half of THIS frame's own interval (its submit after the last one's: the time the game's picture moved
             * on, at any base rate -- a cap's beat or none), kept within 0.6-1.6 T against one-off spikes; and never under
             * one refresh of the display (less: two presents in one refresh -- the generated frame replaced before
             * scan-out in mailbox, or a growing queue in FIFO): then the game is held to half the refresh rate. */
            double iv = ivj > 0.0f ? (double)ivj : s_fgp.t_ms;
            if (iv < 0.6 * s_fgp.t_ms) iv = 0.6 * s_fgp.t_ms;
            if (iv > 1.6 * s_fgp.t_ms) iv = 1.6 * s_fgp.t_ms;
            half = (u64)(iv * 0.5 * 1e6);
            rmin = fgp_refresh(sc);
            if (rmin && half < rmin) { half = rmin; s_fgp.n_held++; s_fgp.win_held++; }
        }
        u64 tg = done;
        if (s_fgp.fixed_pace) {
            /* (fg2) the generated frame when the GPU is done, but not earlier than half way after the last real one less a
             * little slack (a quarter of the half, at most 3 ms: within one refresh, so not seen). With the slack a phase that
             * came late (an uneven frame) is back within a few frames: fx3's pull of 1 ms a frame left the generated frame
             * ~11 ms after the GPU was done for stretches (fg2's present log at the player's settings), the real one with it. */
            const u64 slack = half / 4u < 3000000ull ? half / 4u : 3000000ull;
            if (s_fgp.pace && s_fgp.last_real && s_fgp.last_real + half - slack > tg && s_fgp.last_real + half - tg < 2u * half)
                tg = s_fgp.last_real + half - slack;
        } else if (s_fgp.pace && s_fgp.last_real && s_fgp.last_real + half > tg && s_fgp.last_real + half - tg < 2u * half) {
            /* the generated frame half way after the last real one -- but that phase, once late, stayed late (each frame
             * kept the last one's): ~10 ms after the GPU was done at a 45 cap. It moves back towards "GPU done + 2 ms" by at
             * most 1 ms a frame (2 ms: room for the GPU's own jitter), so the pacing stays even and the wait goes. */
            tg = s_fgp.last_real + half;
            const u64 want = done + 2000000ull;
            if (tg > want) tg -= (tg - want > 1000000ull ? 1000000ull : tg - want);
        }
        /* (fg2) the least spacing with 2 % to spare: a FIFO present a little early just waits for its refresh, while each
         * wake-up's own lateness (~0.1-0.3 ms) added to an exact refresh kept a phase that came late from catching up when
         * the game was held near half the refresh (a cap of 30 on a 60 Hz screen: the real frame 56 ms after its submit) */
        const u64 rmin_s = rmin - rmin / 50u;
        if (s_fgp.pace) fgp_sleep_paced(tg);
        if (rmin && s_fgp.last_real) fgp_sleep_until(s_fgp.last_real + rmin_s);   /* (fg2) never two presents in one refresh */
        const u64 t1 = fgp_now();
        fgp_present(sc, gi, 0, fno, tg, ts);
        fgp_note(0, t1, tg);
        /* (fg2) the real frame half an interval after the generated one's PLANNED time (not its wake-up: the lateness of
         * every wake-up then adds up), unless that was more than 2 ms ago */
        const u64 base = s_fgp.fixed_pace && tg <= t1 && t1 - tg < 2000000ull ? tg : t1;
        const u64 tr = base + half;
        if (s_fgp.pace) fgp_sleep_paced(tr);
        if (rmin) fgp_sleep_until(t1 + rmin_s);
        const u64 t2 = fgp_now();
        fgp_present(sc, ri, 1, fno, tr, ts);
        fgp_note(1, t2, tr);
        s_fgp.lat_ms += (double)(t2 - ts) / 1e6; s_fgp.n_lat++;
        s_fgp.last_real = s_fgp.fixed_pace && tr <= t2 && t2 - tr < 2000000ull ? tr : t2;   /* (fg2) the planned time likewise */
        pthread_mutex_lock(&s_fgp.m);
        __atomic_store_n(&s_fgp.head, s_fgp.head + 1u, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&s_fgp.cv);
    }
    pthread_mutex_unlock(&s_fgp.m);
    return NULL;
}
static int fgp_start(void)
{
    if (s_fgp.started) return 1;
    if ((s_qlk_installed & 3) != 3) { VK_LOG("[fg] the queue lock is not installed: frame generation off\n"); return 0; }
    s_qlk_on = 1;                      /* this thread is the only one on the queue now (the port's own rule) */
    { const char* e = getenv("PS3RECOMP_FG_PACE"); s_fgp.pace = !(e && *e == '0'); }
    { const char* e = getenv("PS3RECOMP_FG_PACE2"); s_fgp.fixed_pace = !(e && *e == '0'); }   /* (fg2) */
    { const char* e = getenv("PS3RECOMP_FG_TRACE"); if (e && *e) s_fgp.trace = fopen(e, "w"); }
    s_fgp.t_ms = 1000.0 / 60.0;
    s_fgp.head = s_fgp.tail = 0;
    { const u32 ns = vk_fif_nslots(); s_fgp.cap = ns > 2u ? ns - 1u : 1u; if (s_fgp.cap > 4u) s_fgp.cap = 4u; }
    if (pthread_create(&s_fgp.th, NULL, fgp_thread, NULL) != 0) { VK_LOG("[fg] no pacing thread: frame generation off\n"); return 0; }
    s_fgp.started = 1;
    VK_LOG("[fg] pacing thread started (%s)%s\n", s_fgp.pace ? "the generated frame half way between the real ones" : "PS3RECOMP_FG_PACE=0: no pacing",
           s_fgp.trace ? ", PS3RECOMP_FG_TRACE on" : "");
    return 1;
}
/* (fx3) one presenting thread: once the pacing thread runs, the frames shown alone (frame generation off, or a frame
 * without a generated one) are its jobs too, presented at once (no wait for the GPU, no pacing). Presents made by the
 * presenting thread again after the pacing thread's left every later acquire timing out (mesa's X11 swapchain, fx3's
 * in-run A/B: ~10 fps, 100 ms a frame, until the swapchain was made again). */
static int vk_fgp_running(void) { return s_fgp.started; }
/* every job given to the pacing thread done (its presents made): before a present of the presenting thread, a
 * swapchain change, the option going off, the end */
static void vk_fgp_flush(void)
{
    if (!s_fgp.started) return;
    pthread_mutex_lock(&s_fgp.m);
    while (s_fgp.head != s_fgp.tail) pthread_cond_wait(&s_fgp.cv, &s_fgp.m);
    pthread_mutex_unlock(&s_fgp.m);
}
static void vk_fgp_queue(VkFence fence, u32 gen, u32 real)
{
    const u64 now = fgp_now();
    float ivf = 0.0f;                                 /* (fg2) this frame's own interval */
    if (gen == VK_FGP_ALONE) s_fgp.last_submit = 0;   /* (no interval for T across frames shown alone) */
    else if (s_fgp.last_submit) {
        double iv = (double)(now - s_fgp.last_submit) / 1e6;
        if (iv > 4.0 && iv < 100.0) { s_fgp.t_ms += (iv - s_fgp.t_ms) * 0.1; ivf = (float)iv; }
        if (s_fgp.t_ms > 50.0) s_fgp.t_ms = 50.0;
    }
    if (gen != VK_FGP_ALONE) s_fgp.last_submit = now;
    pthread_mutex_lock(&s_fgp.m);
    while (s_fgp.tail - s_fgp.head >= s_fgp.cap) pthread_cond_wait(&s_fgp.cv, &s_fgp.m);   /* full: the display's pace */
    const u32 k = s_fgp.tail % s_fgp.cap;
    s_fgp.q[k].fence = fence; s_fgp.q[k].gen = gen; s_fgp.q[k].real = real; s_fgp.q[k].sc = s_vk.swapchain; s_fgp.q[k].t_submit = now;
    s_fgp.q[k].frame = s_fgx_frame; s_fgp.q[k].iv_ms = ivf;
    __atomic_store_n(&s_fgp.tail, s_fgp.tail + 1u, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&s_fgp.cv);
    pthread_mutex_unlock(&s_fgp.m);
}
void vk_fg_device_idle(void)
{
    vk_fgp_flush();
    if (s_vk.device) pvkDeviceWaitIdle(s_vk.device);   /* (the queue lock's wrapper) */
}
void vk_fg_counts(unsigned long long* gen, unsigned long long* real, unsigned long long* alone)
{
    if (gen) *gen = s_fgp.n_gen;
    if (real) *real = s_fgp.n_real;
    if (alone) *alone = s_fgp.n_solo;
}
static void vk_fgp_stop(void)
{
    if (!s_fgp.started) return;
    vk_fgp_flush();
    pthread_mutex_lock(&s_fgp.m);
    s_fgp.quit = 1;
    pthread_cond_broadcast(&s_fgp.cv);
    pthread_mutex_unlock(&s_fgp.m);
    pthread_join(s_fgp.th, NULL);
    fgp_report(fgp_now(), 1);
    VK_LOG("[fg] pacing thread stopped: %llu generated, %llu real with them, %llu real alone\n",
           (unsigned long long)s_fgp.n_gen, (unsigned long long)s_fgp.n_real, (unsigned long long)s_fgp.n_solo);
    if (s_fgp.trace) { fclose(s_fgp.trace); s_fgp.trace = NULL; }
    s_fgp.started = 0; s_fgp.quit = 0;
}

/* ---- the frame's part ------------------------------------------------------------------------------------------ */
static struct {
    vk_image src, out;                 /* the picture as shown / the generated frame, RGBA8 at the shown size */
    /* (fg2) the game's HUD out of interpolation: hl0 = the display picture at the composite, before the HUD's draws (its
     * format and size); hl = it through the same post chain and scaling as src (shown size, RGBA8); save = the HUD picture
     * while the post chain runs on hl0 (no upscaler split) */
    vk_image hl0, hl, save;
    VkFormat hl0_fmt; int hl0_ok, hl_ready; u32 n_hl;
    u64 acq_ns, acq_max_ns; u32 n_acq;  /* (fg2) the presenting thread's swapchain acquires while frame generation is on */
    VkSemaphore acq[VK_FIF_MAX];       /* the generated frame's swapchain image, per frame slot */
    int seq;                           /* PS3RECOMP_FG_SEQ: 1 gen, 2 real (-1 unread) */
    u32 n_frames, n_gen, n_noacq;
} s_fgx = { .seq = -1 };

/* At the start of a present (the presenting thread): the option read again when the menu changed it; the pacing
 * thread's last job done (this present's own come after it); a swapchain a pacing present found out of date rebuilt. */
static void vk_fg_present_begin(void)
{
    static int lab_last = -1;               /* PS3_LIVEAB=PS3RECOMP_FRAMEGEN=0|1 (a bench's in-run A/B): its value wins */
    const int lab = g_ps3_lab[PS3_LAB_FRAMEGEN];
    if (lab != lab_last) { lab_last = lab; s_fg_opt_dirty = 1; }
    if (s_fg_opt_dirty) {
        s_fg_opt_dirty = 0;
        const char* e = getenv("PS3RECOMP_FRAMEGEN");
        const int on = lab >= 0 ? lab != 0 : (e && *e && *e != '0');
        s_fg_opt_known = 1;
        if (on != s_fg_opt) {
            s_fg_opt = on;
            if (on && !vk_fg_ready())
                VK_LOG("[fg] Frame generation picked, but not available: %s\n", vk_fg_why() ? vk_fg_why() : "?");
            else
                VK_LOG("[fg] Frame generation %s (PS3RECOMP_FRAMEGEN)\n", on ? "on: AMD FSR 3 (frame interpolation + optical flow)" : "off");
            if (!on) vk_fg_release();   /* after this frame's submit (its prepare may be in it), the GPU idle first */
            /* the swapchain again with two more images, the first time it goes on; going off it keeps them (a swapchain
             * made again right after the pacing thread's presents left every acquire of the next ~20 s timing out: the
             * first toggle off of fx3's in-run A/B) */
            if (on && vk_fg_ready() && !s_fg_was_on) s_present_dirty = 1;
            else if (vk_fg_ready() && vk_fg_fifo_sw()) s_present_dirty = 1;   /* (fg2) FIFO on / the Present mode setting back */
            if (on && vk_fg_ready()) s_fg_was_on = 1;
        }
    }
    s_fg_on_now = s_fg_opt && vk_fg_ready() && !s_fg_block;
    if (s_fgp.lost) { s_fgp.lost = 0; if (s_vk.swapchain) vk_swapchain_lost(); }   /* (it waits for the pacing thread) */
}
static int fgx_image(vk_image* im, u32 w, u32 h, VkImageUsageFlags usage)
{
    if (im->img && (im->w != w || im->h != h)) { vk_fgp_flush(); pvkDeviceWaitIdle(s_vk.device); vk_destroy_image_now(im); memset(im, 0, sizeof *im); }
    if (im->img) return 0;
    if (vk_create_image(im, VK_FORMAT_R8G8B8A8_UNORM, w, h, usage, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(im, 0, sizeof *im); return -1; }
    return 1;   /* new: UNDEFINED */
}
/* (fg2) PS3RECOMP_FG_HOLD (default 1): frame generation on, the frame cap at least 2 refreshes (+0.5 %) -- the display can
 * show no more than one picture a refresh and each game frame brings two. Without it the game ran ahead of the display and its
 * frames waited in the swapchain's queue (FIFO): the Deck preset uncapped 44 real a second, but the real frame on the screen
 * 57 ms after its submit. 0 = no hold (the pacing thread's minimum spacing alone). Said once in the log when it holds. */
static double vk_fg_cap_period(double cap_s)
{
    static int sw = -1, said;
    if (sw < 0) { const char* e = getenv("PS3RECOMP_FG_HOLD"); sw = !(e && *e == '0'); }
    if (!sw || !s_fg_on_now || !s_fgp.started || !s_fgp.fixed_pace || !s_fgp.refresh_ns) return 0.0;
    /* A little slower than the pacing thread's least spacing (one refresh), so a frame that waited for its turn at the
     * display does not keep every later one waiting the same (equal rates kept a 22 ms queue): 2 % over two refreshes when
     * the player's cap is above it or there is none (a queue drains in about a second: the Deck preset uncapped 41 ms from
     * submit to the present, 46 with 0.5 %); 0.5 % when the cap is about half the refresh already (30 at 60 Hz, 45 at
     * 90 Hz: 29.85 / 44.7 a second, one repeated refresh every few seconds instead of every 1.7). */
    const double two = 2.0 * (double)s_fgp.refresh_ns / 1e9;
    const double p = cap_s > 0.0 && cap_s >= two / 1.02 ? two * 1.005 : two * 1.02;
    if (!said) { said = 1; VK_LOG("[fg] frame generation holds the game to at most %.1f frames a second (half the display's %.1f Hz: two shown frames "
                                  "each); a lower frame cap stays as it is (PS3RECOMP_FG_HOLD)\n", 1.0 / p, 1e9 / (double)s_fgp.refresh_ns); }
    return p;
}
/* (fg2) the presenting thread's acquires while frame generation is on (a FIFO swapchain short of free images waits here) */
static double s_fgx_acq_avg_ms(void) { return s_fgx.n_acq ? (double)s_fgx.acq_ns / s_fgx.n_acq / 1e6 : 0.0; }
static double s_fgx_acq_max_ms(void)
{
    const double m = (double)s_fgx.acq_max_ns / 1e6;
    s_fgx.acq_ns = 0; s_fgx.acq_max_ns = 0; s_fgx.n_acq = 0;   /* a window's worth (the report reads max last) */
    return m;
}
static void vk_fgx_acq_note(u64 ns)
{
    if (!s_fg_on_now) return;
    s_fgx.acq_ns += ns; s_fgx.n_acq++;
    if (ns > s_fgx.acq_max_ns) s_fgx.acq_max_ns = ns;
}
/* (fg2) PS3RECOMP_FG_HUDLESS (default 1): AMD's frame generation gets the picture WITHOUT the game's HUD as its HUD-less input
 * (ffxConfigureDescFrameGeneration::HUDLessColor): its optical flow and interpolation run on the HUD-less pictures and its last
 * pass puts back, wherever the HUD-less and the shown picture differ, the shown picture's pixels -- the HUD (minimap, meters,
 * text) of the real frame that follows, never warped. Chosen over drawing the HUD again on the generated frame: the game's
 * HUD is a run of guest draws into the display buffer during the frame; replaying them on another image is not possible
 * here, while AMD's input needs only the picture before them. 0 = the HUD interpolated with the scene (fx3).
 *   The HUD-less picture is the display buffer right after the title's composite (vk_upscale.inc: with the upscaler split,
 *   after the upscaler and the post chain, at the HUD's size; without it, the composite's target before the next draw) --
 *   the game draws its HUD after that composite (PS3_ASPECT_HUD_AFTER). At the present it goes through the same post chain
 *   (without the split: the chain run on it in the display image's place, the HUD picture saved and put back) and the same
 *   scaling as the shown picture, so the two differ only where the HUD is. */
static int vk_fg_hudless_on(void) { static int sw = -1; if (sw < 0) { const char* e = getenv("PS3RECOMP_FG_HUDLESS"); sw = !(e && *e == '0'); } return sw; }
static void fgx_full_barrier(VkCommandBuffer cmd)
{
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
static int fgx_image_fmt(vk_image* im, VkFormat fmt, u32 w, u32 h, VkImageUsageFlags usage)
{
    if (im->img && (im->w != w || im->h != h || im->fmt != fmt)) { vk_fgp_flush(); pvkDeviceWaitIdle(s_vk.device); vk_destroy_image_now(im); memset(im, 0, sizeof *im); }
    if (im->img) return 0;
    if (vk_create_image(im, fmt, w, h, usage, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(im, 0, sizeof *im); return -1; }
    return 1;   /* new: UNDEFINED (fgx_to_general) */
}
static void fgx_copy(VkCommandBuffer cmd, VkImage a, VkImage b, u32 w, u32 h)
{
    VkImageCopy c;
    memset(&c, 0, sizeof c);
    c.srcSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; c.dstSubresource = c.srcSubresource;
    c.extent.width = w; c.extent.height = h; c.extent.depth = 1;
    pvkCmdCopyImage(cmd, a, VK_IMAGE_LAYOUT_GENERAL, b, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}
/* a 1:1 blit (nearest: the same pixels, the format converted when the two differ, e.g. RGBA8 / BGRA8) */
static void fgx_blit11(VkCommandBuffer cmd, VkImage a, VkImage b, u32 w, u32 h)
{
    VkImageBlit bl = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffsets = { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffsets = { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
    };
    pvkCmdBlitImage(cmd, a, VK_IMAGE_LAYOUT_GENERAL, b, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
}
static void fgx_to_general(VkCommandBuffer cmd, VkImage img)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
/* At the composite (the recording thread, into the frame's command buffer): the display picture before the game's HUD */
static void vk_fg_hudless_snap(VkCommandBuffer cmd, VkImage img, VkFormat fmt, u32 w, u32 h)
{
    if (!s_fg_on_now || !vk_fg_hudless_on() || !img || !w || !h) return;
    const int n = fgx_image_fmt(&s_fgx.hl0, fmt, w, h, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    if (n < 0) return;
    if (n > 0) fgx_to_general(cmd, s_fgx.hl0.img);
    fgx_full_barrier(cmd);
    fgx_copy(cmd, img, s_fgx.hl0.img, w, h);
    fgx_full_barrier(cmd);
    s_fgx.hl0_fmt = fmt; s_fgx.hl0_ok = 1;
}
/* At the present, before the post chain: hl = the HUD-less picture through the same post chain and scaling as the shown one
 * (fit size, RGBA8). The upscaler split: the chain ran at the composite (hl0 has it), only the scaling here. No split: the
 * chain on hl0 in the display image's place (the same descriptors), its output scaled into hl, the HUD picture put back. */
static void vk_fg_hudless_pre(VkCommandBuffer cmd, VkImage cimg, VkImageView cview, u32 cw, u32 ch, u32 fw, u32 fh)
{
    s_fgx.hl_ready = 0;
    const int have = s_fgx.hl0_ok;
    s_fgx.hl0_ok = 0;
    if (!have || !s_fg_on_now || !vk_fg_hudless_on() || !fw || !fh) return;
    if (s_fgx.hl0.w != cw || s_fgx.hl0.h != ch) return;   /* (the display image is the composite's picture 1:1) */
    const int n = fgx_image_fmt(&s_fgx.hl, VK_FORMAT_R8G8B8A8_UNORM, fw, fh,
                                VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    if (n < 0) return;
    if (n > 0) fgx_to_general(cmd, s_fgx.hl.img);
    VkImage from = s_fgx.hl0.img; u32 from_w = cw, from_h = ch;
    int swapped = 0;
    if (!vk_postfx_split()) {
        const int ns = fgx_image_fmt(&s_fgx.save, VK_FORMAT_R8G8B8A8_UNORM, cw, ch,
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        if (ns < 0) return;
        if (ns > 0) fgx_to_general(cmd, s_fgx.save.img);
        fgx_full_barrier(cmd);
        fgx_blit11(cmd, cimg, s_fgx.save.img, cw, ch);         /* the HUD picture aside */
        fgx_full_barrier(cmd);
        fgx_blit11(cmd, s_fgx.hl0.img, cimg, cw, ch);          /* the HUD-less one in its place */
        fgx_full_barrier(cmd);
        swapped = 1;
        VkImage po = VK_NULL_HANDLE; uint32_t pw = 0, ph = 0;
        if (vk_postfx_apply(cmd, cimg, cview, cw, ch, fw, fh, &po, &pw, &ph) && po) { from = po; from_w = pw; from_h = ph; }
        else from = cimg;
        fgx_full_barrier(cmd);
    }
    VkImageBlit bl = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)from_w, (int32_t)from_h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { 0, 0, 0 }, { (int32_t)fw, (int32_t)fh, 1 } },
    };
    pvkCmdBlitImage(cmd, from, VK_IMAGE_LAYOUT_GENERAL, s_fgx.hl.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    fgx_full_barrier(cmd);
    if (swapped) { fgx_blit11(cmd, s_fgx.save.img, cimg, cw, ch); fgx_full_barrier(cmd); }   /* the HUD picture back */
    s_fgx.hl_ready = 1; s_fgx.n_hl++;
}
/* After the post chain: the generated frame into a second swapchain image (left in TRANSFER_DST; its overlay and the
 * PRESENT_SRC transition by vk_fg_finish_gen). Returns its index, or -1: this frame is shown alone. */
static int vk_fg_record_gen(VkCommandBuffer cmd, VkImage pf_img, u32 pf_w, u32 pf_h, VkOffset3D fit0, VkOffset3D fit1,
                            int fit, VkSemaphore* acq_out)
{
    s_fgx_frame++;                          /* (fg2) the shown frames (the present log, the capture) */
    if (!s_fg_on_now) return -1;
    s_fgx.n_frames++;
    const u32 w = (u32)(fit1.x - fit0.x), h = (u32)(fit1.y - fit0.y);
    if (!w || !h) return -1;
    const int n1 = fgx_image(&s_fgx.src, w, h, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    const int n2 = fgx_image(&s_fgx.out, w, h, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
    if (n1 < 0 || n2 < 0) { VK_LOG("[fg] no images for frame generation: off\n"); s_fg_opt = 0; s_fg_on_now = 0; return -1; }
    VkImageMemoryBarrier b[2];
    memset(b, 0, sizeof b);
    for (int k = 0; k < 2; k++) {
        b[k].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b[k].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        b[k].dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
        b[k].srcQueueFamilyIndex = b[k].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[k].subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        b[k].oldLayout = VK_IMAGE_LAYOUT_GENERAL; b[k].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
    b[0].image = s_fgx.src.img; b[1].image = s_fgx.out.img;
    if (n1 > 0) b[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (n2 > 0) b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, b);
    /* the picture at its shown size: the same blit (linear) the window gets */
    VkImageBlit bl = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)pf_w, (int32_t)pf_h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
    };
    pvkCmdBlitImage(cmd, pf_img, VK_IMAGE_LAYOUT_GENERAL, s_fgx.src.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
    b[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL; b[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b[0]);
    const vk_dlss_image ci = { s_fgx.src.img, s_fgx.src.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, w, h };
    const vk_dlss_image oi = { s_fgx.out.img, s_fgx.out.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, w, h };
#ifdef CP1_GPU_DIAG
    if (s_gp.detail) vk_gprof_stamp(GP_POST, pf_w, pf_h);
#endif
    vk_gprof_stamp(GP_BGAP, w, h);
    const vk_dlss_image hli = { s_fgx.hl.img, s_fgx.hl.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, w, h };
    const int use_hl = s_fgx.hl_ready && s_fgx.hl.img && s_fgx.hl.w == w && s_fgx.hl.h == h;   /* (fg2) the HUD-less picture */
    s_fgx.hl_ready = 0;
    const int got = vk_fg_generate(cmd, &ci, use_hl ? &hli : NULL, &oi);
    vk_gprof_stamp(GP_BPASS, 10020u, h);   /* "bpass 10020x<h>": frame generation's GPU time (the GPU profiler) */
    if (s_fgpl.on > 0) {                    /* (fg2) the present log: AMD's frame id, the reset, consecutive ids */
        unsigned long long fid = 0; int rs = 0, dj = 0; unsigned np = 0;
        vk_fg_last(&fid, &rs, &dj, &np);
        pthread_mutex_lock(&s_fgpl.m);
        fprintf(s_fgpl.f, "g\t%u\t%llu\t%d\t%d\t%u\t%d\n", s_fgx_frame, fid, rs, dj, np, got);
        pthread_mutex_unlock(&s_fgpl.m);
    }
    if (!got) return -1;
    if (!s_fgp.started && !fgp_start()) { s_fg_opt = 0; s_fg_on_now = 0; return -1; }   /* the pacing thread, at first use */
    /* the second swapchain image */
    const u32 slot = vk_fif_slot_of(cmd) % VK_FIF_MAX;
    if (!s_fgx.acq[slot]) {
        VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_fgx.acq[slot]) != VK_SUCCESS) { s_fgx.acq[slot] = VK_NULL_HANDLE; return -1; }
    }
    u32 gi = 0;
    const u64 tacq = ps3_ft_now();
    const VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, vk_acquire_timeout(), s_fgx.acq[slot], VK_NULL_HANDLE, &gi);
    vk_fgx_acq_note(ps3_ft_now() - tacq);   /* (fg2) */
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        if (s_fgx.n_noacq++ < 8u) VK_LOG("[fg] no second swapchain image (VkResult %d): this frame shown alone\n", (int)r);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) s_fgp.lost = 1;
        return -1;
    }
    b[1].oldLayout = VK_IMAGE_LAYOUT_GENERAL; b[1].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkImageMemoryBarrier sb = b[1];
    sb.image = s_vk.sc_images[gi]; sb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    sb.srcAccessMask = 0; sb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    VkImageMemoryBarrier two[2] = { b[1], sb };
    pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 2, two);
    if (fit) vk_wide_window_black(cmd, s_vk.sc_images[gi]);   /* [wide] the bars */
    VkImageBlit g = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { fit0, fit1 },
    };
    pvkCmdBlitImage(cmd, s_fgx.out.img, VK_IMAGE_LAYOUT_GENERAL, s_vk.sc_images[gi], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &g, VK_FILTER_NEAREST);
    *acq_out = s_fgx.acq[slot];
    s_fgx.n_gen++;
    return (int)gi;
}
/* After the real frame's overlay: the same overlay on the generated frame (or only its PRESENT_SRC transition) */
static void vk_fg_finish_gen(VkCommandBuffer cmd, int gi, int overlay_drawn)
{
    if (gi < 0) return;
    const int ov = overlay_drawn &&
        vk_overlay_draw_again(cmd, (u32)gi, s_vk.sc_images[gi], s_vk.sc_extent, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (!ov) {
        VkImageMemoryBarrier b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = 0,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = s_vk.sc_images[gi], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    }
}
/* PS3RECOMP_FG_SEQ=gen | real | both: PS3RECOMP_SHOT_SEQ captures frame generation's pictures at their shown size instead
 * of the display image: the generated frame (fg_out), the real one as shown (fg_src), or both from the same run (the
 * generated frame first: sequence frames 2k / 2k + 1 = generated / real of one present, when none is missed). 1 = done. */
static int vk_fg_seq_record(VkCommandBuffer cmd, int gi, VkFence fence)
{
    if (s_fgx.seq < 0) { const char* e = getenv("PS3RECOMP_FG_SEQ");
                         s_fgx.seq = !e ? 0 : !strcmp(e, "gen") ? 1 : !strcmp(e, "real") ? 2 : !strcmp(e, "both") ? 3 : 0; }
    if (!s_fgx.seq) return 0;
    if (gi < 0 || !s_fgx.src.img) return 1;    /* a frame without a generated one: nothing (the sizes differ) */
    if (s_fgx.seq & 1) vk_seq_record(cmd, s_fgx.out.img, s_fgx.out.w, s_fgx.out.h, fence);
    if (s_fgx.seq & 2) vk_seq_record(cmd, s_fgx.src.img, s_fgx.src.w, s_fgx.src.h, fence);
    return 1;
}
static int vk_fg_seq_size(u32* w, u32* h)
{
    if (s_fgx.seq < 0) { const char* e = getenv("PS3RECOMP_FG_SEQ");
                         s_fgx.seq = !e ? 0 : !strcmp(e, "gen") ? 1 : !strcmp(e, "real") ? 2 : !strcmp(e, "both") ? 3 : 0; }
    if (!s_fgx.seq || !s_fgx.src.img) return 0;
    *w = s_fgx.src.w; *h = s_fgx.src.h;
    return 1;
}
static void vk_fg_teardown(void)
{
    vk_fgp_stop();
    vk_fg_release();
    if (s_vk.device) {
        if (s_fgx.src.img) vk_destroy_image_now(&s_fgx.src);
        if (s_fgx.out.img) vk_destroy_image_now(&s_fgx.out);
        if (s_fgx.hl0.img) vk_destroy_image_now(&s_fgx.hl0);   /* (fg2) */
        if (s_fgx.hl.img) vk_destroy_image_now(&s_fgx.hl);
        if (s_fgx.save.img) vk_destroy_image_now(&s_fgx.save);
        for (u32 k = 0; k < VK_FIF_MAX; k++) if (s_fgx.acq[k]) { pvkDestroySemaphore(s_vk.device, s_fgx.acq[k], NULL); s_fgx.acq[k] = VK_NULL_HANDLE; }
    }
    memset(&s_fgx.src, 0, sizeof s_fgx.src); memset(&s_fgx.out, 0, sizeof s_fgx.out);
    memset(&s_fgx.hl0, 0, sizeof s_fgx.hl0); memset(&s_fgx.hl, 0, sizeof s_fgx.hl); memset(&s_fgx.save, 0, sizeof s_fgx.save);
    vk_fg_shutdown();
}
/* PS3RECOMP_FG_TEST_FS=<seconds> (a test, off by default): every <seconds> the fullscreen setting flips, as F11 does (the
 * same applier, on the RSX thread): swapchain changes (size, image count) while frame generation runs */
static __attribute__((noinline)) void vk_fg_test_fs(void)
{
    static double every = -1.0; static u64 next; static int n;
    if (every < 0.0) { const char* e = getenv("PS3RECOMP_FG_TEST_FS"); every = e && *e ? atof(e) : 0.0;
                       if (every > 0.0) VK_LOG("[fg] test: fullscreen flips every %.1f s (PS3RECOMP_FG_TEST_FS)\n", every); }
    if (every <= 0.0 || !s_vk.window) return;
    const u64 now = ps3_ft_now();
    if (!next) { next = now + (u64)(every * 1e9); return; }
    if (now < next) return;
    next = now + (u64)(every * 1e9);
    const int full = (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_FULLSCREEN) != 0;
    VK_LOG("[fg] test: fullscreen flip %d -> %s\n", ++n, full ? "window" : "fullscreen");
    ps3_setting_apply("PS3RECOMP_VK_FULLSCREEN", full ? "0" : "1");
}
/* PS3RECOMP_FG_TEST_UP=<seconds> (a test, off by default): every <seconds> the next of Upscaler quality Native with FSR 2.2,
 * FSR 3.1, FSR 1, then Upscaler quality Off -- through the menu's live appliers, on the RSX thread: upscaler changes while frame
 * generation runs */
static __attribute__((noinline)) void vk_fg_test_up(void)
{
    static double every = -1.0; static u64 next; static int n;
    if (every < 0.0) { const char* e = getenv("PS3RECOMP_FG_TEST_UP"); every = e && *e ? atof(e) : 0.0;
                       if (every > 0.0) VK_LOG("[fg] test: the upscaler changes every %.1f s (PS3RECOMP_FG_TEST_UP)\n", every); }
    if (every <= 0.0) return;
    const u64 now = ps3_ft_now();
    if (!next) { next = now + (u64)(every * 1e9); return; }
    if (now < next) return;
    next = now + (u64)(every * 1e9);
    static const char* const mode[4] = { "native", "native", "native", "off" };
    static const char* const tech[4] = { "fsr22", "fsr31", "fsr1", NULL };
    const int k = n++ % 4;
    VK_LOG("[fg] test: upscaler change %d: Upscaler quality %s%s%s\n", n, mode[k], tech[k] ? ", Upscaler " : "", tech[k] ? tech[k] : "");
    if (tech[k]) ps3_setting_apply("PS3RECOMP_UPSCALER", tech[k]);
    ps3_setting_apply("PS3RECOMP_UPSCALE_MODE", mode[k]);
}
#else   /* not Linux: frame generation is not in these builds */
static struct { int on; } s_fgpl;      /* (fg2) the diagnostics: Linux only */
static u32 s_fgx_frame;
static int vk_fgcap_wanted(void) { return 0; }
static int vk_fg_fifo(void) { return 0; }
static double vk_fg_cap_period(double c) { (void)c; return 0.0; }
static void vk_fg_hudless_snap(VkCommandBuffer c, VkImage i, VkFormat f, u32 w, u32 h) { (void)c; (void)i; (void)f; (void)w; (void)h; }
static void vk_fg_hudless_pre(VkCommandBuffer c, VkImage i, VkImageView v, u32 w, u32 h, u32 fw, u32 fh)
{ (void)c; (void)i; (void)v; (void)w; (void)h; (void)fw; (void)fh; }
static void vk_fgx_acq_note(u64 ns) { (void)ns; }
static void vk_fg_fif2_wait(void) {}
static void vk_fg_gdt_set(PFN_vkGetRefreshCycleDurationGOOGLE a, PFN_vkGetPastPresentationTimingGOOGLE b) { (void)a; (void)b; }
typedef struct { VkPresentIdKHR id; } vk_fgpl_ids;
static int vk_fgpw_wanted(void) { return 0; }
static void vk_fgpw_set_fn(PFN_vkWaitForPresentKHR f) { (void)f; }
static void vk_fgpw_drain(void) {}
static void vk_fgcap_frame(void) {}
static void vk_fgcap_record(VkCommandBuffer c, u32 i, int g, VkFence f) { (void)c; (void)i; (void)g; (void)f; }
static void vk_fgcap_fence_done(VkFence f) { (void)f; }
static void vk_fgpl_pre(VkPresentInfoKHR* pi, vk_fgpl_ids* p, u64* v) { (void)pi; (void)p; *v = 0; }
static void vk_fgpl_post(int k, u32 fr, u32 i, u64 a, u64 b, u64 id, VkResult r, u64 s, VkSwapchainKHR sc, u64 ts)
{ (void)k; (void)fr; (void)i; (void)a; (void)b; (void)id; (void)r; (void)s; (void)sc; (void)ts; }
static volatile int s_fg_on_now;
static int vk_fg_set_opt(const char* v) { (void)v; return 0; }
static void vk_qlk_install_device(void) {}
static void vk_qlk_install_wsi(void) {}
static PFN_vkVoidFunction vk_qlk_proc(const char* name) { (void)name; return NULL; }
static PFN_vkGetInstanceProcAddr vk_qlk_gipa_or(PFN_vkGetInstanceProcAddr d) { return d; }
static void vk_fg_present_begin(void) {}
static int vk_fg_sc_extra(void) { return 0; }
static void vk_fgp_flush(void) {}
static void vk_fgp_queue(VkFence f, u32 g, u32 r) { (void)f; (void)g; (void)r; }
static int vk_fgp_running(void) { return 0; }
#define VK_FGP_ALONE 0xFFFFFFFFu
static int vk_fg_record_gen(VkCommandBuffer c, VkImage p, u32 w, u32 h, VkOffset3D a, VkOffset3D b, int f, VkSemaphore* q)
{ (void)c; (void)p; (void)w; (void)h; (void)a; (void)b; (void)f; (void)q; return -1; }
static void vk_fg_finish_gen(VkCommandBuffer c, int g, int o) { (void)c; (void)g; (void)o; }
static int vk_fg_seq_record(VkCommandBuffer c, int g, VkFence f) { (void)c; (void)g; (void)f; return 0; }
static int vk_fg_seq_size(u32* w, u32* h) { (void)w; (void)h; return 0; }
static void vk_fg_teardown(void) { vk_fg_shutdown(); }
static void vk_fg_test_fs(void) {}
static void vk_fg_test_up(void) {}
void vk_fg_counts(unsigned long long* gen, unsigned long long* real, unsigned long long* alone)
{ if (gen) *gen = 0; if (real) *real = 0; if (alone) *alone = 0; }
void vk_fg_device_idle(void) {}
#endif
