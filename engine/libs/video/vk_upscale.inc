/*
 * ps3recomp - [up] PS3RECOMP_UPSCALE_MODE: the game drawn at a share of the
 * window, FSR 1 up to the window at the title's final composite, and the HUD
 * and menus drawn after it at the window's own size.
 *
 * Included once by rsx_vulkan_backend.c (after vk_eng_color_target_make). The
 * map: work\maps\upscale.md (the split point, the evidence, what is left).
 *
 *   off (the default)  PS3RECOMP_RENDER_SCALE as before; nothing here runs.
 *   ultra / quality / balanced / performance = 77 / 67 / 59 / 50 % of
 *                      (ui1) the Internal resolution (PS3RECOMP_UPSCALE_BASE=internal,
 *                      this branch's default) or of the height of the window's
 *                      rectangle (=window, upstream's) (or a percent 50..100;
 *                      native / dlaa = 100: FSR 2 or DLSS as anti-aliasing only),
 *                      read at the engine's init and at a live change. That gives
 *                      the [res] scale (twelfths of 720p: 1080p at 67 % =
 *                      720p, at 50 % = 540p; 1440p at 67 % = 960p).
 *
 * How (16:9, and (ui1) a wide picture with PS3RECOMP_UP_WIDE_SPLIT=1, the default here: the twins take the
 * wide shape and the HUD's 16:9 rectangle is pinned inside them; =0: with PS3RECOMP_ASPECT wide the scale is
 * set, the split is not):
 *   - In this game the display buffers are also the scene's colour target
 *     (cutscene characters, forward draws and the GPU light pass write into
 *     them before the composite: PS3RECOMP_UP_LOG, upscale.md section 6), so
 *     they stay at the internal size like every other screen target.
 *   - The title's final composite (PS3_ASPECT_HUD_AFTER: inFAMOUS 2 sets
 *     136d0d1989147bd8) draws into a display buffer as before. At the first
 *     draw after it (set_composite 0) or at the present: the post chain
 *     (vk_postfx_apply_split: AA, then FSR 1 EASU + RCAS, or the Upscaling
 *     choice) from the buffer up to its twin, an image of the window's 16:9
 *     size (`scaled` = 2: viewports, scissors, snapshots, readbacks at that
 *     scale, vk_up_px); the depth bound at the composite copied up beside it
 *     (nearest) for the HUD's depth test. From then until that buffer is
 *     presented its draws -- the HUD, subtitles, the pause menu -- go to the
 *     twin (bind_targets, vk_up_bind), and the present shows the twin.
 *   - Frames with no composite (menus, motion comics, movies, loading) stay at
 *     the internal size and are stretched (linear) at the present.
 *   - The present's own post pass is then nothing (vk_postfx_split_active).
 * Recording: the backend's vkCmd* go through the recording ring
 * (vk_threaded_rec.h); vk_postfx records through its own entry points. So the
 * finish runs where those are in order: on the recording worker (the backend
 * on it, PS3RECOMP_VK_BT), or after a drain with s_tq.direct set.
 */

/* (ui1) PS3RECOMP_UPSCALE_BASE=internal|window (settings key and variable; read at the engine's init and at every
 * live change): what Upscaler quality's percent is a share of.
 *   internal (default on this branch): of the Internal resolution (PS3RECOMP_RENDER_SCALE). Native (100 %) draws at
 *            the Internal resolution itself (the temporal upscaler then only anti-aliases); the upscaler's output is
 *            the Internal resolution's picture, or the window's when the window is larger (then the HUD is drawn
 *            at the window's size too); the present fits it to the window as it fits any frame (an Internal
 *            resolution above the window = supersampling).
 *   window   (upstream's, the way before): of the window's height, up to the window's picture; the Internal
 *            resolution is not used while Upscaler quality is on. */
static int vk_up_base_window(void)
{
    const char* e = getenv("PS3RECOMP_UPSCALE_BASE");
    return e && (!strcmp(e, "window") || !strcmp(e, "0"));
}
/* (ui1) PS3RECOMP_UP_WIDE_SPLIT (default 1; 0 = before): the split also with a wide picture (PS3RECOMP_ASPECT
 * 16:10, 21:9 ...; [wide]): the display buffers' twins take the wide picture's shape and the title's HUD keeps its
 * 16:9 rectangle inside them (vk_wide_pin_rect at the twin's scale). 0: a wide picture is only drawn at the
 * upscaler's size and enlarged by the present's post chain (the Scaling filter row); the Upscaler row does
 * nothing then. Read at the engine's init (the hooks are installed once). */
static int s_up_wide_split = -1;
static int vk_up_wide_split(void)
{
    if (s_up_wide_split < 0) { const char* e = getenv("PS3RECOMP_UP_WIDE_SPLIT"); s_up_wide_split = !(e && *e == '0'); }
    return s_up_wide_split;
}
/* (ui1) the "[up] upscaler now" line: the path it last named (-9: say the next one), lines said (at most 40 a session) */
static int s_up_said_last = -9;
static u32 s_up_said_n;
/* the picture's guest width: the title's cameras' with a wide picture, else the guest's */
static u32 vk_up_gw(void) { return s_wide.on && s_wide.cw ? s_wide.cw : s_vk.width; }

/* the window's rectangle of the picture's shape (16:9, or the wide picture's) at the engine's init */
static int vk_up_window(u32* ww, u32* wh)
{
    u32 w = s_vk.sc_extent.width, h = s_vk.sc_extent.height;
    if ((!w || !h) && s_vk.window) {
        int a = 0, b = 0;
        SDL_GetWindowSizeInPixels(s_vk.window, &a, &b);
        if (a > 0 && b > 0) { w = (u32)a; h = (u32)b; }
    }
    if (!w || !h || !s_vk.width || !s_vk.height) return 0;
    /* the picture's shape fitted into the window ((ui1) the wide picture's own shape when it is wide) */
    const u32 gw = vk_up_gw();
    if ((u64)w * s_vk.height >= (u64)h * gw) {
        *wh = h; *ww = (u32)(((u64)h * gw + s_vk.height / 2u) / s_vk.height);
    } else {
        *ww = w; *wh = (u32)(((u64)w * s_vk.height + gw / 2u) / gw);
    }
    *ww &= ~1u; *wh &= ~1u;
    return *ww >= 64u && *wh >= 64u;
}

/* vk_res_init: the internal scale q (twelfths) from the mode, and whether the
 * session splits; q as it was when the mode is off. q in = the Internal
 * resolution (PS3RECOMP_RENDER_SCALE's twelfths). */
