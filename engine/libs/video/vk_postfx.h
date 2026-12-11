/*
 * ps3recomp - Vulkan image quality: anti-aliasing, sharpening, anisotropic
 * filtering (vk_postfx.c)
 *
 * The game draws its frame into the backend's offscreen image (1280x720, the
 * guest's resolution); the present used to blit that straight into the window.
 * With this module the present first runs, on that image:
 *   AA       SMAA 1x (Jimenez et al., third_party/smaa, high preset, luma
 *            edges) or FXAA 3.11 (NVIDIA, third_party/fxaa, quality 29)
 *   upscale  when the window is larger than the frame (fullscreen on a
 *            1080p screen: 1.5x), AMD FidelityFX FSR 1 (third_party/ffx_fsr1):
 *            EASU to the window's size, then RCAS sharpening -- in place of
 *            the blit's bilinear stretch
 *   sharpen  at the frame's size (window = frame): AMD FidelityFX CAS
 *            (third_party/ffx_cas); upscaling: FSR's RCAS
 * and the sampler path raises anisotropic filtering on the guest's
 * linear-mipmapped samplers.
 *
 * Settings: environment variables at start, and the setters below at any time
 * from any thread (they take effect at the next present; a new anisotropy
 * level makes new samplers as textures are next bound):
 *   PS3RECOMP_AA=off|fxaa|smaa        default smaa
 *   PS3RECOMP_SHARPEN=0..1            CAS / RCAS sharpness, 0 = off; default 0.3
 *   PS3RECOMP_UPSCALE=fsr|cas|bilinear  a window larger than the frame: FSR 1
 *                                     (default), CAS's scaling form, or the
 *                                     plain bilinear blit
 *   PS3RECOMP_ANISO=1..16             default 16 (1 = the guest's filtering)
 *   PS3RECOMP_RENDER_SCALE=1|1.5|2|3  internal resolution, or 720p|1080p|1440p|4k
 *                                     (PS3_RES_SCALE as on Metal when unset): the
 *                                     backend draws the game's screen targets
 *                                     that much larger (rsx_vulkan_backend.c,
 *                                     [res]); read at start. A frame larger than
 *                                     the window is area-downsampled here.
 *   PS3RECOMP_POSTFX_PROF=1           log the passes' GPU time every 5 s
 * [aa] Not this module's, read at start by the backend: PS3RECOMP_MSAA=off|2|4|8
 * (the screen targets multisampled, vk_msaa.inc) and PS3RECOMP_ALPHA_AA=off|mip|
 * cov|on (the alpha test of thin cut-outs, rsx_fp_apply_alpha_aa).
 * All four at their "off" values (AA=off, SHARPEN=0, ANISO=1) give exactly
 * the old picture: the present blits the frame unchanged.
 */
#ifndef PS3RECOMP_VK_POSTFX_H
#define PS3RECOMP_VK_POSTFX_H

#include <stdint.h>
#include "vk_fsr_cam.h"   /* (fx1) the temporal FSRs' shared camera / depth inputs */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- settings (the overlay menu; any thread) ---------------------------- */
enum { VK_POSTFX_AA_OFF = 0, VK_POSTFX_AA_FXAA = 1, VK_POSTFX_AA_SMAA = 2 };
void  vk_postfx_set_aa(int mode);            /* VK_POSTFX_AA_* */
int   vk_postfx_aa(void);
void  vk_postfx_set_sharpen(float amount);   /* 0 (off) .. 1, clamped */
float vk_postfx_sharpen(void);
void  vk_postfx_set_aniso(int level);        /* 1 (off) .. 16, clamped; also to the device's limit */
int   vk_postfx_aniso(void);                 /* the level in effect (1 when the device has none) */
enum { VK_POSTFX_UP_FSR = 0, VK_POSTFX_UP_CAS = 1, VK_POSTFX_UP_BILINEAR = 2 };
void  vk_postfx_set_upscale(int mode);       /* VK_POSTFX_UP_* */
int   vk_postfx_upscale(void);
void  vk_postfx_set_render_scale(float s);   /* 1 .. 4 in twelfths: the next start's */
float vk_postfx_render_scale(void);          /* the scale in effect this session (1 = 720p; [up] 0.5 .. 4) */
/* [res] the backend: the setting read at start, and the scale it runs at. */
float vk_postfx_render_scale_wanted(void);
void  vk_postfx_render_scale_active(float s);
/* [up] PS3RECOMP_UPSCALE_MODE=off|ultra|quality|balanced|performance|<percent 50..100>
 * ([dlaa] native|dlaa|100: FSR 2 / DLSS as anti-aliasing only), vk_upscale.inc:
 * the game drawn at that share (77 / 67 / 59 / 50 %) of (ui1) the Internal
 * resolution (PS3RECOMP_UPSCALE_BASE=internal, this branch's default) or of
 * the window's height (=window, upstream's), the Upscaler up to the Internal
 * resolution's picture (or the window's, when larger) at the game's final
 * composite, the HUD and menus drawn after it at that size. Off (the default)
 * = PS3RECOMP_RENDER_SCALE as before. */
