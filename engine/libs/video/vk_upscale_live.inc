/*
 * ps3recomp - [live] the internal resolution (PS3RECOMP_RENDER_SCALE), the
 * upscaler's render size (PS3RECOMP_UPSCALE_MODE) and the upscaler
 * (PS3RECOMP_UPSCALER) changed while the game runs -- F2 > Graphics, no
 * restart. The map: work\maps\upscale-live.md.
 *
 * Included once by rsx_vulkan_backend.c, before rsx_vulkan_backend_present
 * (everything it touches is defined above it).
 *
 *   - The menu's appliers only parse and store the value (vk_postfx.c) and ask
 *     for a rebuild; the rebuild runs at the next frame boundary, in
 *     rsx_vulkan_backend_present after the engine's present: the recording
 *     ring drained, the batch submitted, the device idle.
 *   - The fragment programs do not bake the scale (rsx_fp_set_wpos_live: WPOS /
 *     DDX / DDY read it from fp_alpha.w), so no program or pipeline is remade.
 *   - Every engine target drawn at the internal size (`scaled` 1) is remade in
 *     place at the new size -- the same handle, so the draw engine and the
 *     recording thread's memos keep working -- its picture carried over (a
 *     linear blit; depth nearest, or cleared to far when the format does not
 *     blit), its depth views, the views of it and its MSAA twin with it. The
 *     HUD twins (`scaled` 2) go and are remade at the next composite. Then the
 *     display image, the split ([up], vk_up_init_scale), the jitter, the mip
 *     bias, Edge's raster and the menu's "now" values.
 *   - The post chain, FSR 2, DLSS and the motion vectors remake their own
 *     images when the sizes they are handed change (upscale-live.md section 2).
 *   - The upscaler alone needs no images: the hooks the engine calls are
 *     installed for the whole session at 16:9 and gated here
 *     (rsx_draw_engine_set_up); DLSS only where NGX was set up at start
 *     (vk_dlss_wanted: an NVIDIA GPU, a build with NVIDIA's SDK).
 * A session that starts at 720p (no scaling at all) keeps the old path
 * exactly until a change asks for scaling; from then on it stays "on", at 1x
 * when set back to 720p (the same pixels: vk_res_px(v) = v at q = 12).
 */

static volatile int s_live_req;   /* a change is waiting for the next frame boundary */
static u32 s_live_n;

static int vk_live_temporal(void) { return s_up.on && (vk_postfx_upscaler() == 1 || vk_dlss_active()); }
/* (fx2) the temporal FSR the choice runs, for the [live] line (fsr1/fx1 printed "FSR 3.1 (else 2.2)" whatever ran) */
static const char* vk_live_tfsr_name(int autoc)
{
    const int tf = vk_postfx_temporal_fsr();
    if (tf == VK_UP_TFSR_22) return autoc ? "Auto: FSR 2.2" : "FSR 2.2";
    if (!vk_ffxup_ready()) return autoc ? "Auto: FSR 2.2 (AMD's FSR cannot run here)" : "FSR 2.2 (AMD's FSR cannot run here)";
    if (tf == VK_UP_TFSR_31) return autoc ? "Auto: AMD FSR 3.1" : "AMD FSR 3.1";
    return autoc ? "Auto: AMD FSR (the newest: 3.1 / 4)" : "AMD FSR (the newest: 3.1 / 4)";
}
static int vk_live_jitter_on(void)
{
    static int force = -1;
    if (force < 0) { const char* e = getenv("PS3RECOMP_UP_JITTER"); force = e && *e == '1'; }
    return force || vk_live_temporal();
}
/* the engine's per-draw [up] work: the composite flag while the split is on, the jitter and the
 * camera while a temporal upscaler (or a motion-vector test switch) runs */
static void vk_live_gate(void)
{
    static int mvf = -1;
    if (mvf < 0) { const char* mv = getenv("PS3RECOMP_UP_MV"); const char* md = getenv("PS3RECOMP_UP_MV_DEBUG");
                   mvf = (mv && *mv == '1') || (md && *md && *md != '0'); }
    /* (fx3) frame generation needs the composite flag and the camera whatever the upscaler (its inputs: vk_fg_inputs);
     * the jitter stays the temporal upscaler's (vk_eng_get_jitter gives 0 without one) */
    s_fg_gate = s_fg_on_now;
    rsx_draw_engine_set_up(s_up.on || s_fg_gate, vk_live_jitter_on() || mvf || s_fg_gate);
}