static u32 vk_up_init_scale(u32 q)
{
    memset(&s_up, 0, sizeof s_up);
    const int pct = vk_postfx_upscale_mode();
    vk_postfx_up_sizes(0, 0, 0, 0);
    s_up_said_last = -9;                              /* (ui1) a new split: name what runs at its first composite */
    if (!pct) return q;
    const int by_window = vk_up_base_window();
    const u32 gw = vk_up_gw();
    u32 ww = 0, wh = 0;
    const int have_win = vk_up_window(&ww, &wh);
    u32 nq;
    if (by_window) {
        if (!have_win) {
            VK_LOG("[up] upscaling mode %d%%: no window size at init -- off\n", pct);
            return q;
        }
        /* the internal height: pct of the window's, in twelfths of the guest's */
        nq = (u32)(((double)wh * pct / 100.0) * 12.0 / (double)s_vk.height + 0.5);
    } else {
        nq = (u32)((double)q * pct / 100.0 + 0.5);   /* (ui1) pct of the Internal resolution, in twelfths */
    }
    if (nq < 6u) nq = 6u;
    if (nq > 48u) nq = 48u;
    const u32 dw = (gw * nq + 6u) / 12u, dh = (s_vk.height * nq + 6u) / 12u;   /* drawn at */
    if (s_wide.on && !vk_up_wide_split()) {
        VK_LOG("[up] upscaling mode %d%% of the %s: internal %u%% of 720p; wide picture: the HUD is scaled with it (no split, "
               "PS3RECOMP_UP_WIDE_SPLIT=0)\n", pct, by_window ? "window" : "Internal resolution", (nq * 100u + 6u) / 12u);
        vk_postfx_up_sizes(dw, dh, 0, 0);
        return nq;
    }
    if (by_window) {
        /* [dlaa] 100 % (GitHub #147): FSR 2 / DLSS as anti-aliasing only (DLSS's DLAA). The twins take the
         * internal size itself, so the upscaler's input and output are the same size even when the window's
         * height is not a whole number of twelfths of 720 (1600p: 1620); the present's blit fits that to the
         * window as it fits any frame. 1080p, 1440p, 4K: the window's size exactly. */
        if (pct >= 100) {
            if (dw != ww || dh != wh)
                VK_LOG("[up] 100%%: the window's %ux%u is not a twelfth step of 720p: the game and the HUD at %ux%u, fitted at the present\n",
                       ww, wh, dw, dh);
            ww = dw; wh = dh;
        }
    } else {
        /* (ui1) the output: the Internal resolution's picture, or the window's when that is larger */
        const u32 iw = ((gw * q + 6u) / 12u) & ~1u, ih = ((s_vk.height * q + 6u) / 12u) & ~1u;
        if (!have_win || wh <= ih) { ww = iw; wh = ih; }
        if (ww < dw || wh < dh) { ww = dw; wh = dh; }   /* never below the drawing size */
    }
    s_up.on = 1; s_up.w = ww; s_up.h = wh;
    s_up.kx = (float)ww / (float)s_vk.width; s_up.ky = (float)wh / (float)s_vk.height;
    vk_postfx_up_sizes(dw, dh, ww, wh);
    VkFormatProperties fp;
    memset(&fp, 0, sizeof fp);
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
    const VkFormatFeatureFlags bl = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    s_up.dblit = (fp.optimalTilingFeatures & bl) == bl;
    /* (GitHub #158) PS3RECOMP_UP_DBLIT=0: act as a GPU whose depth format does not blit (AMD), to test that path
     * anywhere. PS3RECOMP_UP_HUDZ=0: that path as it was (the HUD on the shared scratch depth, never cleared). */
    { const char* e = getenv("PS3RECOMP_UP_DBLIT"); if (e && *e == '0') s_up.dblit = 0;
      e = getenv("PS3RECOMP_UP_HUDZ"); s_up.hudz = !(e && *e == '0'); }
    VK_LOG("[up] upscaling mode %d%% of the %s (PS3RECOMP_UPSCALE_BASE): the game at %ux%u (%u%% of 720p), the upscaler at its "
           "composite up to %ux%u%s, the HUD after it at %ux%u; HUD depth: %s\n",
           pct, by_window ? "window" : "Internal resolution", dw, dh, (nq * 100u + 6u) / 12u, ww, wh,
           s_wide.on ? " (wide picture: the HUD pinned 16:9 inside)" : "", ww, wh,
           s_up.dblit ? "the scene's, copied up"
           : !s_up.hudz ? "the scratch depth (the depth format does not blit; PS3RECOMP_UP_HUDZ=0)"
           : (dw == ww && dh == wh) ? "the scene's, copied (the depth format does not blit, the same size copies)"
                                    : "its own, cleared at the composite (the depth format does not blit)");
    return nq;
}
static void vk_up_init_done(void)
{
    vk_postfx_split_active(s_up.on && s_res.on);
    if (s_up.on && !s_res.on) s_up.on = 0;
}

/* the window-size twin of display buffer `src` (made once per buffer) */
static vk_eng_obj* vk_up_twin(void* user, const vk_eng_obj* s, u32 src)
{
    for (u32 k = 0; k < 4u; k++)
        if (s_up.tw[k].src == src) {
            vk_eng_obj* h = vk_eng_get(s_up.tw[k].hi, VK_ENG_COLOR);
            if (h && h->scaled == 2 && h->gw == s->gw && h->gh == s->gh) return h;
            s_up.tw[k].src = 0;
        }
    u32 k = 0;
    while (k < 4u && s_up.tw[k].src) k++;
    if (k == 4u) { k = (s_up.tw_next++) & 3u; vk_eng_release(user, s_up.tw[k].hi); }   /* more than four buffers: the oldest goes */
    const u32 hd = vk_eng_color_target_make(user, RSX_BE_FMT_R8G8B8A8, s->gw, s->gh, 2, NULL, 0);
    if (!hd) return NULL;
    s_up.tw[k].src = src; s_up.tw[k].hi = hd;
    VK_LOG("[up] display buffer %u: its HUD twin %u at %ux%u\n", src, hd, s_eobj[hd].w, s_eobj[hd].h);
    return &s_eobj[hd];
}

/* Run fn where vk_postfx's own recording is in order with the backend's. */
static void vk_up_direct(void (*fn)(void))
{
    if (s_tq.running && !t_tq_worker && !s_tq.direct) {
        vk_tq_sync();
        s_tq.direct = 1;
        fn();
        s_tq.direct = 0;
    } else {
        fn();
    }
}

/* After the composite: the frame up to the window's size into the twin, the
 * composite's depth beside it, and the buffer's draws sent to the twin. */
/* [up] PS3_UP_CAMERA: this frame's and last frame's camera (rsx_draw_backend.set_camera),
 * and the camera motion vectors made from them at the composite (vk_motion.inc). */
static struct { float cur[32], prev[32]; int n_cur, n_prev, dbg, fsr2; u32 frames, n_fsr2; VkImageView view; } s_cam;
static u32 s_fg_mv_n, s_fg_mv_used;   /* (fx3) vectors made / the count frame generation last took */
static void vk_eng_set_camera(void* user, const float d[32])
{
    (void)user;
    if (s_cam.n_cur) { memcpy(s_cam.prev, s_cam.cur, sizeof s_cam.prev); s_cam.n_prev = 1; }
    memcpy(s_cam.cur, d, sizeof s_cam.cur); s_cam.n_cur = 1;
}
static int vk_up_inv4(const double m[16], double out[16])
{
    double a[4][8];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 8; c++) a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r);
    for (int c = 0; c < 4; c++) {
        int pr = c;
        for (int r = c + 1; r < 4; r++) if (fabs(a[r][c]) > fabs(a[pr][c])) pr = r;
        if (fabs(a[pr][c]) < 1e-30) return -1;
        if (pr != c) for (int k = 0; k < 8; k++) { const double t = a[c][k]; a[c][k] = a[pr][k]; a[pr][k] = t; }
        const double iv = 1.0 / a[c][c];
        for (int k = 0; k < 8; k++) a[c][k] *= iv;
        for (int r = 0; r < 4; r++) if (r != c) { const double f = a[r][c]; for (int k = 0; k < 8; k++) a[r][k] -= f * a[c][k]; }
    }
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) out[r * 4 + c] = a[r][c + 4];
    return 0;
}
/* At the composite: the vectors from the depth bound there (the scene's, before the
 * game clears it for the HUD) into vk_motion.inc's RG16F image. */
static void vk_up_motion(vk_eng_obj* s)
{
    if (!s_cam.n_cur || !s_cam.n_prev) return;
    vk_eng_obj* z = s_up.cdepth ? vk_eng_get(s_up.cdepth, VK_ENG_DEPTH) : NULL;
    if (!z || !z->zv.view || z->w != s->w || z->h != s->h) {
        if (s_cam.frames++ == 0u) VK_LOG("[up] motion vectors: no sampleable scene depth at the composite (%s)\n",
                                         !z ? "none bound" : !z->zv.view ? "no depth view (PS3RECOMP_VK_ZDIRECT)" : "other size");
        return;
    }
    double c[16], pv[16], ic[16], R[16];
    for (int i = 0; i < 16; i++) { c[i] = s_cam.cur[i]; pv[i] = s_cam.prev[i]; }
    if (vk_up_inv4(c, ic)) return;
    for (int r = 0; r < 4; r++) for (int k = 0; k < 4; k++) {
        double a = 0.0; for (int j = 0; j < 4; j++) a += ic[r * 4 + j] * pv[j * 4 + k];
        R[r * 4 + k] = a;
    }
    float pc[28];
    for (int i = 0; i < 16; i++) pc[i] = (float)R[i];
    pc[16] = s_cam.cur[16]; pc[17] = s_cam.cur[17]; pc[18] = s_cam.cur[18]; pc[19] = s_cam.cur[19];
    pc[20] = s_cam.cur[20]; pc[21] = s_cam.cur[21]; pc[22] = s_cam.prev[20]; pc[23] = s_cam.prev[21];
    pc[24] = s_cam.cur[24]; pc[25] = s_cam.cur[25]; pc[26] = pc[27] = 0.0f;
    if (!s_cam.dbg) { const char* e = getenv("PS3RECOMP_UP_MV_DEBUG"); s_cam.dbg = e && (*e == '1' || *e == '2' || *e == '3') ? *e - '0' : -1;
                      s_cam.fsr2 = vk_postfx_upscaler() == 1 ? 1 : -1; }
    vk_barrier_all();
    if (vk_postfx_motion(s_vk.cmd, z->zv.view, s->im.img, s->im.view, s->w, s->h, pc, s_cam.dbg > 0 ? s_cam.dbg : 0, &s_cam.view) == 0)
        s_fg_mv_n++;                                  /* (fx3) this frame's vectors are made (frame generation reads them) */
    vk_bb_forget();
    vk_barrier_all();
}

