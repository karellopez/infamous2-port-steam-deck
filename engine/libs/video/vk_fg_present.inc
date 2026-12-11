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

/* ---- the option ------------------------------------------------------------------------------------------------ */
static volatile int s_fg_opt_dirty = 1;
static int s_fg_opt;                   /* PS3RECOMP_FRAMEGEN, as the presenting thread last read it */
static volatile int s_fg_on_now;       /* the option on and the library ready (the composite reads it: a frame late) */
static int vk_fg_set_opt(const char* v) { (void)v; s_fg_opt_dirty = 1; return 1; }
/* the swapchain's extra image while frame generation is picked (vk_create_swapchain); read from the variable: the first
 * swapchain is made before the first present reads the option */
static int s_fg_opt_known;             /* the presenting thread has read the option once */
static int s_fg_was_on;                /* frame generation ran in this session: the swapchain keeps its extra images */
static int vk_fg_sc_extra(void)
{
    if (s_fg_opt_known) return (s_fg_opt || s_fg_was_on) && vk_fg_ready() ? 2 : 0;   /* the option as in effect (the menu, an A/B) */
    const char* e = getenv("PS3RECOMP_FRAMEGEN");
    return (e && *e && *e != '0' && vk_fg_ready()) ? 2 : 0;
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
    struct { VkFence fence; u32 gen, real; VkSwapchainKHR sc; u64 t_submit; } q[4];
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
    fprintf(stderr, "[RSX vulkan] [fg] %s%.1f s: real %.1f fps, shown %.1f fps (generated %llu, real %llu, alone %llu); "
            "shown intervals ms median %.2f p95 %.2f p99 %.2f max %.2f; T %.2f ms; GPU done %.2f ms and the real frame "
            "shown %.2f ms after its submit (avg)\n",
            final ? "last " : "", s, (double)(s_fgp.win_real + s_fgp.win_solo) / s,
            (double)(s_fgp.win_gen + s_fgp.win_real + s_fgp.win_solo) / s,
            (unsigned long long)s_fgp.win_gen, (unsigned long long)s_fgp.win_real, (unsigned long long)s_fgp.win_solo,
            med, p95, p99, mx, s_fgp.t_ms, s_fgp.n_fence ? s_fgp.fence_ms / s_fgp.n_fence : 0.0,
            s_fgp.n_lat ? s_fgp.lat_ms / s_fgp.n_lat : 0.0);
    s_fgp.win_t0 = now; s_fgp.win_gen = s_fgp.win_real = s_fgp.win_solo = 0; s_fgp.n_iv = 0;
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
static VkResult fgp_present(VkSwapchainKHR sc, u32 idx)
{
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &sc, .pImageIndices = &idx,
    };
    const VkResult r = pvkQueuePresentKHR(s_vk.queue, &pi);   /* the wrapper: under the queue lock */
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) s_fgp.lost = 1;
    else if (r != VK_SUCCESS) VK_LOG("[fg] vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
    return r;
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
        const VkSwapchainKHR sc = s_fgp.q[k].sc; const u64 ts = s_fgp.q[k].t_submit;
        pthread_mutex_unlock(&s_fgp.m);
        if (gi == VK_FGP_ALONE) {          /* a frame shown alone: at once */
            const u64 t = fgp_now();
            fgp_present(sc, ri);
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
        const u64 half = (u64)(s_fgp.t_ms * 0.5 * 1e6);
        u64 tg = done;
        if (s_fgp.pace && s_fgp.last_real && s_fgp.last_real + half > tg && s_fgp.last_real + half - tg < 2u * half) {
            /* the generated frame half way after the last real one -- but that phase, once late, stayed late (each frame
             * kept the last one's): ~10 ms after the GPU was done at a 45 cap. It moves back towards "GPU done + 2 ms" by at
             * most 1 ms a frame (2 ms: room for the GPU's own jitter), so the pacing stays even and the wait goes. */
            tg = s_fgp.last_real + half;
            const u64 want = done + 2000000ull;
            if (tg > want) tg -= (tg - want > 1000000ull ? 1000000ull : tg - want);
        }
        if (s_fgp.pace) fgp_sleep_paced(tg);
        const u64 t1 = fgp_now();
        fgp_present(sc, gi);
        fgp_note(0, t1, tg);
        const u64 tr = t1 + half;
        if (s_fgp.pace) fgp_sleep_paced(tr);
        const u64 t2 = fgp_now();
        fgp_present(sc, ri);
        fgp_note(1, t2, tr);
        s_fgp.lat_ms += (double)(t2 - ts) / 1e6; s_fgp.n_lat++;
        s_fgp.last_real = t2;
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
    if (gen == VK_FGP_ALONE) s_fgp.last_submit = 0;   /* (no interval for T across frames shown alone) */
    else if (s_fgp.last_submit) {
        double iv = (double)(now - s_fgp.last_submit) / 1e6;
        if (iv > 4.0 && iv < 100.0) s_fgp.t_ms += (iv - s_fgp.t_ms) * 0.1;
        if (s_fgp.t_ms > 50.0) s_fgp.t_ms = 50.0;
    }
    if (gen != VK_FGP_ALONE) s_fgp.last_submit = now;
    pthread_mutex_lock(&s_fgp.m);
    while (s_fgp.tail - s_fgp.head >= s_fgp.cap) pthread_cond_wait(&s_fgp.cv, &s_fgp.m);   /* full: the display's pace */
    const u32 k = s_fgp.tail % s_fgp.cap;
    s_fgp.q[k].fence = fence; s_fgp.q[k].gen = gen; s_fgp.q[k].real = real; s_fgp.q[k].sc = s_vk.swapchain; s_fgp.q[k].t_submit = now;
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
            if (on && vk_fg_ready()) s_fg_was_on = 1;
        }
    }
    s_fg_on_now = s_fg_opt && vk_fg_ready();
    if (s_fgp.lost) { s_fgp.lost = 0; if (s_vk.swapchain) vk_swapchain_lost(); }   /* (it waits for the pacing thread) */
}
static int fgx_image(vk_image* im, u32 w, u32 h, VkImageUsageFlags usage)
{
    if (im->img && (im->w != w || im->h != h)) { vk_fgp_flush(); pvkDeviceWaitIdle(s_vk.device); vk_destroy_image_now(im); memset(im, 0, sizeof *im); }
    if (im->img) return 0;
    if (vk_create_image(im, VK_FORMAT_R8G8B8A8_UNORM, w, h, usage, VK_IMAGE_ASPECT_COLOR_BIT)) { memset(im, 0, sizeof *im); return -1; }
    return 1;   /* new: UNDEFINED */
}
/* After the post chain: the generated frame into a second swapchain image (left in TRANSFER_DST; its overlay and the
 * PRESENT_SRC transition by vk_fg_finish_gen). Returns its index, or -1: this frame is shown alone. */
