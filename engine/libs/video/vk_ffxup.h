/* [up] AMD FSR 3.1 / 4 upscaling through AMD's FSR API (vk_ffxup.cpp): the C side. Without the FidelityFX
 * SDK in deps/ (CMake: PS3RECOMP_FFXUP) the functions are stubs (vk_ffxup_wanted() is 0). Windows: AMD's signed
 * DLLs; Linux (fx2: a real option): libffx_fsr3_vk.so, built from AMD's MIT source by the normal build. */
#ifndef PS3RECOMP_VK_FFXUP_H
#define PS3RECOMP_VK_FFXUP_H
#include "vk_dlss.h"   /* vk_dlss_image: the same image description */
#include "vk_fsr_cam.h" /* (fx1) the camera / depth inputs FSR 2.2 gets too */
#ifdef __cplusplus
extern "C" {
#endif

/* (fx2) what the device got for AMD's FSR shaders (vk_ffxup_init's feats): the backend turns them on when FSR may run */
enum { VK_FFXUP_F16 = 1,          /* shaderFloat16 on */
       VK_FFXUP_I16 = 2,          /* shaderInt16 on */
       VK_FFXUP_DERIV = 4,        /* VK_KHR_compute_shader_derivatives' computeDerivativeGroupLinear on */
       VK_FFXUP_GPU_F16 = 8 };    /* the GPU offers shaderFloat16 (AMD's backend then picks its FP16 passes) */

int  vk_ffxup_wanted(void);           /* the FSR library beside the exe and not switched off (before vkCreateDevice) */
int  vk_ffxup_init(VkPhysicalDevice phys, VkDevice dev, PFN_vkGetDeviceProcAddr gdpa, unsigned feats);   /* after it: 1 = loaded */
int  vk_ffxup_ready(void);            /* loaded and not failed */
const char* vk_ffxup_why(void);       /* (fx2) why it is not ready (a short phrase for the log and the menu), NULL when ready */
const char* vk_ffxup_version(void);   /* the provider in use ("3.1.6", ...) once a frame ran, else NULL */
/* (fx2) the provider wanted: 3 = AMD's FSR 3.x, 4 = FSR 4.x, 0 = the newest this GPU + library offer (the old
 * behaviour). The next frame makes its context again when this changes. */
void vk_ffxup_want(int major);
int  vk_ffxup_has(int major);         /* (fx2) a provider of this major version is offered here (after init) */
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