int   vk_postfx_upscale_mode(void);          /* the setting: 0 = off, else the percent */
void  vk_postfx_set_upscale_mode(int pct);
/* (ui1) the sizes the backend found at its init / last live change (the menu's "Now" lines): drawn at dw x dh,
 * the upscaler's output (the HUD's size) ow x oh; 0 = no split (ow, oh) / no Upscaler quality (all). */
void  vk_postfx_up_sizes(unsigned dw, unsigned dh, unsigned ow, unsigned oh);
int   vk_postfx_up_sizes_get(unsigned* dw, unsigned* dh, unsigned* ow, unsigned* oh);
/* (ui1) what ran at the last composite (vk_upscale.inc): 1 DLSS, 2 AMD's FSR 3.1 / 4, 3 FSR 2.2, 0 FSR 1 (the post
 * chain), -1 a linear stretch, -2 nothing yet (no split, or no composite since the start / the last change) */
void  vk_postfx_up_ran_set(int p);
int   vk_postfx_up_ran(void);
/* [up] the backend runs the post chain (AA, FSR / CAS) at the composite: the
 * present's own pass of a frame of the window's size is then nothing. */
void  vk_postfx_split_active(int on);
int   vk_postfx_split(void);
/* [wide] PS3RECOMP_ASPECT=16:9|auto|21:9|32:9|16:10|4:3|<w>:<h>|<w>x<h>|<ratio>, read
 * once at start (docs/WIDESCREEN.md). 16:9 or unset = the game's picture, the
 * old path exactly. auto = the shape of the screen (PS3RECOMP_VK_FULLSCREEN=1)
 * or of PS3RECOMP_VK_WINDOW_SIZE=<w>x<h> (windowed; without it the window is
 * the guest's 16:9). PS3_ASPECT (the Metal port's name) when it is unset.
 * ps3_aspect_wanted: 1 and the shape (reduced, num:den) when a picture other
 * than 16:9 is asked for; the first call decides and logs. The title's half
 * (the port's game_patches.cpp) widens its cameras and says what they see:
 * ps3_aspect_game_set(<width at the guest's height>, <guest height>), e.g.
 * 1680, 720 at 21:9. The backend renders wide only when both are there. */
int   ps3_aspect_wanted(unsigned* num, unsigned* den);
void  ps3_aspect_game_set(unsigned w, unsigned h);
int   ps3_aspect_game(unsigned* w, unsigned* h);   /* 1 + what the title said, else 0 */
/* [wide] the backend: the width / height ratio of its frame relative to 16:9
 * (1.3125 at 21:9, 1 = 16:9), for the menu's "now" line. */
void  vk_postfx_aspect_active(float k);
float vk_postfx_aspect_k(void);
/* By environment-variable name ("PS3RECOMP_AA", "PS3RECOMP_SHARPEN",
 * "PS3RECOMP_ANISO", "PS3RECOMP_RENDER_SCALE", "PS3RECOMP_UPSCALE") and its
 * text value, as the
 * variables take them. 0 on success, -1 for an unknown name or a bad value. */
int   vk_postfx_set(const char* name, const char* value);
/* The last measured GPU time of the post passes in ms (PS3RECOMP_POSTFX_PROF=1;
 * -1 when not measured). */
float vk_postfx_gpu_ms(void);
/* [menu-e] The F2 menu's "PS3 | YOURS" compare line: its x as a fraction of the window's
 * width, 0 = off. The post passes here (SMAA / FXAA, CAS and RCAS sharpening, FSR / CAS
 * upscaling: bilinear instead) and the backend's [light] tone pass (tone, clarity) leave
 * every pixel left of it as it came -- the PS3 look of those settings; the area downsample
 * of a frame larger than the window is not split (it is the resolution, not an effect).
 * Any thread; the next present takes it. */
void  vk_postfx_set_compare(float window_frac);
float vk_postfx_compare(void);
/* The backend, before vk_postfx_apply: the frame goes to [x0, x1) of a window win_w wide.
 * Returns the line as a fraction of the frame's width (0 = off) and keeps it for the post
 * passes; vk_postfx_compare_frac() gives the last one (the tone pass, one frame earlier). */
float vk_postfx_compare_frame(int x0, int x1, int win_w);
float vk_postfx_compare_frac(void);

/* ---- backend hooks (rsx_vulkan_backend.c) ------------------------------- */
#ifdef VK_VERSION_1_0
/* Before vkCreateDevice: the features to enable (samplerAnisotropy). */
void  vk_postfx_device_features(const VkPhysicalDeviceFeatures* have, VkPhysicalDeviceFeatures* want);
/* After vkCreateDevice. `cache` may be VK_NULL_HANDLE. 0 on success; on
 * failure the present keeps its plain blit. */