static int vk_fg_record_gen(VkCommandBuffer cmd, VkImage pf_img, u32 pf_w, u32 pf_h, VkOffset3D fit0, VkOffset3D fit1,
                            int fit, VkSemaphore* acq_out)
{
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
    const int got = vk_fg_generate(cmd, &ci, &oi);
    vk_gprof_stamp(GP_BPASS, 10020u, h);   /* "bpass 10020x<h>": frame generation's GPU time (the GPU profiler) */
    if (!got) return -1;
    if (!s_fgp.started && !fgp_start()) { s_fg_opt = 0; s_fg_on_now = 0; return -1; }   /* the pacing thread, at first use */
    /* the second swapchain image */
    const u32 slot = vk_fif_slot_of(cmd) % VK_FIF_MAX;
    if (!s_fgx.acq[slot]) {
        VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_fgx.acq[slot]) != VK_SUCCESS) { s_fgx.acq[slot] = VK_NULL_HANDLE; return -1; }
    }
    u32 gi = 0;
    const VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, vk_acquire_timeout(), s_fgx.acq[slot], VK_NULL_HANDLE, &gi);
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
        for (u32 k = 0; k < VK_FIF_MAX; k++) if (s_fgx.acq[k]) { pvkDestroySemaphore(s_vk.device, s_fgx.acq[k], NULL); s_fgx.acq[k] = VK_NULL_HANDLE; }
    }
    memset(&s_fgx.src, 0, sizeof s_fgx.src); memset(&s_fgx.out, 0, sizeof s_fgx.out);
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