static int vk_live_apply(const char* name, const char* v)
{
    if (!s_live_on || vk_postfx_set_named(name, v)) return 0;   /* not understood: the next start's */
    __atomic_store_n(&s_live_req, 1, __ATOMIC_RELEASE);
    return 1;
}
static int vk_live_apply_scale(const char* v) { return vk_live_apply("PS3RECOMP_RENDER_SCALE", v); }
static int vk_live_apply_mode(const char* v)  { return vk_live_apply("PS3RECOMP_UPSCALE_MODE", v); }
static int vk_live_apply_tech(const char* v)  { return vk_live_apply("PS3RECOMP_UPSCALER", v); }

/* vk_eng_init, after vk_res_init */
static void vk_live_init(void)
{
    vk_live_gate();                                 /* the hooks are installed at 16:9: their per-draw work as now */
    if (!vk_live_wanted()) return;                  /* PS3RECOMP_RES_LIVE=0 */
    s_live_on = 1;
    ps3_setting_register("PS3RECOMP_RENDER_SCALE", vk_live_apply_scale);
    ps3_setting_register("PS3RECOMP_UPSCALE_MODE", vk_live_apply_mode);
    ps3_setting_register("PS3RECOMP_UPSCALER", vk_live_apply_tech);
    vk_live_gate();
}

/* The image size an engine object gets at the current scales. */
static void vk_live_obj_size(const vk_eng_obj* o, u32* w, u32* h)
{
    if (o->scaled == 2) { *w = vk_up_px_x(o->gw); *h = vk_up_px(o->gh); }
    else if (o->scaled) { *w = vk_res_px_x(o->gw); *h = vk_res_px(o->gh); }
    else                { *w = o->gw; *h = o->gh; }
}

/* Scaling turned on in a session that started without it: the targets made since then get the
 * flag their creation would have given them (vk_eng_color_target_create / depth_target_create /
 * vk_pass_color: the screen chain, not the guest-size glow chain or its averaged-down copies). */
static void vk_live_mark_scaled(void)
{
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) {
        vk_eng_obj* o = &s_eobj[i];
        if (o->scaled || !vk_res_fits(o->gw, o->gh)) continue;
        if (o->kind == VK_ENG_DEPTH) o->scaled = 1;
        else if (o->kind == VK_ENG_COLOR && !o->kept && o->tag != VK_TAG_REDUCE && o->tag != VK_TAG_CSNAP) o->scaled = 1;
    }
    /* a colour copy is its source's size */
    for (u32 i = 0; i < s_csnap_count; i++) {
        const u32 s = s_csnap[i].src, d = s_csnap[i].dst;
        if (s && d && s < VK_ENG_MAX_OBJ && d < VK_ENG_MAX_OBJ && s_eobj[d].kind == VK_ENG_COLOR) s_eobj[d].scaled = s_eobj[s].scaled;
    }
}

/* Every scaled target at its new size, in place; returns how many were remade. The device is idle
 * and the command buffer open; `dead` gets the old images (destroyed after the submit). */