int   vk_postfx_init(VkInstance inst, VkPhysicalDevice phys, VkDevice dev,
                     PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
                     VkPipelineCache cache);
/* Before the device is destroyed (the device idle). */
void  vk_postfx_shutdown(void);
/* The anisotropy for a guest sampler (0 = off): the level set, but only for
 * a linear minification through mipmaps -- point, LUT and unmipped samplers
 * keep the guest's own filtering. */
float vk_postfx_sampler_aniso(int min_linear, int mip_present);
/* At present, recording into `cmd`: `src` (w x h, GENERAL, written by
 * earlier commands) through AA and sharpening for a window of dst_w x dst_h.
 * Returns 1 with *out (GENERAL, *out_w x *out_h) to blit into the window, or
 * 0 when nothing is on (or nothing can run): blit `src` as before. */
int   vk_postfx_apply(VkCommandBuffer cmd, VkImage src, VkImageView src_view, uint32_t w, uint32_t h,
                      uint32_t dst_w, uint32_t dst_h, VkImage* out, uint32_t* out_w, uint32_t* out_h);
/* [up] the same chain at the game's composite (vk_upscale.inc), while
 * vk_postfx_split_active(1) makes the present's call nothing. */
/* [up] Camera motion vectors (vk_motion.inc): from `depth` (a depth-aspect view at
 * w x h) and pc[28] = R (row-major 4x4), S, O, J (see vk_motion.inc) into an RG16F
 * image at w x h (*out_view). debug: PS3RECOMP_UP_MV_DEBUG's check replaces
 * `color` (RGBA8, w x h, GENERAL) with the warp error. 0 on success. */
int   vk_postfx_motion(VkCommandBuffer cmd, VkImageView depth, VkImage color, VkImageView color_view,
                       uint32_t w, uint32_t h, const float pc[28], int debug, VkImageView* out_view);
/* [up] FSR 2.2.1 (vk_fsr2.inc): colour, depth and vectors at rw x rh (views, GENERAL) up to
 * dw x dh. cam = (near, far, tan half-angle x, tan half-angle y, jitter x, jitter y in
 * render pixels). 1 with *out (RGBA8, GENERAL) on success, 0 when it cannot run. */
int   vk_postfx_upscaler(void);   /* [up] the upscaler in use: 0 FSR 1, 1 a temporal FSR, 2 DLSS (Auto resolved) */
/* [up] PS3RECOMP_UPSCALER as chosen: 0 FSR 1, 1 the temporal FSR (the old "fsr3": the platform's default), 2 DLSS, 3 Auto;
 * (fx2) 4 FSR 2.2 (fsr22), 5 AMD FSR 3.1 (fsr31), 6 AMD's newest: FSR 4 where offered (fsr4) */
enum { VK_UP_SET_FSR1 = 0, VK_UP_SET_TEMPORAL = 1, VK_UP_SET_DLSS = 2, VK_UP_SET_AUTO = 3,
       VK_UP_SET_FSR22 = 4, VK_UP_SET_FSR31 = 5, VK_UP_SET_FSR4 = 6, VK_UP_SET_LAST = 6 };
int   vk_postfx_upscaler_setting(void);
void  vk_postfx_set_upscaler(int u);   /* [live] the setting (VK_UP_SET_*), while the game runs */
enum { VK_UP_TFSR_22 = 0, VK_UP_TFSR_31 = 1, VK_UP_TFSR_NEWEST = 2 };
int   vk_postfx_temporal_fsr(void);    /* (fx2) the temporal FSR the setting asks for (VK_UP_TFSR_*) */
int   vk_postfx_set_named(const char* name, const char* value);   /* [live] parse + store one setting; 0 = taken */
VkImage vk_postfx_motion_image(void);   /* [up] vk_motion.inc: the RG16F vectors image */
/* [up] the temporal upscalers' reactive mask (vk_fsr2.inc) at rw x rh, R8 in GENERAL: characters from the
 * stencil, particles from the particle layer's alpha (`particles` may be 0). 1 with *img / *view. */
int   vk_postfx_reactive(VkCommandBuffer cmd, VkImageView stencil, VkImageView particles, uint32_t rw, uint32_t rh,
                         VkImage* img, VkImageView* view);
int   vk_postfx_fsr2(VkCommandBuffer cmd, VkImageView color, VkImageView depth, VkImageView mv, VkImageView react,
                     uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh, const vk_fsr_cam* cam,
                     VkImage* out, uint32_t* ow, uint32_t* oh);
int   vk_postfx_sharpen_after(VkCommandBuffer cmd, VkImage src, uint32_t w, uint32_t h, VkImage* out);
int   vk_postfx_apply_split(VkCommandBuffer cmd, VkImage src, VkImageView src_view, uint32_t w, uint32_t h,
                            uint32_t dst_w, uint32_t dst_h, VkImage* out, uint32_t* out_w, uint32_t* out_h);
#endif

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_VK_POSTFX_H */