/* (fx1) The temporal FSRs' camera / depth inputs (vk_fsr_cam.h), made here once a frame for FSR 2.2 and FSR 3.1.
 * PS3RECOMP_FSR_DEPTH_FIX (default 1; 0 = every input as before this round). Measured with PS3RECOMP_FSR_PROBE
 * (work/bench/fx1: probe.py, height.py, jitshift.py; NOTES.md "FSR depth / camera inputs (agent fx1)"):
 *   - viewSpaceToMetersFactor 0.01: the game's view-space unit is a CENTIMETRE (passers-by 173 / 176 units tall from the
 *     depth, the camera 164-175 units over the ground below it, the near plane 10 units, Cole's run 29 units a 33 ms
 *     step); it was 1 (a metre). FSR 3.1's depth rules are in metres (the history clamp's distance factor below 15 m,
 *     the disocclusion vectors' threshold below 100 m, the luma instability); FSR 2.2.1 only takes the factor into a
 *     ratio (ComputeDepthDivergence), so its picture does not change. PS3RECOMP_FSR_METERS=<m a unit> (a test switch).
 *   - the motion vectors (vk_motion.inc kMvFSFlip, the same vectors for every temporal upscaler): the vertex stage flips
 *     y, the old pass read pixel y as clip y -- the vertical part of the vectors was wrong (0.7 px median, 2.5 px p90 on
 *     the street walk; 20-30 % less warp error with the fix).
 *   - the frame time: the wall clock (CLOCK_MONOTONIC) instead of the process's CPU time (clock(), ~3-4x a frame with
 *     the game's threads). Only FSR's auto exposure reads it; with exposure 1 nothing in the picture changes.
 * Checked and left as they were: the jitter (+x, -y: its sign follows the y flip; the picture's own shift between two
 * still frames confirms it), near / far (10 / 1e6 units) and the depth's mapping (GL z x 0.5 + 0.5: D3D-style, not
 * inverted, finite), the vertical fov (tan x / tan y = the render's aspect), the vectors' scale (render pixels), the
 * cut reset (20 degrees or 500 units = 5 m in a frame), pre-exposure 1. */
#define VK_FSR_GAME_METERS 0.01f
static int vk_fsr_fix(void)
{
    static int f = -1;
    if (f < 0) { const char* e = getenv("PS3RECOMP_FSR_DEPTH_FIX"); f = !(e && *e == '0'); }
    return f;
}
static double vk_fsr_wall_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}
static void vk_fsr_cam_make(vk_fsr_cam* c, u32 rw, u32 rh)
{
    /* FSR's jitter is the content's shift in render pixels, +y down the picture. Ours is a clip-space offset that
     * the vertex stage's y flip (rsx_shader_spirv.cpp setInvertY) turns upside down: (+x, -y). Measured 2026-11-25
     * (PS3RECOMP_UP_FSR2_JSIGN runs: only (+x, -y) accumulates into smooth edges) and re-checked by fx1 (NOTES.md).
     * PS3RECOMP_UP_FSR2_JSIGN=<sx>,<sy> overrides (test switch). */
    static float jsx = 0.0f, jsy = -1.0f, meters = 0.0f;
    static u32 said;
    if (jsx == 0.0f) { jsx = 1.0f; const char* js = getenv("PS3RECOMP_UP_FSR2_JSIGN");
                       if (js && *js) { char* e2; jsx = strtof(js, &e2); if (*e2 == ',') jsy = strtof(e2 + 1, NULL);
                                        VK_LOG("[up] FSR 2 jitter signs %g, %g (PS3RECOMP_UP_FSR2_JSIGN)\n", jsx, jsy); } }
    if (meters == 0.0f) { meters = VK_FSR_GAME_METERS;
                          const char* e = getenv("PS3RECOMP_FSR_METERS");
                          if (e && *e) { const float v = strtof(e, NULL); if (v > 0.0f) meters = v; } }
    memset(c, 0, sizeof *c);
    c->fix = vk_fsr_fix();
    c->jitter[0] = jsx * s_cam.cur[24] * (float)rw * 0.5f;
    c->jitter[1] = jsy * s_cam.cur[25] * (float)rh * 0.5f;
    c->near_z = s_cam.cur[27]; c->far_z = s_cam.cur[28];
    c->tan_half[0] = s_cam.cur[29]; c->tan_half[1] = s_cam.cur[30];
    c->fov_y = 2.0f * atanf(s_cam.cur[30]);
    c->meters = c->fix ? meters : 1.0f;
    c->pre_exposure = 1.0f;
    c->reset = s_cam.cur[26] > 0.5f || s_up_reset;
    if (c->fix) {
        static double last;
        const double now = vk_fsr_wall_ms();
        c->frame_ms = last > 0.0 ? (float)(now - last) : 1000.0f / 60.0f;
        last = now;
        c->frame_s = c->frame_ms <= 0.0f ? 0.0f : c->frame_ms >= 1000.0f ? 1.0f : c->frame_ms / 1000.0f;
    } else {   /* before: FSR 3.1's frame time from clock() (FSR 2.2 kept its own, vk_fsr2.inc) */
        static double fx_last;
        const double now = (double)clock() * 1000.0 / (double)CLOCKS_PER_SEC;
        c->frame_ms = fx_last > 0.0 ? (float)(now - fx_last) : 16.7f;
        fx_last = now;
    }
    if (said++ == 0u)
        VK_LOG("[up] FSR inputs (PS3RECOMP_FSR_DEPTH_FIX=%d): near %g far %g view units, %g m a unit, fov %.2f x %.2f deg "
               "(tan %.5f / %.5f = %.4f, render %ux%u = %.4f), depth z = GL z x %g + %g, jitter (%+.3f, %+.3f) px\n",
               c->fix, c->near_z, c->far_z, c->meters,
               2.0 * atan(c->tan_half[0]) * 57.29578, (double)c->fov_y * 57.29578, c->tan_half[0], c->tan_half[1],
               c->tan_half[1] > 0.0f ? c->tan_half[0] / c->tan_half[1] : 0.0f, rw, rh, rh ? (double)rw / (double)rh : 0.0,
               s_cam.cur[18], s_cam.cur[19], c->jitter[0], c->jitter[1]);
}

/* (fx1) PS3RECOMP_FSR_PROBE=<dir>[,<first>[,<n>]] (a check, not a feature; off by default): the temporal FSR's
 * inputs of <n> consecutive temporal frames (default 2, at most 4) from the <first>-th (default 300) into <dir>:
 * probe<k>-color.ppm (the colour FSR reads, RGB8), probe<k>-depth.f32 (the scene depth, float32 little-endian, row
 * by row), probe<k>-mv.rg16 (the vectors, 2 x float16 a pixel, render pixels) and probe.txt (each frame: its size,
 * the camera record s_cam.cur / prev (32 floats each), the vk_fsr_cam FSR got). Copied in the frame's own command
 * buffer into host buffers; written 8 temporal frames after the last one (at most three frames are in flight, so
 * the copies are long done). Read by work/bench/fx1/probe.py (the game's units, the vectors' direction). */