static u32 vk_live_resize_all(vk_image* dead, u32 cap, u32* ndead, u32* nfail)
{
    VkFormatProperties fp;
    memset(&fp, 0, sizeof fp);
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
    const VkFormatFeatureFlags bl = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const int zblit = (fp.optimalTilingFeatures & bl) == bl;
    u32 n = 0;
    vk_barrier_all();
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) {
        vk_eng_obj* o = &s_eobj[i];
        if ((o->kind != VK_ENG_COLOR && o->kind != VK_ENG_DEPTH) || !o->scaled || !o->im.img) continue;
        u32 w, h;
        vk_live_obj_size(o, &w, &h);
        if (w == o->w && h == o->h) continue;
        if (*ndead + 8u >= cap || !w || !h || w > 16384u || h > 16384u) { (*nfail)++; continue; }
        const int depth = o->kind == VK_ENG_DEPTH;
        const VkImageAspectFlags a = depth ? VK_DS_ASPECT : VK_IMAGE_ASPECT_COLOR_BIT;
        const VkImageUsageFlags u = depth
            ? (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               (s_ropt.zdirect ? VK_IMAGE_USAGE_SAMPLED_BIT : 0u))
            : (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT | (s_ropt.fbf_in ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0u));
        vk_image ni;
        memset(&ni, 0, sizeof ni);
        if (vk_create_image(&ni, o->fmt, w, h, u, a)) { dead[(*ndead)++] = ni; (*nfail)++; continue; }
        vk_barrier_image(ni.img, a, VK_IMAGE_LAYOUT_UNDEFINED);
        if (!depth || zblit) {   /* the picture carried over: the frame after the change is not black */
            VkImageBlit b;
            memset(&b, 0, sizeof b);
            b.srcSubresource.aspectMask = a; b.srcSubresource.layerCount = 1;
            b.dstSubresource = b.srcSubresource;
            b.srcOffsets[1].x = (int32_t)o->w; b.srcOffsets[1].y = (int32_t)o->h; b.srcOffsets[1].z = 1;
            b.dstOffsets[1].x = (int32_t)w; b.dstOffsets[1].y = (int32_t)h; b.dstOffsets[1].z = 1;
            pvkCmdBlitImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, ni.img, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                            depth ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        } else {
            const VkClearDepthStencilValue far_plane = { 1.0f, 0 };
            const VkImageSubresourceRange r = { VK_DS_ASPECT, 0, 1, 0, 1 };
            pvkCmdClearDepthStencilImage(s_vk.cmd, ni.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
        }
        dead[(*ndead)++] = o->im;
        o->im = ni;
        o->w = w; o->h = h;
        /* the same handle, new images: as a release for every memo of descriptor sets that keys on the
         * object's release counter (vk_dsm_alive, PS3RECOMP_VK_DSM_BIG; vk_threaded_be.h's bt_sg) -- without
         * this a remembered set kept naming the destroyed views: the device was lost at the first change */
        __atomic_fetch_add(&s_eobj_sg[i], 1u, __ATOMIC_RELEASE);
        if (!depth) o->serial = ++s_ropt.serial;    /* vk_fbfin_set's key: a new image */
        if (depth) {   /* PS3RECOMP_VK_ZDIRECT: the depth- and stencil-aspect views of the new image */
            if (o->zv.view && *ndead < cap) { dead[(*ndead)++] = o->zv; memset(&o->zv, 0, sizeof o->zv); }
            if (o->sv.view && *ndead < cap) { dead[(*ndead)++] = o->sv; memset(&o->sv, 0, sizeof o->sv); }
            if (s_ropt.zdirect) {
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
        } else {       /* the sampling views of it (vk_eng_surface_view): the same handles, new views */
            for (u32 k = 1; k < VK_ENG_MAX_OBJ; k++) {
                vk_eng_obj* v = &s_eobj[k];
                if (v->kind != VK_ENG_VIEW || v->surface != i) continue;
                if (*ndead >= cap) { (*nfail)++; continue; }
                __atomic_fetch_add(&s_eobj_sg[k], 1u, __ATOMIC_RELEASE);   /* its sets: as above */
                dead[(*ndead)++] = v->im; memset(&v->im, 0, sizeof v->im);
                if (vk_eng_make_view(o->im.img, o->fmt, 1, 1, vk_remap(v->remap, v->rsx_fmt), &v->im.view))
                    v->im.view = VK_NULL_HANDLE;
                v->w = w; v->h = h; v->scaled = o->scaled;
            }
        }
        n++;
    }
    return n;
}

/* Before recording (the destroys may submit the batch): the MSAA twins of the targets that change
 * size (remade at their next MSAA pass) and every engine framebuffer. */
static void vk_live_pre(void)
{
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) {
        vk_eng_obj* o = &s_eobj[i];
        if ((o->kind != VK_ENG_COLOR && o->kind != VK_ENG_DEPTH) || !o->scaled || !o->im.img) continue;
        u32 w, h;
        vk_live_obj_size(o, &w, &h);
        if (w != o->w || h != o->h) vk_ms_obj_release(o);
    }
    vk_eng_drop_framebuffers();
}
/* The display image (s_res.disp) and its CPU copy at the frame's new size, before recording;
 * 1 = made (vk_live_disp_clear records its clear), 0 = unchanged, -1 = failed. */
