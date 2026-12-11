/* (fx3) AMD FSR 3 frame generation (FSR 3.1.6 frame interpolation + optical flow, AMD FSR SDK 2.4.0, MIT) through
 * AMD's FSR API, Vulkan: the C side of vk_fg.cpp. A separate option ("Frame generation" on the Graphics page,
 * PS3RECOMP_FRAMEGEN, default off), independent of the upscaler: it runs with Upscaler Off, FSR 1, FSR 2.2, FSR 3.1.
 * Linux: libffx_fg_vk.so beside the exe (tools/ffx_linux/build_ffx_fg_linux.py). Without the SDK at build time (or
 * on Windows, where AMD's signed DLLs are not used for it) the functions are stubs and the option says it is not here.
 *
 * The frame's inputs (vk_upscale.inc): at the title's composite, the scene depth and the camera motion vectors at the
 * render size with fx1's camera inputs (vk_fsr_cam_make) -> vk_fg_prepare. At the present (rsx_vulkan_backend.c): the
 * finished picture without the port's overlay -> vk_fg_generate: the frame between the last real one and this one. */
#ifndef PS3RECOMP_VK_FG_H
#define PS3RECOMP_VK_FG_H
#include "vk_dlss.h"    /* vk_dlss_image */
#include "vk_fsr_cam.h"
#ifdef __cplusplus
extern "C" {
#endif

int  vk_fg_wanted(void);       /* the library beside the exe and not switched off (asked before vkCreateDevice) */
int  vk_fg_init(VkPhysicalDevice phys, VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, unsigned feats);   /* VK_FFXUP_* feats */
int  vk_fg_ready(void);        /* loaded, not failed */
const char* vk_fg_why(void);   /* why not (a short phrase), NULL when ready */
/* At the composite: this frame's depth (render size) + vectors (render pixels, previous - current, no jitter) and the
 * camera inputs. Recorded into cmd. 1 = prepared (this frame may be generated at its present). */
int  vk_fg_prepare(VkCommandBuffer cmd, const vk_dlss_image* depth, const vk_dlss_image* mv, const vk_fsr_cam* cam);
/* At the present: the frame half way between the last generated-for frame and this one, from color (the picture as
 * shown, RGBA8 UNORM, GENERAL, transfer source) into out (storage RGBA8, GENERAL, the same size). 1 = out written. */
int  vk_fg_generate(VkCommandBuffer cmd, const vk_dlss_image* color, const vk_dlss_image* hudless, const vk_dlss_image* out);
/* (fg2) hudless: the same picture without the game's HUD (NULL: none); AMD interpolates it and puts color's HUD back on top */
void vk_fg_frame_skipped(void);   /* a present without a prepare before it: the next one starts afresh */
void vk_fg_release(void);         /* the context goes (option off / a size change) after this frame's submit; the library stays */
void vk_fg_after_submit(void);    /* the presenting thread, after each frame's submit: a release asked for is done now */
void vk_fg_shutdown(void);
void vk_fg_stats(unsigned* prepared, unsigned* generated, unsigned* failed);
/* (fg2) the last generate: AMD's frame id, the reset it asked, its id not the last + 1 (AMD resets then), prepares so far */
void vk_fg_last(unsigned long long* fid, int* reset, int* disjoint, unsigned* prepares);
/* (rsx_vulkan_backend.c, vk_fg_present.inc) the frames shown since the start: generated, real with a generated one before
 * it, real alone (frame generation on, no generated frame) -- the menu's "Now" line */
void vk_fg_counts(unsigned long long* gen, unsigned long long* real, unsigned long long* alone);

#ifdef __cplusplus
}
#endif
#endif
