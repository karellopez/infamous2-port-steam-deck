/* [up] AMD FSR 3.1 / 4 upscaling through AMD's FSR API (vk_ffxup.cpp): the C side. Without the FidelityFX
 * SDK in deps/ (CMake: PS3RECOMP_FFXUP) or off Windows the functions are stubs (vk_ffxup_wanted() is 0). */
#ifndef PS3RECOMP_VK_FFXUP_H
#define PS3RECOMP_VK_FFXUP_H
#include "vk_dlss.h"   /* vk_dlss_image: the same image description */
#include "vk_fsr_cam.h" /* (fx1) the camera / depth inputs FSR 2.2 gets too */
#ifdef __cplusplus
extern "C" {
#endif

int  vk_ffxup_wanted(void);           /* AMD's DLLs beside the exe (before vkCreateDevice: fp16/wave64 features) */
int  vk_ffxup_init(VkPhysicalDevice phys, VkDevice dev, PFN_vkGetDeviceProcAddr gdpa);   /* after it: 1 = loaded */
int  vk_ffxup_ready(void);            /* loaded and not failed */
const char* vk_ffxup_version(void);   /* the provider in use ("FSR 3.1.6", ...) once a frame ran, else NULL */
/* One frame: colour/depth/vectors/reactive (may be NULL) at the render size, out (storage, GENERAL) at the
 * display size; (fx1) the camera / depth inputs (jitter in render pixels, near / far, vertical fov in radians,
 * metres a unit, frame time, reset) from vk_fsr_cam_make, the same set FSR 2.2 gets. 1 when out was written. */
int  vk_ffxup_evaluate(VkCommandBuffer cmd, const vk_dlss_image* color, const vk_dlss_image* depth,
                       const vk_dlss_image* mv, const vk_dlss_image* react, const vk_dlss_image* out,
                       const vk_fsr_cam* cam);
void vk_ffxup_shutdown(void);

#ifdef __cplusplus
}
#endif
#endif