static struct {
    int on; char dir[400]; u32 first, n, frame, written;
    vk_buffer b[4][3]; u32 w[4], h[4]; int got[4]; float cur[4][32], prev[4][32]; vk_fsr_cam fc[4]; VkFormat zf;
} s_fprobe = { .on = -1 };
static void vk_fsr_probe_write(void)
{
    char p[480];
    snprintf(p, sizeof p, "%s/probe.txt", s_fprobe.dir);
    FILE* t = fopen(p, "w");
    for (u32 k = 0; k < s_fprobe.n; k++) {
        if (!s_fprobe.got[k]) continue;
        const u32 w = s_fprobe.w[k], h = s_fprobe.h[k];
        for (int i = 0; i < 3; i++) {
            vk_buffer* b = &s_fprobe.b[k][i];
            if (!b->coherent) { VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = b->mem,
                                                          .offset = 0, .size = VK_WHOLE_SIZE };
                                pvkInvalidateMappedMemoryRanges(s_vk.device, 1, &r); }
        }
        snprintf(p, sizeof p, "%s/probe%u-color.ppm", s_fprobe.dir, k);
        FILE* f = fopen(p, "wb");
        if (f) { fprintf(f, "P6\n%u %u\n255\n", w, h);
                 const u8* s = (const u8*)s_fprobe.b[k][0].ptr;
                 for (u32 i = 0; i < w * h; i++) fwrite(s + 4u * i, 1, 3, f);
                 fclose(f); }
        snprintf(p, sizeof p, "%s/probe%u-depth.f32", s_fprobe.dir, k);
        if ((f = fopen(p, "wb"))) { fwrite(s_fprobe.b[k][1].ptr, 4, (size_t)w * h, f); fclose(f); }
        snprintf(p, sizeof p, "%s/probe%u-mv.rg16", s_fprobe.dir, k);
        if ((f = fopen(p, "wb"))) { fwrite(s_fprobe.b[k][2].ptr, 4, (size_t)w * h, f); fclose(f); }
        if (t) {
            const vk_fsr_cam* c = &s_fprobe.fc[k];
            fprintf(t, "frame %u temporal %u size %u %u depth_format %d\n", k, s_fprobe.first + k, w, h, (int)s_fprobe.zf);
            fprintf(t, "cur"); for (int i = 0; i < 32; i++) fprintf(t, " %.9g", s_fprobe.cur[k][i]); fprintf(t, "\n");
            fprintf(t, "prev"); for (int i = 0; i < 32; i++) fprintf(t, " %.9g", s_fprobe.prev[k][i]); fprintf(t, "\n");
            fprintf(t, "fsr jitter %.9g %.9g near %.9g far %.9g tan %.9g %.9g fov_y %.9g meters %.9g frame_ms %.6g reset %d fix %d\n",
                    c->jitter[0], c->jitter[1], c->near_z, c->far_z, c->tan_half[0], c->tan_half[1], c->fov_y, c->meters,
                    c->frame_ms, c->reset, c->fix);
        }
    }
    if (t) fclose(t);
    VK_LOG("[up] FSR probe: %u frames written to %s\n", s_fprobe.n, s_fprobe.dir);
}
static void vk_fsr_probe(vk_eng_obj* s, vk_eng_obj* z, VkImage mvi, const vk_fsr_cam* cam)
{
    if (s_fprobe.on == 0) return;
    if (s_fprobe.on < 0) {
        const char* e = getenv("PS3RECOMP_FSR_PROBE");
        s_fprobe.on = 0;
        if (!e || !*e) return;
        char tmp[400]; snprintf(tmp, sizeof tmp, "%s", e);
        char* c1 = strchr(tmp, ',');
        s_fprobe.first = 300u; s_fprobe.n = 2u;
        if (c1) { *c1 = 0; s_fprobe.first = (u32)strtoul(c1 + 1, NULL, 10);
                  char* c2 = strchr(c1 + 1, ','); if (c2) s_fprobe.n = (u32)strtoul(c2 + 1, NULL, 10); }
        if (s_fprobe.n < 1u) s_fprobe.n = 1u;
        if (s_fprobe.n > 4u) s_fprobe.n = 4u;
        snprintf(s_fprobe.dir, sizeof s_fprobe.dir, "%s", tmp);
        s_fprobe.on = 1;
        VK_LOG("[up] FSR probe (PS3RECOMP_FSR_PROBE): %u temporal frames from the %u-th -> %s\n", s_fprobe.n, s_fprobe.first, s_fprobe.dir);
    }
    const u32 fr = s_fprobe.frame++;
    if (fr == s_fprobe.first + s_fprobe.n + 8u && !s_fprobe.written) { s_fprobe.written = 1; vk_fsr_probe_write(); return; }
    if (fr < s_fprobe.first || fr >= s_fprobe.first + s_fprobe.n) return;
    const u32 k = fr - s_fprobe.first;
    if (!z || !mvi || z->w != s->w || z->h != s->h || !s_up.lo.img) return;
    const u32 w = s->w, h = s->h;
    for (int i = 0; i < 3; i++)
        if (!s_fprobe.b[k][i].buf && vk_seq_host_cached(&s_fprobe.b[k][i], (VkDeviceSize)w * h * 4u)) {
            VK_LOG("[up] FSR probe: no host buffer: off\n"); s_fprobe.on = 0; return; }
    s_fprobe.w[k] = w; s_fprobe.h[k] = h; s_fprobe.zf = s_vk.depth_format;
    memcpy(s_fprobe.cur[k], s_cam.cur, sizeof s_cam.cur); memcpy(s_fprobe.prev[k], s_cam.prev, sizeof s_cam.prev);
    s_fprobe.fc[k] = *cam;
    VkBufferImageCopy r;
    memset(&r, 0, sizeof r);
    r.imageExtent.width = w; r.imageExtent.height = h; r.imageExtent.depth = 1;
    vk_barrier_all();
    r.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    pvkCmdCopyImageToBuffer(s_vk.cmd, s_up.lo.img, VK_IMAGE_LAYOUT_GENERAL, s_fprobe.b[k][0].buf, 1, &r);
    r.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
    pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, s_fprobe.b[k][1].buf, 1, &r);
    r.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    pvkCmdCopyImageToBuffer(s_vk.cmd, mvi, VK_IMAGE_LAYOUT_GENERAL, s_fprobe.b[k][2].buf, 1, &r);
    { VkMemoryBarrier hb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                             .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
      pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &hb, 0, NULL, 0, NULL); }
    vk_barrier_all();
    vk_bb_forget();
    s_fprobe.got[k] = 1;
}

/* (fx3) Frame generation's inputs at the composite (vk_fg.cpp vk_fg_prepare): the scene depth bound there and the camera
 * motion vectors vk_up_motion made from it this frame, at the render size, with the camera inputs the temporal FSRs get
 * (vk_fsr_cam_make: one call a frame). With the split (Upscaler quality on, any upscaler) from vk_up_finish; without it
 * (Upscaler quality Off) from vk_fgc_finish below: the vectors pass then runs for frame generation alone. */
static void vk_fg_inputs(vk_eng_obj* z, u32 w, u32 h, const vk_fsr_cam* cam)
{
    const VkImage mvi = vk_postfx_motion_image();
    const int fresh = s_fg_mv_n != s_fg_mv_used;
    s_fg_mv_used = s_fg_mv_n;
    if (!z || !z->zv.view || z->w != w || z->h != h || !mvi || !s_cam.view || !fresh) { vk_fg_frame_skipped(); return; }
    const vk_dlss_image zi = { z->im.img, z->zv.view, s_vk.depth_format, VK_IMAGE_ASPECT_DEPTH_BIT, VK_DS_ASPECT, w, h };
    const vk_dlss_image mi = { mvi, s_cam.view, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, w, h };
    /* (fg2) frame generation's own reset: a camera cut, or once after a resolution / upscaler change. cam->reset carries the
     * temporal upscaler's s_up_reset, which only a temporal upscaler's run clears: with Upscaler quality Off or FSR 1 it
     * stayed set, every prepare asked AMD to reset, and every "generated" frame was a copy of the real one after it (fg2's
     * capture of the presented images: |generated - next real| 0.00 in 79 of 79 frames). PS3RECOMP_FG_RESETFIX=0: as before. */
    static int fix = -1;
    if (fix < 0) { const char* e = getenv("PS3RECOMP_FG_RESETFIX"); fix = !(e && *e == '0'); }
    vk_fsr_cam fc = *cam;
    if (fix) fc.reset = s_cam.cur[26] > 0.5f || s_fg_reset;
    vk_barrier_all();
    vk_gprof_stamp(GP_BGAP, w, h);
    if (vk_fg_prepare(s_vk.cmd, &zi, &mi, &fc)) s_fg_reset = 0;
    vk_gprof_stamp(GP_BPASS, 10016u, h);   /* "bpass 10016x<h>": frame generation's prepare (the GPU profiler) */
    vk_bb_forget();
    vk_barrier_all();
}
/* Without the split: the composite's colour target and depth, noted at its first draw, finished (the vectors, the
 * prepare) at the next draw, the depth's clear or the present -- as vk_up_finish (the game clears the depth after it). */