static int vk_live_disp(void)
{
    const u32 dw = s_up.on ? s_up.w : vk_res_px_x(s_vk.width), dh = s_up.on ? s_up.h : vk_res_px(s_vk.height);
    if (s_res.disp.img && s_res.dw == dw && s_res.dh == dh) return 0;
    if (s_res.disp.img || s_res.disp.view) vk_destroy_image(&s_res.disp);
    if (s_res.readback.buf) vk_destroy_buffer(&s_res.readback);
    s_res.dw = dw; s_res.dh = dh;
    if (vk_create_image(&s_res.disp, VK_FORMAT_R8G8B8A8_UNORM, dw, dh,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT) ||
        vk_create_host_buffer(&s_res.readback, (VkDeviceSize)dw * dh * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        if (s_res.disp.img || s_res.disp.view) vk_destroy_image(&s_res.disp);
        if (s_res.readback.buf) vk_destroy_buffer(&s_res.readback);
        return -1;
    }
    return 1;
}
static void vk_live_disp_clear(void)
{
    vk_barrier_image(s_res.disp.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    const VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    const VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_res.disp.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
}

static void vk_live_rebuild(void)
{
    const double t0 = (double)clock() / (double)CLOCKS_PER_SEC;
    const int was_on = s_res.on, was_split = s_up.on;
    const u32 was_q = s_res.on ? s_res.q : 12u;
    VK_LOG("[live] a resolution / upscaler change: rebuilding between frames (render scale %.2f, mode %d%%, upscaler %d)\n",
           (double)vk_postfx_render_scale_wanted(), vk_postfx_upscale_mode(), vk_postfx_upscaler());
    /* [up] the split's own images go; its twins are remade at the next composite */
    for (u32 i = 0; i < s_eng_bound.nrt && i < RSX_BE_MAX_COLOR_TARGETS; i++)
        if (s_up.hi && s_eng_bound.rt[i] == s_up.hi) s_eng_bound.rt[i] = s_up.src;
    s_up.src = s_up.hi = s_up.pending = 0;
    for (u32 k = 0; k < 4u; k++)
        if (s_up.tw[k].hi) { const u32 hi = s_up.tw[k].hi; s_up.tw[k].src = s_up.tw[k].hi = 0; vk_eng_release(NULL, hi); }
    if (s_up.dh.img || s_up.dh.view) vk_destroy_image(&s_up.dh);
    if (s_up.lo.img || s_up.lo.view) vk_destroy_image(&s_up.lo);
    /* the light / SSAO / Lighting-page passes keep framebuffers over their outputs (and the tone pass
     * over the display image): dropped, remade at their next run at the new size */
    vk_pass_drop_light();
    vk_pass_drop_ssao();                            /* (and the Lighting page's full-res chain) */
    if (s_lp.tone_fb) { pvkDestroyFramebuffer(s_vk.device, s_lp.tone_fb, NULL); s_lp.tone_fb = VK_NULL_HANDLE; s_lp.tone_fb_img = VK_NULL_HANDLE; }
    /* the new scale, as vk_res_init finds it */
    u32 q = (u32)(vk_postfx_render_scale_wanted() * 12.0f + 0.5f);
    if (q < 12u) q = 12u;
    q = vk_up_init_scale(q);                        /* [up] s_up from the mode and the window */
    if (q > 48u) q = 48u;
    if (q < 6u) q = 6u;
    if (!was_on && q == 12u && !s_wide.on && !s_up.on) {   /* still none: the old 720p path as it was */
        s_up.on = 0;
        vk_postfx_split_active(0);
        vk_postfx_render_scale_active(1.0f);
        vk_live_gate();
        VK_LOG("[live] upscaler %d, 720p: nothing to rebuild\n", vk_postfx_upscaler());
        return;
    }
    s_res.q = q; s_res.s = (float)q / 12.0f; s_res.on = 1;
    if (s_wide.on) { s_res.xn = q * s_wide.cw; s_res.xd = 12u * s_vk.width; s_res.sx = (float)((double)s_res.xn / (double)s_res.xd); }
    else           { s_res.xn = q; s_res.xd = 12u; s_res.sx = s_res.s; }
    if (!was_on) {
        vk_live_mark_scaled();
        if (!getenv("PS3_RES_SHADOW_FIX")) ps3_setting_setenv("PS3_RES_SHADOW_FIX", "0");
    }
    u32 nmade = 0, nfail = 0, ndead = 0;
    const u32 cap = 4u * VK_ENG_MAX_OBJ;             /* old images, their views, the views of them */
    vk_image* dead = (vk_image*)calloc(cap, sizeof *dead);
    vk_live_pre();
    const int disp = vk_live_disp(), disp_bad = disp < 0;
    if (!dead || vk_begin()) { free(dead); VK_LOG("[live] no command buffer: the change waits for a restart\n"); return; }
    /* from here to the submit nothing is destroyed (a destroy may submit the batch under the recording) */
    nmade = vk_live_resize_all(dead, cap, &ndead, &nfail);
    if (disp > 0) vk_live_disp_clear();
    vk_barrier_all();
    if (s_batch.recording) vk_batch_flush(); else vk_submit_and_wait();
    if (s_vk.device && pvkDeviceWaitIdle) pvkDeviceWaitIdle(s_vk.device);
    for (u32 i = 0; i < ndead; i++) vk_destroy_image(&dead[i]);
    free(dead);
    vk_eng_drop_framebuffers();
    s_eobj_gen++;                                   /* every descriptor memo names old views */
    s_vkill++;                                      /* (r8) R5's kept set tables too */
    vk_bb_forget();
    VK_FD_BUMP(1);
    /* what reads the scale */
    rsx_fp_set_wpos_scale_xy(s_res.sx, s_res.s);
    vk_postfx_aspect_active(s_res.sx / s_res.s);
    vk_postfx_render_scale_active(s_res.s);
    { void spu_edge_vp_set(float, float); spu_edge_vp_set(s_res.sx, s_res.s); }   /* (edgevp) */
    vk_up_init_done();
    s_jit_phases = 0;                               /* [up] the jitter's phases and size, again */
    s_ub_init = 0;                                  /* [up] the temporal upscaler's mip bias, again */
    s_up_reset = 1;                                 /* [up] FSR 2 / DLSS drop their history once */
    s_fg_reset = 1;                                 /* (fg2) frame generation too, once */
    vk_live_gate();
    s_live_n++;
    VK_LOG("[live] internal %u%% -> %u%% of 720p (screen targets %ux%u, display image %ux%u), split %s -> %s, "
           "upscaler %s: %u targets remade%s%s in %.0f ms\n",
           (was_q * 100u + 6u) / 12u, (q * 100u + 6u) / 12u, vk_res_px_x(s_res.gw), vk_res_px(s_res.gh), s_res.dw, s_res.dh,
           was_split ? "on" : "off", s_up.on ? "on" : "off",
           !s_up.on ? "none (no split)" : vk_postfx_upscaler_setting() == VK_UP_SET_AUTO ? (vk_dlss_active() ? "Auto: DLSS" : vk_live_tfsr_name(1)) :
           vk_postfx_upscaler() == 1 ? vk_live_tfsr_name(0) : vk_dlss_active() ? "DLSS" :
           vk_postfx_upscaler() == 2 ? "FSR 1 (DLSS unavailable)" : "FSR 1",
           nmade, nfail ? " (some FAILED: out of video memory?)" : "", disp_bad ? " (no display image!)" : "",
           ((double)clock() / (double)CLOCKS_PER_SEC - t0) * 1000.0);
}

/* rsx_vulkan_backend_present, after the engine's present: the frame boundary. */
/* PS3RECOMP_LIVE_TEST="<sec>:<NAME>=<value>|..." (test switch): the menu's change, made by itself
 * <sec> seconds after the first present -- a live change in a scripted run (in order, each once). */
static void vk_live_test(void)
{
    static const char* e = (const char*)1;
    static double t0;
    if (e == (const char*)1) e = getenv("PS3RECOMP_LIVE_TEST");
    if (!e || !*e) return;
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    const double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    if (t0 == 0.0) t0 = now;
    const double n = now - t0;
    if (n < strtod(e, NULL)) return;
    const char* c = strchr(e, ':');
    const char* q = c ? strchr(c, '=') : NULL;
    const char* end = e + strcspn(e, "|;");          /* '|' between entries (fast.ps1 -Extra splits at ';') */
    if (c && q && q < end) {
        char name[96], val[64];
        const size_t nl = (size_t)(q - c - 1), vl = (size_t)(end - q - 1);
        if (nl < sizeof name && vl < sizeof val) {
            memcpy(name, c + 1, nl); name[nl] = 0; memcpy(val, q + 1, vl); val[vl] = 0;
            const int live = ps3_setting_apply(name, val);   /* as the menu: the environment, then the applier */
            VK_LOG("[live] test: %.1f s, %s=%s (%s)\n", n, name, val, live ? "live" : "next start");
        }
    }
    e = *end ? end + 1 : end;
}

static void vk_live_tick(void)
{
    if (__builtin_expect(!__atomic_load_n(&s_live_req, __ATOMIC_ACQUIRE), 1)) return;
    __atomic_store_n(&s_live_req, 0, __ATOMIC_RELEASE);
    if (!s_vk.eng_active || !s_vk.device) return;
    if (s_tq.running && !t_tq_worker) vk_tq_sync();
    const int was = s_tq.direct;
    s_tq.direct = 1;                                /* record here, after the drain (vk_threaded_rec.h) */
    vk_batch_flush();
    if (pvkDeviceWaitIdle) pvkDeviceWaitIdle(s_vk.device);
    vk_live_rebuild();
    s_tq.direct = was;
}
