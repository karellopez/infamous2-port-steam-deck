/* (fx1) The camera and depth inputs of the temporal FSR upscalers, made ONCE a frame by one helper
 * (vk_fsr_cam_make, vk_upscale.inc) and read by both consumers: the port's FSR 2.2.1 dispatcher
 * (vk_fsr2.inc) and AMD's FSR 3.1 through the FSR API (vk_ffxup.cpp). Before this, each path took its own
 * pieces from vk_upscale.inc (a float[6] for FSR 2.2, loose arguments for FSR 3.1) and made some of them
 * itself (each its own frame clock, both viewSpaceToMetersFactor 1).
 *
 * The conventions are AMD's (FSR 2 / FSR 3 docs, ffx_fsr2.cpp / ffx_fsr3upscaler.cpp):
 *   jitter      render pixels, the picture content's own shift, +y down the picture (AMD's sample puts
 *               (2 jx / w, -2 jy / h) into a +y-up projection). Ours: the clip-space offset of the viewport
 *               epilogue, x as is, y negated (the vertex stage flips y: rsx_shader_spirv.cpp setInvertY).
 *   near / far  the game's camera planes in its view-space units (10 / 1e6: centimetres); the depth is D3D-style
 *               [0, 1] (the title's GL projection through the RSX viewport's z scale 0.5 / offset 0.5, measured),
 *               not inverted, finite.
 *   meters      viewSpaceToMetersFactor: metres per view-space unit (FSR 3.1's depth rules are in metres).
 *   frame_ms    wall-clock milliseconds since the last temporal frame.
 *   vectors     render pixels, previous - current, without jitter, +y down the picture (vk_motion.inc; (fx1) with
 *               the y flip taken into account): scale 1 / render size for FSR 2.2's constants, (1, 1) through the API.
 *   (the units, the probes: vk_upscale.inc vk_fsr_cam_make, work/bench/NOTES.md "FSR depth / camera inputs (agent fx1)")
 * PS3RECOMP_FSR_DEPTH_FIX=0 gives every input exactly as before this round (fix = 0 in the struct). */
#ifndef PS3RECOMP_VK_FSR_CAM_H
#define PS3RECOMP_VK_FSR_CAM_H
#ifdef __cplusplus
extern "C" {
#endif

typedef struct vk_fsr_cam {
    float jitter[2];        /* render pixels, AMD's convention (above) */
    float near_z, far_z;    /* the camera's planes, view-space units */
    float tan_half[2];      /* tan of half the horizontal / vertical field of view */
    float fov_y;            /* radians, 2 atan(tan_half[1]) */
    float meters;           /* viewSpaceToMetersFactor (1.0 with the fix off) */
    float frame_ms;         /* frame time for the FSR API (the old CPU-clock value with the fix off) */
    float frame_s;          /* the same in seconds, clamped to [0, 1] (FSR 2.2's deltaTime; fix on only) */
    float pre_exposure;     /* 1: the game's LDR colour, no exposure */
    int   reset;            /* drop the history: a camera cut or a settings change */
    int   fix;              /* PS3RECOMP_FSR_DEPTH_FIX (default 1) */
} vk_fsr_cam;

#ifdef __cplusplus
}
#endif
#endif