static struct { u32 pending, depth; } s_fgc;
static void vk_fgc_finish(void)
{
    const u32 src = s_fgc.pending, dep = s_fgc.depth;
    s_fgc.pending = 0;
    vk_eng_obj* s = vk_eng_get(src, VK_ENG_COLOR);
    vk_eng_obj* z = dep ? vk_eng_get(dep, VK_ENG_DEPTH) : NULL;
    if (!s || !z || !z->zv.view || z->w != s->w || z->h != s->h || !s_cam.n_cur || !s_cam.n_prev || vk_begin()) {
        vk_fg_frame_skipped(); return;
    }
    vk_barrier_all();
    const u32 keep = s_up.cdepth;
    s_up.cdepth = dep;                                /* vk_up_motion reads the composite's depth there (no split: unused) */
    vk_gprof_stamp(GP_BGAP, s->w, s->h);
    vk_up_motion(s);
    vk_gprof_stamp(GP_BPASS, 10024u, s->h);           /* "bpass 10024x<h>": the vectors pass made for frame generation alone */
    s_up.cdepth = keep;
    vk_fsr_cam cam;
    vk_fsr_cam_make(&cam, s->w, s->h);
    z = vk_eng_get(dep, VK_ENG_DEPTH);                /* (the table may have moved) */
    vk_fg_inputs(z, s->w, s->h, &cam);
    s = vk_eng_get(src, VK_ENG_COLOR);
    if (s) vk_fg_hudless_snap(s_vk.cmd, s->im.img, s->fmt, s->w, s->h);   /* (fg2) frame generation: the picture before the HUD */
    vk_bb_forget();
    vk_barrier_all();
    if (!s_batch.recording) vk_submit_and_wait();
}
static void vk_fgc_finish_any(void) { if (s_fgc.pending) vk_up_direct(vk_fgc_finish); }
static void vk_fgc_composite(int on)
{
    if (!s_fg_on_now) { s_fgc.pending = 0; return; }
    if (!on) { vk_fgc_finish_any(); return; }
    if (s_fgc.pending) return;                        /* a second composite draw in a row */
    const u32 rt = s_eng_bound.rt[0];
    const vk_eng_obj* s = s_eng_bound.nrt == 1u ? vk_eng_get(rt, VK_ENG_COLOR) : NULL;
    if (!s || !s_eng_bound.depth) return;
    s_fgc.pending = rt;
    s_fgc.depth = s_eng_bound.depth;
}

static void vk_up_finish(void)
{
    const u32 src = s_up.pending;
    s_up.pending = 0;
    s_up.dh_ok = 0;
    vk_eng_obj* s = vk_eng_get(src, VK_ENG_COLOR);
    vk_eng_obj* d = s ? vk_up_twin(NULL, s, src) : NULL;
    s = vk_eng_get(src, VK_ENG_COLOR);                /* (the table may have moved) */
    if (!s || !d || vk_begin()) return;
    vk_barrier_all();
    vk_up_motion(s);                                  /* [up] PS3_UP_CAMERA: before the chain (its check replaces s) */
    VkImage out = VK_NULL_HANDLE;
    uint32_t ow = 0, oh = 0;
    const VkImageSubresourceLayers cl = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    /* the post chain's descriptor sets name its source view, and a new view makes it wait for the device
     * and remake its targets (vk_postfx.c pfx_targets): the two buffers alternate, so it reads one fixed copy */
    if (s_up.lo.img && (s_up.lo.w != s->w || s_up.lo.h != s->h)) vk_destroy_image(&s_up.lo);
    if (!s_up.lo.img) {
        if (vk_create_image(&s_up.lo, VK_FORMAT_R8G8B8A8_UNORM, s->w, s->h,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) { vk_destroy_image(&s_up.lo); return; }
        vk_barrier_image(s_up.lo.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    }
    { VkImageCopy c;
      memset(&c, 0, sizeof c);
      c.srcSubresource = cl; c.dstSubresource = cl;
      c.extent.width = s->w; c.extent.height = s->h; c.extent.depth = 1;
      pvkCmdCopyImage(s_vk.cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, s_up.lo.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
      vk_barrier_all(); }
    /* [up] PS3RECOMP_UP_FSR2=1: FSR 2 (vk_fsr2.inc) from this colour, the scene depth and the vectors; the
     * post chain (AA + FSR 1) when it cannot run (no camera yet, no depth view, a device without its formats) */
    int chain = 0;
    int path = 0;                                     /* (ui1) what ran: 1 DLSS, 2 AMD's FSR, 3 FSR 2.2, 0 the post chain */
    vk_fsr_cam fg_cam;                                /* (fx3) frame generation: the camera inputs the temporal FSR got */
    int fg_cam_ok = 0;
    /* [up] the reactive mask both temporal upscalers read (characters + particle layer, vk_postfx_reactive) */
    VkImage rimg = VK_NULL_HANDLE; VkImageView rview = VK_NULL_HANDLE;
    if ((vk_dlss_active() || vk_postfx_upscaler() == 1) && s_cam.view && s_cam.n_prev) {
        vk_eng_obj* z = s_up.cdepth ? vk_eng_get(s_up.cdepth, VK_ENG_DEPTH) : NULL;
        const vk_eng_obj* pt = s_up.ptex && s_up.ptex < VK_ENG_MAX_OBJ ? &s_eobj[s_up.ptex] : NULL;
        if (z && z->sv.view && z->w == s->w && z->h == s->h) {
            vk_barrier_all();
            vk_postfx_reactive(s_vk.cmd, z->sv.view, pt && pt->im.view ? pt->im.view : VK_NULL_HANDLE, s->w, s->h, &rimg, &rview);
            vk_bb_forget();
            vk_barrier_all();
        }
    }
    /* [up] PS3RECOMP_UP_DLSS=1 (vk_dlss.cpp, NVIDIA's SDK in deps/dlss): DLSS from the same inputs as FSR 2
     * into a window-size storage image, copied into the twin like the chain's output. The jitter goes in
     * render pixels with FSR 2's convention (y flipped, see below), PS3RECOMP_UP_DLSS_JSIGN=<sx>,<sy> to test. */
    if (vk_dlss_active() && s_cam.view && s_cam.n_prev) {
        static vk_image dl_out;
        static float dsx = 0.0f, dsy = -1.0f;
        if (dsx == 0.0f) { dsx = 1.0f; const char* js = getenv("PS3RECOMP_UP_DLSS_JSIGN");
                           if (js && *js) { char* e2; dsx = strtof(js, &e2); if (*e2 == ',') dsy = strtof(e2 + 1, NULL); } }
        vk_eng_obj* z = s_up.cdepth ? vk_eng_get(s_up.cdepth, VK_ENG_DEPTH) : NULL;
        if (dl_out.img && (dl_out.w != d->w || dl_out.h != d->h)) vk_destroy_image(&dl_out);
        if (!dl_out.img) {
            if (vk_create_image(&dl_out, VK_FORMAT_R8G8B8A8_UNORM, d->w, d->h,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT)) vk_destroy_image(&dl_out);
            else vk_barrier_image(dl_out.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        }
        const VkImage mvi = vk_postfx_motion_image();
        if (z && z->zv.view && z->w == s->w && z->h == s->h && dl_out.img && mvi) {
            const vk_dlss_image ci = { s_up.lo.img, s_up.lo.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                       VK_IMAGE_ASPECT_COLOR_BIT, s->w, s->h };
            const vk_dlss_image zi = { z->im.img, z->zv.view, s_vk.depth_format, VK_IMAGE_ASPECT_DEPTH_BIT,
                                       VK_DS_ASPECT, s->w, s->h };
            const vk_dlss_image mi = { mvi, s_cam.view, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT,
                                       VK_IMAGE_ASPECT_COLOR_BIT, s->w, s->h };
            const vk_dlss_image oi = { dl_out.img, dl_out.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                       VK_IMAGE_ASPECT_COLOR_BIT, d->w, d->h };
            static double t_last;
            const double now = (double)clock() * 1000.0 / (double)CLOCKS_PER_SEC;
            const float ms = t_last > 0.0 ? (float)(now - t_last) : 16.7f;
            t_last = now;
            vk_barrier_all();
            const vk_dlss_image ri = { rimg, rview, VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                       VK_IMAGE_ASPECT_COLOR_BIT, s->w, s->h };   /* "bias current colour" */
            chain = vk_dlss_evaluate(s_vk.cmd, pvkCmdPipelineBarrier, &ci, &zi, &mi, rimg ? &ri : NULL, &oi,
                                     dsx * s_cam.cur[24] * (float)s->w * 0.5f, dsy * s_cam.cur[25] * (float)s->h * 0.5f,
                                     s_cam.cur[26] > 0.5f || s_up_reset, ms);   /* [live] reset after a change */
            vk_bb_forget();
            vk_barrier_all();
            if (chain) { out = dl_out.img; ow = d->w; oh = d->h; s_up_reset = 0; path = 1; }
        }
    }
    if (!chain && vk_postfx_upscaler() == 1 && s_cam.view && s_cam.n_prev) {   /* [live] the choice now */
        vk_gprof_stamp(GP_BGAP, s->w, s->h);   /* (fsr1) PS3RECOMP_VK_GPU_PROF: the temporal FSR on its own, closed below */
        vk_eng_obj* z = s_up.cdepth ? vk_eng_get(s_up.cdepth, VK_ENG_DEPTH) : NULL;
        /* (fx1) the camera / depth inputs of this frame, ONE set for both temporal FSRs (vk_fsr_cam_make) */
        vk_fsr_cam cam;
        vk_fsr_cam_make(&cam, s->w, s->h);
        fg_cam = cam; fg_cam_ok = 1;                  /* (fx3) (vk_fsr_cam_make once a frame: its frame clock) */
        /* [up] AMD FSR 3.1 / 4 through AMD's FSR API (vk_ffxup.cpp) first: the same inputs and jitter convention
         * as FSR 2 (it is FSR 2's successor), into a window-size storage image; FSR 2.2.1 below when it cannot run.
         * (fx2) Only when the Upscaler row asks for an AMD one (vk_postfx_temporal_fsr: FSR 3.1 / AMD's newest; the
         * old "fsr3" value and Auto as before: Windows AMD's, Linux FSR 2.2); "FSR 2.2" runs the port's own. */
        const VkImage mvi = vk_postfx_motion_image();
        vk_fsr_probe(s, z, mvi, &cam);   /* (fx1) PS3RECOMP_FSR_PROBE: a check, off by default */
        const int tf = vk_postfx_temporal_fsr();
        const int amd = tf != VK_UP_TFSR_22;
        if (amd) vk_ffxup_want(tf == VK_UP_TFSR_31 ? 3 : 0);
        { static int said = -1;   /* (fx2) an AMD choice that cannot run: FSR 2.2, and why, once a choice */
          if (amd && !vk_ffxup_ready()) {
              if (said != tf) { said = tf;
                  VK_LOG("[up] %s was picked, but %s: FSR 2.2 runs instead\n", tf == VK_UP_TFSR_31 ? "AMD FSR 3.1" : "AMD FSR (3.1 / 4)",
                         vk_ffxup_why()); }
          } else said = -1; }
        const int try_amd = amd && vk_ffxup_ready() && z && z->zv.view && z->w == s->w && z->h == s->h && mvi;
        { static int last;   /* (fx2) 2 AMD, 3 FSR 2.2: a switch between them starts the other's history afresh */
          const int intend = try_amd ? 2 : 3;
          if (last && intend != last) cam.reset = 1;
          last = intend; }
        if (try_amd) {
            static vk_image fx_out;
            if (fx_out.img && (fx_out.w != d->w || fx_out.h != d->h)) vk_destroy_image(&fx_out);
            if (!fx_out.img) {
                if (vk_create_image(&fx_out, VK_FORMAT_R8G8B8A8_UNORM, d->w, d->h,
                                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                    VK_IMAGE_ASPECT_COLOR_BIT)) vk_destroy_image(&fx_out);
                else vk_barrier_image(fx_out.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
            }
            if (fx_out.img) {
                const vk_dlss_image ci = { s_up.lo.img, s_up.lo.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                           VK_IMAGE_ASPECT_COLOR_BIT, s->w, s->h };
                const vk_dlss_image zi = { z->im.img, z->zv.view, s_vk.depth_format, VK_IMAGE_ASPECT_DEPTH_BIT,
                                           VK_DS_ASPECT, s->w, s->h };
                const vk_dlss_image mi = { mvi, s_cam.view, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT,
                                           VK_IMAGE_ASPECT_COLOR_BIT, s->w, s->h };
                const vk_dlss_image ri = { rimg, rview, VK_FORMAT_R8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                           VK_IMAGE_ASPECT_COLOR_BIT, s->w, s->h };
                const vk_dlss_image oi = { fx_out.img, fx_out.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                                           VK_IMAGE_ASPECT_COLOR_BIT, d->w, d->h };
                vk_barrier_all();
                chain = vk_ffxup_evaluate(s_vk.cmd, &ci, &zi, &mi, rimg ? &ri : NULL, &oi, &cam);
                vk_bb_forget();
                vk_barrier_all();
                if (chain) { out = fx_out.img; ow = d->w; oh = d->h; path = 2; }
            }
        }
        if (!chain && z && z->zv.view && z->w == s->w && z->h == s->h)
            chain = vk_postfx_fsr2(s_vk.cmd, s_up.lo.view, z->zv.view, s_cam.view, rview, s->w, s->h, d->w, d->h, &cam,
                                   &out, &ow, &oh) && out && ow == d->w && oh == d->h;
        if (chain && !path) path = 3;
        fg_cam.reset = cam.reset;                     /* (fx3) a switch between the temporal FSRs reset theirs */
        if (chain) s_up_reset = 0;
        if (chain && s_cam.cur[26] > 0.5f && s_cam.n_fsr2++ < 20u) VK_LOG("[up] FSR 2: history reset (camera cut)\n");
        /* (fsr1) its GPU time as "bpass <10000 + 4 x path>x<output height>": 10008 = AMD FSR 3.1, 10012 = FSR 2.2 */
        vk_gprof_stamp(GP_BPASS, 10000u + 4u * (u32)(chain ? path : 0), d->h);
    }
    if (chain && out && ow == d->w && oh == d->h) {   /* (#152 / #154) DLSS / FSR 3 / FSR 2's output, sharpened by the
                                                       * Sharpen setting (they had none after them; FSR 1 has RCAS) */
        VkImage so = VK_NULL_HANDLE;
        vk_barrier_all();
        if (vk_postfx_sharpen_after(s_vk.cmd, out, ow, oh, &so)) out = so;
        vk_bb_forget();
    }
    if (!chain)
        chain = vk_postfx_apply_split(s_vk.cmd, s_up.lo.img, s_up.lo.view, s->w, s->h, d->w, d->h, &out, &ow, &oh) &&
                out && ow == d->w && oh == d->h;
    vk_bb_forget();                                   /* commands the barrier tracker did not see */
    if (s_fg_on_now) {                                /* (fx3) frame generation's inputs: whatever upscaler ran */
        if (!fg_cam_ok) vk_fsr_cam_make(&fg_cam, s->w, s->h);
        vk_fg_inputs(s_up.cdepth ? vk_eng_get(s_up.cdepth, VK_ENG_DEPTH) : NULL, s->w, s->h, &fg_cam);
    }
    /* (ui1) say what ran, at the first composite and whenever it changes (at most 40 lines): a temporal choice that
     * fell back to FSR 1 says why (no camera yet: the first frames and after a load; no depth of the scene's size) */
    { const int p = chain ? path : -1;
      if (p != vk_postfx_up_ran()) vk_postfx_up_ran_set(p);
      if (p != s_up_said_last && s_up_said_n < 40u) {
          s_up_said_n++; s_up_said_last = p;
          const int want = vk_dlss_active() ? 1 : vk_postfx_upscaler();
          const char* why = !(want == 1 || want == 2) || p > 0 ? ""
                          : !s_cam.view || !s_cam.n_prev ? " (the temporal upscaler waits: no camera or motion vectors yet)"
                          : " (the temporal upscaler could not run: no scene depth of the drawing size)";
          /* (fx2) AMD's provider by its version ("AMD FSR 3.1.6"); FSR 2.2 standing in for an AMD choice says so */
          char amdn[64];
          snprintf(amdn, sizeof amdn, "AMD FSR %s (temporal)", vk_ffxup_version() ? vk_ffxup_version() : "3.1 / 4");
          const int amd_wanted = want == 1 && !vk_dlss_active() && vk_postfx_temporal_fsr() != VK_UP_TFSR_22;
          char inst[260] = "";
          if (p == 3 && amd_wanted)
              snprintf(inst, sizeof inst, " (in place of AMD's FSR: %s)", vk_ffxup_why() ? vk_ffxup_why() : "it could not run this frame");
          VK_LOG("[up] upscaler now: %s, %ux%u -> %ux%u%s%s\n",
                 p == 1 ? "DLSS (temporal)" : p == 2 ? amdn : p == 3 ? "FSR 2.2 (temporal)"
                 : p == 0 ? "FSR 1 (spatial: the post chain, the Scaling filter row)" : "a linear stretch (no post chain)",
                 s->w, s->h, d->w, d->h, why, inst);
      } }
    if (chain) {
        VkImageCopy c;
        memset(&c, 0, sizeof c);
        c.srcSubresource = cl; c.dstSubresource = cl;
        c.extent.width = d->w; c.extent.height = d->h; c.extent.depth = 1;
        pvkCmdCopyImage(s_vk.cmd, out, VK_IMAGE_LAYOUT_GENERAL, d->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    } else {
        /* nothing on (no AA, Upscaling = bilinear) or the chain could not run: a linear stretch */
        vk_barrier_all();
        VkImageBlit b;
        memset(&b, 0, sizeof b);
        b.srcSubresource = cl; b.dstSubresource = cl;
        b.srcOffsets[1].x = (int32_t)s->w; b.srcOffsets[1].y = (int32_t)s->h; b.srcOffsets[1].z = 1;
        b.dstOffsets[1].x = (int32_t)d->w; b.dstOffsets[1].y = (int32_t)d->h; b.dstOffsets[1].z = 1;
        pvkCmdBlitImage(s_vk.cmd, s->im.img, VK_IMAGE_LAYOUT_GENERAL, d->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_LINEAR);
        if (s_up.n_fx++ < 2u) VK_LOG("[up] composite: no post chain ran (AA off and Upscaling = bilinear?): linear stretch\n");
    }
    vk_fg_hudless_snap(s_vk.cmd, d->im.img, d->fmt, d->w, d->h);   /* (fg2) frame generation: the picture before the HUD */
    /* the depth bound at the composite, nearest up to the twin's size.
     * (GitHub #158) A depth format without blit (AMD's D32_SFLOAT_S8_UINT) made none here, so the HUD drew on the
     * shared scratch depth, which nothing clears after it is made: what the HUD wrote there (its depth and
     * stencil) stayed from frame to frame and later frames' HUD failed against it. Now such a GPU gets the HUD
     * its own depth too: copied when the sizes match (100 %), else cleared to the far plane here; the game's
     * clear before the HUD clears it as before (vk_up_clear_depth). */
    vk_eng_obj* z = s_up.cdepth ? vk_eng_get(s_up.cdepth, VK_ENG_DEPTH) : NULL;
    if (z && (s_up.dblit || s_up.hudz) && z->scaled == 1 && z->gw == s->gw && z->gh == s->gh) {
        if (!s_up.dh.img) {
            if (vk_create_image(&s_up.dh, s_vk.depth_format, d->w, d->h,
                                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_DS_ASPECT)) {
                vk_destroy_image(&s_up.dh); s_up.dblit = 0; s_up.hudz = 0;
            } else {
                vk_barrier_image(s_up.dh.img, VK_DS_ASPECT, VK_IMAGE_LAYOUT_UNDEFINED);
            }
        }
        if (s_up.dh.img) {
            vk_barrier_all();
            const VkImageSubresourceLayers dl = { VK_DS_ASPECT, 0, 0, 1 };
            if (s_up.dblit) {
                VkImageBlit b;
                memset(&b, 0, sizeof b);
                b.srcSubresource = dl; b.dstSubresource = dl;
                b.srcOffsets[1].x = (int32_t)z->w; b.srcOffsets[1].y = (int32_t)z->h; b.srcOffsets[1].z = 1;
                b.dstOffsets[1].x = (int32_t)d->w; b.dstOffsets[1].y = (int32_t)d->h; b.dstOffsets[1].z = 1;
                pvkCmdBlitImage(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, s_up.dh.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
            } else if (z->w == d->w && z->h == d->h) {   /* the same size: a copy needs no blit support */
                VkImageCopy c;
                memset(&c, 0, sizeof c);
                c.srcSubresource = dl; c.dstSubresource = dl;
                c.extent.width = d->w; c.extent.height = d->h; c.extent.depth = 1;
                pvkCmdCopyImage(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, s_up.dh.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            } else {
                const VkClearDepthStencilValue far_plane = { 1.0f, 0 };
                const VkImageSubresourceRange r = { VK_DS_ASPECT, 0, 1, 0, 1 };
                pvkCmdClearDepthStencilImage(s_vk.cmd, s_up.dh.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
            }
            vk_bb_forget();
            s_up.dsrc = s_up.cdepth; s_up.dh_ok = 1;
        }
    }
    vk_barrier_all();
    if (!s_batch.recording) vk_submit_and_wait();
    /* from now until the buffer is shown, its draws go to the twin */
    s_up.src = src; s_up.hi = (u32)(d - s_eobj);
    for (u32 i = 0; i < s_eng_bound.nrt && i < RSX_BE_MAX_COLOR_TARGETS; i++)
        if (s_eng_bound.rt[i] == src) s_eng_bound.rt[i] = s_up.hi;
    VK_FD_BUMP(1);
    if (s_up.n_fin++ == 0u)
        VK_LOG("[up] first composite: %ux%u -> %ux%u (%s), depth %s\n", s->w, s->h, d->w, d->h,
               chain ? "post chain" : "linear",
               !s_up.dh_ok ? "none (the scratch for the HUD)" : s_up.dblit ? "copied up"
               : s_up.dh.w == s->w ? "copied (no blit)" : "the HUD's own, cleared (no blit)");
}
static void vk_up_finish_any(void) { if (s_up.pending) vk_up_direct(vk_up_finish); }

/* bind_targets: a display buffer after its composite is drawn as its twin */
static void vk_up_bind(void)
{
    if (!s_up.src) return;
    for (u32 i = 0; i < s_eng_bound.nrt && i < RSX_BE_MAX_COLOR_TARGETS; i++)
        if (s_eng_bound.rt[i] == s_up.src) s_eng_bound.rt[i] = s_up.hi;
}
/* the present of `surface`: its twin when the frame went through the split */
static u32 vk_up_present_surface(u32 surface)
{
    if (s_up.pending) vk_up_finish_any();             /* the composite was the frame's last draw */
    if (!s_up.src) return surface;
    const u32 out = s_up.src == surface ? s_up.hi : surface;
    /* the redirect ends with the buffer's present (the next frame draws into the other one) */
    for (u32 i = 0; i < s_eng_bound.nrt && i < RSX_BE_MAX_COLOR_TARGETS; i++)
        if (s_eng_bound.rt[i] == s_up.hi) s_eng_bound.rt[i] = s_up.src;
    s_up.src = s_up.hi = 0;
    return out;
}

/* A clear of the depth the HUD's copy was made from (the game clears it
 * between the composite and the HUD): the copy too. */
static void vk_up_clear_depth(u32 depth, VkImageAspectFlags a, const VkClearDepthStencilValue* d)
{
    if (!s_up.dh_ok || depth != s_up.dsrc || !s_up.dh.img) return;
    const VkImageSubresourceRange r = { a, 0, 1, 0, 1 };
    vk_barrier_all();
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_up.dh.img, VK_IMAGE_LAYOUT_GENERAL, d, 1, &r);
    vk_bb_forget();
    if (s_up.n_dclr++ < 2u) VK_LOG("[up] the scene depth cleared after the composite (aspects 0x%X, %.3f/%u): the HUD's copy too\n",
                                   (unsigned)a, (double)d->depth, (unsigned)d->stencil);
}

/* The depth for a draw into a twin: the copy of the scene's when that is the
 * bound depth, else none (the scratch). */
static VkImageView vk_up_depth_view(void)
{
    return (s_up.on && s_up.dh_ok && s_up.dh.view && s_eng_bound.depth == s_up.dsrc) ? s_up.dh.view : VK_NULL_HANDLE;
}

/* [up] The particle layer among the composite's textures: inFAMOUS 2's composite blends a 512x288
 * buffer over the scene (scene x (1 - a) + particles, upscale.md section 1), 0.4 of the guest screen
 * each way. Its alpha is the temporal upscalers' reactive mask for particles, smoke, fire and
 * Cole's lightning, which have no depth and get the camera's vectors (vk_postfx_reactive). */
static u32 vk_up_bound_tex(u32 u);   /* rsx_vulkan_backend.c, after s_e2 */
static u32 vk_up_find_particles(void)
{
    { static int said;   /* once: what the composite reads, per unit (for the particle layer's unit) */
      if (!said) { said = 1;
          for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
              const u32 h = vk_up_bound_tex(u);
              if (!h || h >= VK_ENG_MAX_OBJ) continue;
              const vk_eng_obj* o = &s_eobj[h];
              const vk_eng_obj* sf = o->kind == VK_ENG_VIEW && o->surface && o->surface < VK_ENG_MAX_OBJ ? &s_eobj[o->surface] : o;
              VK_LOG("[up] composite unit %u: handle %u kind %u, surface %ux%u (guest %ux%u) scaled %u kept %u\n",
                     u, h, (unsigned)o->kind, sf->w, sf->h, sf->gw, sf->gh, (unsigned)sf->scaled, (unsigned)sf->kept);
          } } }
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const u32 h = vk_up_bound_tex(u);
        if (!h || h >= VK_ENG_MAX_OBJ) continue;
        const vk_eng_obj* o = &s_eobj[h];
        const vk_eng_obj* sf = o->kind == VK_ENG_VIEW && o->surface && o->surface < VK_ENG_MAX_OBJ ? &s_eobj[o->surface] : o;
        if (sf->kind != VK_ENG_COLOR || !o->im.view) continue;
        if (sf->gw * 5u == s_res.gw * 2u && sf->gh * 5u == s_res.gh * 2u) return h;
    }
    /* PS3RECOMP_FX_RES renders that layer larger ("full" = the screen's size: then it is the scene's size and
     * the size test above cannot tell it from the scene). The composite reads it on unit 5 whatever its size
     * (the one-time "[up] composite unit" lines: unit 1 is the scene, 5 the particles, 0 / 6 small blur
     * buffers), so unit 5 when it holds a colour target other than unit 1's. */
    const u32 h5 = vk_up_bound_tex(5u), h1 = vk_up_bound_tex(1u);
    if (h5 && h5 < VK_ENG_MAX_OBJ && h5 != h1) {
        const vk_eng_obj* o = &s_eobj[h5];
        const vk_eng_obj* sf = o->kind == VK_ENG_VIEW && o->surface && o->surface < VK_ENG_MAX_OBJ ? &s_eobj[o->surface] : o;
        if (sf->kind == VK_ENG_COLOR && o->im.view && sf->gw * 9u == sf->gh * 16u) return h5;
    }
    return 0;
}
/* rsx_draw_backend.set_composite (the draw engine, before a draw whose
 * composite flag changed): 1 = the title's composite, 0 = any other draw. */
static void vk_eng_set_composite(void* user, int on)
{
    (void)user;
    if (!s_up.on) { vk_fgc_composite(on); return; }   /* (fx3) frame generation's inputs without the split */
    if (!on) { vk_up_finish_any(); return; }
    if (s_up.pending) return;                         /* a second composite draw in a row */
    const u32 rt = s_eng_bound.rt[0];
    const vk_eng_obj* s = s_eng_bound.nrt == 1u ? vk_eng_get(rt, VK_ENG_COLOR) : NULL;
    /* a display-sized target at the internal size (the composite into a twin again: nothing) */
    if (!s || s->scaled != 1 || s->gw != s_res.gw || s->gh != s_res.gh) return;
    s_up.pending = rt;
    s_up.cdepth = s_eng_bound.depth;
    s_up.ptex = vk_up_find_particles();   /* (its textures are bound before the flag is sent) */
    s_up.n_comp++;
}
/* a released target the split names */
static void vk_up_forget(u32 handle)
{
    if (!handle) return;
    if (s_up.pending == handle) s_up.pending = 0;
    if (s_up.src == handle || s_up.hi == handle) s_up.src = s_up.hi = 0;
    for (u32 k = 0; k < 4u; k++) {
        if (s_up.tw[k].src == handle && s_up.tw[k].hi) {   /* the buffer went (the engine's table): its twin too */
            const u32 hi = s_up.tw[k].hi;
            s_up.tw[k].src = s_up.tw[k].hi = 0;
            vk_eng_release(NULL, hi);
        } else if (s_up.tw[k].hi == handle) {
            s_up.tw[k].src = s_up.tw[k].hi = 0;
        }
    }
    if (s_up.dsrc == handle) { s_up.dsrc = 0; s_up.dh_ok = 0; }
    if (s_up.cdepth == handle) s_up.cdepth = 0;
    if (s_up.ptex == handle) s_up.ptex = 0;
    if (s_fgc.pending == handle || s_fgc.depth == handle) s_fgc.pending = s_fgc.depth = 0;   /* (fx3) */
}

/* [up] PS3RECOMP_UP_JITTER=1 (test switch for the temporal upscalers, upscale.md
 * section 8 step 1; off by default -- alone it only makes the picture shimmer):
 * rsx_draw_backend.get_jitter. Halton(2,3) from index 1, in internal pixels in
 * [-0.5, 0.5), with FSR 2's phase count ceil(8 * (window / internal)^2) (8 at
 * native). Returned as a clip-space offset of a screen-size target: x 2*jx/rw,
 * y 2*jy/rh (Vulkan clip space: +y is down the picture). */
static float vk_up_halton(u32 i, u32 b)
{
    float f = 1.0f, r = 0.0f;
    while (i) { f /= (float)b; r += f * (float)(i % b); i /= b; }
    return r;
}
static int s_jit_env = -1;
static u32 s_jit_phases, s_jit_rw, s_jit_rh;
static int vk_up_jitter_env(void)
{
    if (s_jit_env < 0) { const char* e = getenv("PS3RECOMP_UP_JITTER");
                         s_jit_env = (e && *e == '1') || !s_wide.on || vk_up_wide_split(); }   /* FSR 2 / DLSS need it ([live] any time at 16:9; (ui1) wide too) */
    return s_jit_env;
}
static void vk_eng_get_jitter(void* user, u32 frame, float out[2])
{
    (void)user;
    out[0] = out[1] = 0.0f;
    if (!vk_live_jitter_on()) return;                  /* [live] FSR 2 / DLSS not running now */
    if (!s_jit_phases) {                               /* once: s_res / s_up are set at init */
        s_jit_rw = vk_res_px_x(s_res.gw ? s_res.gw : 1280u);   /* (ui1) x's scale: a wide picture's width */
        s_jit_rh = vk_res_px(s_res.gh ? s_res.gh : 720u);
        const double k = s_up.on && s_jit_rw ? (double)s_up.w / (double)s_jit_rw : 1.0;
        u32 n = (u32)(8.0 * k * k);                    /* ffxFsr2GetJitterPhaseCount */
        s_jit_phases = n < 8u ? 8u : n > 64u ? 64u : n;
        VK_LOG("[up] jitter on (PS3RECOMP_UP_JITTER): Halton(2,3), %u phases, internal %ux%u\n",
               s_jit_phases, s_jit_rw, s_jit_rh);
    }
    if (!s_jit_rw || !s_jit_rh) return;
    const u32 i = frame % s_jit_phases + 1u;
    out[0] = 2.0f * (vk_up_halton(i, 2u) - 0.5f) / (float)s_jit_rw;
    out[1] = 2.0f * (vk_up_halton(i, 3u) - 0.5f) / (float)s_jit_rh;
}
