/* [up] AMD FidelityFX Super Resolution 2.2.1 (MIT, third_party/ffx_fsr2), included at the
 * end of vk_postfx.c after vk_motion.inc. upscale.md section 8 step 5.
 *
 * AMD's own runtime (ffx_fsr2.cpp + its Vulkan backend) needs shader blobs and
 * reflection made offline by a Windows-only compiler, so this file is a small
 * dispatcher of its own that follows ffx_fsr2.cpp: the same internal resources and
 * formats (fsr2Create's table), the same per-frame constants (fsr2Dispatch), the
 * same pass order and ping-pong, and AMD's GLSL passes unmodified, compiled at run
 * time with glslang (their #includes resolved from ffx_fsr2_glsl.h). The descriptor
 * layouts come from each compiled pass's SPIR-V (its set 1 bindings), and each
 * binding is filled from the pass's FSR2_BIND_* table below.
 *
 * Choices (AMD's names): no FP16 and no wave operations (SPIR-V 1.0, any Vulkan
 * device): FFX_HALF 0, SPD_NO_WAVE_OPERATIONS; LDR input (no HIGH_DYNAMIC_RANGE);
 * motion vectors at the render size, without jitter (vk_motion.inc); depth not
 * inverted and finite (the title's GL projection remapped to [0, 1] is the D3D
 * one); exposure: a 1x1 zero (Exposure() then uses 1); no reactive or
 * transparency mask yet (AMD's 1x1 zero defaults); sharpening through RCAS.
 *
 * Inputs: the composite's input colour at the internal size (vk_upscale.inc's
 * fixed copy), the scene depth bound at the composite, the vectors, and (fx1) the
 * camera / depth inputs both temporal FSRs share (vk_fsr_cam.h, made once a frame by
 * vk_upscale.inc's vk_fsr_cam_make): near, far, tan half-angles, the jitter in pixels,
 * viewSpaceToMetersFactor, the frame time, reset on a cut.
 * Output: an RGBA8 image of the window's 16:9 size, which the caller copies into
 * the HUD twin. */
#include "../../third_party/ffx_fsr2/ffx_fsr2_glsl.h"
#include "../../third_party/ffx_fsr2/ffx_fsr2_maximum_bias.h"

enum {   /* internal resources (ffx_fsr2.cpp fsr2Create) */
    F_PREP, F_RECON, F_DMV1, F_DMV2, F_DDEPTH, F_LOCK1, F_LOCK2, F_LOCK_LUMA, F_NEW_LOCKS,
    F_UP1, F_UP2, F_LUM, F_LHIST1, F_LHIST2, F_ATOMIC, F_DREACT, F_LANCZOS, F_DEF_REACT,
    F_MAXBIAS, F_DEF_EXPO, F_AUTO_EXPO, F_OUT, F_REACT, F_COUNT };
enum {   /* what a binding names, resolved per frame */
    X_PREP = F_COUNT, X_RECON, X_DMV_CUR, X_DMV_PREV, X_DDEPTH, X_LOCK_SRV, X_LOCK_UAV, X_LOCK_LUMA,
    X_NEW_LOCKS, X_UP_SRV, X_UP_UAV, X_LUM_ALL, X_LUM_MIP4, X_LUM_MIP5, X_LHIST_SRV, X_LHIST_UAV,
    X_ATOMIC, X_DREACT, X_LANCZOS, X_REACT, X_TCMASK, X_MAXBIAS, X_EXPO, X_AUTO_EXPO, X_OUT,
    X_IN_COLOR, X_IN_DEPTH, X_IN_MV, X_CB_FSR2, X_CB_SPD, X_CB_RCAS };
enum { FP_LUM, FP_RECON, FP_DCLIP, FP_LOCK, FP_ACCUM, FP_RCAS, FP_COUNT };

typedef struct { unsigned char binding, what; } fsr2_bind;
#define FB(b, w) { (unsigned char)(b), (unsigned char)(w) }
/* each pass's FSR2_BIND_* defines (ffx_fsr2_*_pass.glsl) */
static const fsr2_bind kFsr2LumB[]   = { FB(0, X_IN_COLOR), FB(1, X_ATOMIC), FB(2, X_LUM_MIP4), FB(3, X_LUM_MIP5),
                                         FB(4, X_AUTO_EXPO), FB(5, X_CB_FSR2), FB(6, X_CB_SPD) };
static const fsr2_bind kFsr2ReconB[] = { FB(0, X_IN_MV), FB(1, X_IN_DEPTH), FB(2, X_IN_COLOR), FB(3, X_EXPO),
                                         FB(4, X_LHIST_SRV), FB(5, X_RECON), FB(6, X_DMV_CUR), FB(7, X_DDEPTH),
                                         FB(8, X_PREP), FB(9, X_LHIST_UAV), FB(11, X_LOCK_LUMA), FB(12, X_CB_FSR2) };
static const fsr2_bind kFsr2DclipB[] = { FB(0, X_RECON), FB(1, X_DMV_CUR), FB(2, X_DDEPTH), FB(3, X_REACT),
                                         FB(4, X_TCMASK), FB(5, X_PREP), FB(6, X_DMV_PREV), FB(7, X_IN_MV),
                                         FB(8, X_IN_COLOR), FB(9, X_IN_DEPTH), FB(10, X_EXPO), FB(12, X_DREACT),
                                         FB(13, X_PREP), FB(14, X_CB_FSR2) };
static const fsr2_bind kFsr2LockB[]  = { FB(0, X_LOCK_LUMA), FB(1, X_NEW_LOCKS), FB(2, X_RECON), FB(3, X_CB_FSR2) };
static const fsr2_bind kFsr2AccumB[] = { FB(0, X_EXPO), FB(1, X_DREACT), FB(2, X_DMV_CUR), FB(3, X_UP_SRV),
                                         FB(4, X_LOCK_SRV), FB(6, X_PREP), FB(8, X_LANCZOS), FB(9, X_MAXBIAS),
                                         FB(10, X_LUM_ALL), FB(11, X_AUTO_EXPO), FB(12, X_LHIST_SRV),
                                         FB(13, X_UP_UAV), FB(14, X_LOCK_UAV), FB(15, X_OUT), FB(16, X_NEW_LOCKS),
                                         FB(17, X_LHIST_UAV), FB(18, X_CB_FSR2) };
static const fsr2_bind kFsr2RcasB[]  = { FB(0, X_EXPO), FB(1, X_UP_UAV), FB(2, X_OUT), FB(3, X_CB_FSR2), FB(4, X_CB_RCAS) };
static const struct { const char* file; const char* what; const fsr2_bind* b; unsigned nb; } kFsr2Pass[FP_COUNT] = {
    [FP_LUM]   = { "ffx_fsr2_compute_luminance_pyramid_pass.glsl", "FSR 2 luminance pyramid", kFsr2LumB, 7 },
    [FP_RECON] = { "ffx_fsr2_reconstruct_previous_depth_pass.glsl", "FSR 2 reconstruct", kFsr2ReconB, 12 },
    [FP_DCLIP] = { "ffx_fsr2_depth_clip_pass.glsl", "FSR 2 depth clip", kFsr2DclipB, 14 },
    [FP_LOCK]  = { "ffx_fsr2_lock_pass.glsl", "FSR 2 lock", kFsr2LockB, 4 },
    [FP_ACCUM] = { "ffx_fsr2_accumulate_pass.glsl", "FSR 2 accumulate", kFsr2AccumB, 17 },
    [FP_RCAS]  = { "ffx_fsr2_rcas_pass.glsl", "FSR 2 RCAS", kFsr2RcasB, 5 },
};
static const char kFsr2Defines[] =
    "#define FFX_GPU 1\n#define FFX_GLSL 1\n#define FFX_HALF 0\n#define SPD_NO_WAVE_OPERATIONS 1\n"
    "#define FFX_FSR2_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF 0\n"
    "#define FFX_FSR2_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF 0\n"
    "#define FFX_FSR2_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF 0\n"
    "#define FFX_FSR2_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF 0\n"
    "#define FFX_FSR2_OPTION_UPSAMPLE_USE_LANCZOS_TYPE 2\n"
    "#define FFX_FSR2_OPTION_REPROJECT_USE_LANCZOS_TYPE 1\n"
    "#define FFX_FSR2_OPTION_HDR_COLOR_INPUT 0\n"
    "#define FFX_FSR2_OPTION_LOW_RESOLUTION_MOTION_VECTORS 1\n"
    "#define FFX_FSR2_OPTION_JITTERED_MOTION_VECTORS 0\n"
    "#define FFX_FSR2_OPTION_INVERTED_DEPTH 0\n"
    "#define FFX_FSR2_OPTION_APPLY_SHARPENING 1\n";

typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view, mip4, mip5; VkFormat fmt; uint32_t w, h, mips; } fsr2_img;
typedef struct {   /* ffx_fsr2_private.h Fsr2Constants (std140 as written) */
    int32_t renderSize[2], maxRenderSize[2], displaySize[2], inputColorResourceDimensions[2], lumaMipDimensions[2];
    int32_t lumaMipLevelToUse, frameIndex;
    float deviceToViewDepth[4], jitterOffset[2], motionVectorScale[2], downscaleFactor[2], motionVectorJitterCancellation[2];
    float preExposure, previousFramePreExposure, tanHalfFOV, jitterPhaseCount, deltaTime, dynamicResChangeFactor,
          viewSpaceToMetersFactor, pad;
} fsr2_consts;

static struct {
    int tried, ok, luts_done, first;
    uint32_t rw, rh, dw, dh, frame_index, res_frame;
    fsr2_img im[F_COUNT];
    VkSampler samp[2];
    VkDescriptorSetLayout dsl0, dsl1[FP_COUNT];
    VkPipelineLayout pl[FP_COUNT];
    VkPipeline pipe[FP_COUNT];
    VkDescriptorPool pool;
    VkDescriptorSet set0, set1[FP_COUNT][2];
    struct { unsigned char binding; VkDescriptorType type; } refl[FP_COUNT][24];
    unsigned nrefl[FP_COUNT];
    VkBuffer ubo, staging; VkDeviceMemory ubo_mem, staging_mem;
    fsr2_consts c;
    double t_last;
    unsigned n;
} F2;

/* ---- the source: AMD's pass with the options after #version and its #includes resolved ---- */
typedef struct { char* p; size_t n, cap; int bad; } fsr2_buf;
static void fsr2_put(fsr2_buf* b, const char* s, size_t n)
{
    if (b->bad) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 65536;
        while (c < b->n + n + 1) c *= 2;
        char* q = (char*)realloc(b->p, c);
        if (!q) { b->bad = 1; return; }
        b->p = q; b->cap = c;
    }
    memcpy(b->p + b->n, s, n); b->n += n; b->p[b->n] = 0;
}
static int fsr2_src_index(const char* name, size_t len)
{
    for (int i = 0; i < FFX_FSR2_SOURCE_COUNT; i++)
        if (strlen(kFsr2Sources[i].name) == len && !memcmp(kFsr2Sources[i].name, name, len)) return i;
    return -1;
}
static void fsr2_expand(fsr2_buf* b, int idx, unsigned char* done, int top)
{
    if (done[idx]) return;     /* each header once (their own guards agree) */
    done[idx] = 1;
    fsr2_buf whole = { 0 };
    for (unsigned k = 0; k < kFsr2Sources[idx].n; k++) fsr2_put(&whole, kFsr2Sources[idx].parts[k], strlen(kFsr2Sources[idx].parts[k]));
    if (whole.bad || !whole.p) { b->bad = 1; free(whole.p); return; }
    const char* s = whole.p;
    while (*s) {
        const char* e = strchr(s, '\n');
        const size_t len = e ? (size_t)(e - s + 1) : strlen(s);
        const char* t = s;
        while (*t == ' ' || *t == '\t') t++;
        if (!strncmp(t, "#include", 8)) {
            const char* q0 = strchr(t, '"');
            const char* q1 = q0 ? strchr(q0 + 1, '"') : NULL;
            const int j = (q0 && q1) ? fsr2_src_index(q0 + 1, (size_t)(q1 - q0 - 1)) : -1;
            /* not shipped (ffx_fsr2_force16_*.h, only under FFX_HALF, which is 0 here): a comment, and
             * glslang still fails if a pass really needed it */
            static const char kMissing[] = "// (an #include this release does not ship)\n";
            if (j < 0) fsr2_put(b, kMissing, sizeof kMissing - 1);
            else fsr2_expand(b, j, done, 0);
        } else if (!strncmp(t, "#extension GL_GOOGLE_include_directive", 38)) {
            /* resolved here */
        } else {
            fsr2_put(b, s, len);
            if (top && !strncmp(t, "#version", 8)) fsr2_put(b, kFsr2Defines, strlen(kFsr2Defines));
        }
        s += len;
    }
    free(whole.p);
}

/* ---- the compiled pass's set 1 bindings (a small SPIR-V reflection) ---- */
static void fsr2_reflect(int pass, const uint32_t* w, uint32_t n)
{
    enum { MAXID = 1 << 16 };
    static uint32_t set[MAXID], bind[MAXID], ptr_to[MAXID], ptr_sc[MAXID], kind[MAXID], var_type[MAXID], var_sc[MAXID];
    static unsigned char has_set[MAXID], has_bind[MAXID], is_var[MAXID];
    memset(has_set, 0, sizeof has_set); memset(has_bind, 0, sizeof has_bind); memset(is_var, 0, sizeof is_var);
    memset(kind, 0, sizeof kind);
    F2.nrefl[pass] = 0;
    if (n < 5u || w[3] > (uint32_t)MAXID) { PFX_LOG("[up] %s: SPIR-V id bound %u too large to read\n", kFsr2Pass[pass].what, n >= 5u ? w[3] : 0u); return; }
    for (uint32_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xFFFFu, wc = w[i] >> 16;
        if (!wc) break;
        const uint32_t* a = w + i + 1;
        if (op == 71 && wc >= 4 && a[0] < MAXID) {                    /* OpDecorate */
            if (a[1] == 34) { set[a[0]] = a[2]; has_set[a[0]] = 1; }
            if (a[1] == 33) { bind[a[0]] = a[2]; has_bind[a[0]] = 1; }
        } else if (op == 32 && a[0] < MAXID) { ptr_sc[a[0]] = a[1]; ptr_to[a[0]] = a[2]; }   /* OpTypePointer */
        else if (op == 25 && a[0] < MAXID) kind[a[0]] = a[6] == 2 ? 2u : 1u;                /* OpTypeImage: storage / sampled */
        else if (op == 26 && a[0] < MAXID) kind[a[0]] = 3u;                                  /* OpTypeSampler */
        else if (op == 30 && a[0] < MAXID) kind[a[0]] = 4u;                                  /* OpTypeStruct */
        else if (op == 59 && a[1] < MAXID) { is_var[a[1]] = 1; var_type[a[1]] = a[0]; var_sc[a[1]] = a[2]; }   /* OpVariable */
        i += wc;
    }
    F2.nrefl[pass] = 0;
    for (uint32_t id = 0; id < MAXID; id++) {
        if (!is_var[id] || !has_set[id] || !has_bind[id] || set[id] != 1u) continue;
        const uint32_t t = var_type[id] < MAXID ? ptr_to[var_type[id]] : 0;
        const uint32_t k = t < MAXID ? kind[t] : 0;
        VkDescriptorType dt = k == 1 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : k == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                            : (k == 4 && var_sc[id] == 2u) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_MAX_ENUM;
        if (dt == VK_DESCRIPTOR_TYPE_MAX_ENUM || F2.nrefl[pass] >= 24u) continue;
        F2.refl[pass][F2.nrefl[pass]].binding = (unsigned char)bind[id];
        F2.refl[pass][F2.nrefl[pass]].type = dt;
        F2.nrefl[pass]++;
    }
}

static int fsr2_pipeline(int pass)
{
    fsr2_buf b = { 0 };
    unsigned char done[FFX_FSR2_SOURCE_COUNT];
    memset(done, 0, sizeof done);
    const int top = fsr2_src_index(kFsr2Pass[pass].file, strlen(kFsr2Pass[pass].file));
    if (top < 0) return -1;
    fsr2_expand(&b, top, done, 1);
    if (b.bad || !b.p) { free(b.p); return -1; }
    { const char* dump = getenv("PS3RECOMP_POSTFX_DUMP");
      if (dump && *dump) { char path[512]; snprintf(path, sizeof path, "%s/%s.comp", dump, kFsr2Pass[pass].file);
                           FILE* f = fopen(path, "wb"); if (f) { fwrite(b.p, 1, b.n, f); fclose(f); } } }
    const uint32_t cap = 1u << 19;
    uint32_t* spv = (uint32_t*)malloc(cap * 4u);
    char log[4096];
    uint32_t n = 0;
    const clock_t t0 = clock();
    const int rc = spv ? rsx_glsl_to_spirv(b.p, RSX_SHADER_STAGE_COMPUTE, spv, cap, &n, log, sizeof log) : -1;
    free(b.p);
    if (rc || !n) { PFX_LOG("[up] %s: compile failed: %s\n", kFsr2Pass[pass].what, spv ? log : "no memory"); free(spv); return -1; }
    fsr2_reflect(pass, spv, n);
    /* the set 1 layout: the bindings the pass declares, each one the table names */
    VkDescriptorSetLayoutBinding lb[24];
    for (unsigned i = 0; i < F2.nrefl[pass]; i++) {
        unsigned k = 0;
        while (k < kFsr2Pass[pass].nb && kFsr2Pass[pass].b[k].binding != F2.refl[pass][i].binding) k++;
        if (k == kFsr2Pass[pass].nb) {
            PFX_LOG("[up] %s: binding %u is not in the table\n", kFsr2Pass[pass].what, F2.refl[pass][i].binding);
            free(spv); return -1;
        }
        lb[i] = (VkDescriptorSetLayoutBinding){ F2.refl[pass][i].binding, F2.refl[pass][i].type, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    }
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = F2.nrefl[pass], .pBindings = lb };
    if (qvkCreateDescriptorSetLayout(P.dev, &lci, NULL, &F2.dsl1[pass]) != VK_SUCCESS) { free(spv); return -1; }
    VkDescriptorSetLayout sl[2] = { F2.dsl0, F2.dsl1[pass] };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = sl };
    if (qvkCreatePipelineLayout(P.dev, &plci, NULL, &F2.pl[pass]) != VK_SUCCESS) { free(spv); return -1; }
    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)n * 4u, .pCode = spv };
    VkShaderModule m = VK_NULL_HANDLE;
    const VkResult mr = qvkCreateShaderModule(P.dev, &smci, NULL, &m);
    free(spv);
    if (mr != VK_SUCCESS) return -1;
    VkComputePipelineCreateInfo cci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = m, .pName = "main" }, .layout = F2.pl[pass] };
    const VkResult pr = qvkCreateComputePipelines(P.dev, P.cache, 1, &cci, NULL, &F2.pipe[pass]);
    qvkDestroyShaderModule(P.dev, m, NULL);
    if (pr != VK_SUCCESS) { PFX_LOG("[up] %s: pipeline failed (%d)\n", kFsr2Pass[pass].what, (int)pr); return -1; }
    PFX_LOG("[up] %s: %u bindings, %u words, %.0f ms\n", kFsr2Pass[pass].what, F2.nrefl[pass], n,
            (double)(clock() - t0) * 1000.0 / (double)CLOCKS_PER_SEC);
    return 0;
}

/* ---- resources ---- */
static int fsr2_buffer(VkBuffer* b, VkDeviceMemory* m, VkDeviceSize size, VkBufferUsageFlags use, VkMemoryPropertyFlags want)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = use,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (qvkCreateBuffer(P.dev, &bci, NULL, b) != VK_SUCCESS) return -1;
    VkMemoryRequirements req;
    qvkGetBufferMemoryRequirements(P.dev, *b, &req);
    uint32_t type;
    if (pfx_memtype(req.memoryTypeBits, want, &type)) return -1;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type };
    if (qvkAllocateMemory(P.dev, &mai, NULL, m) != VK_SUCCESS) return -1;
    return qvkBindBufferMemory(P.dev, *b, *m, 0) == VK_SUCCESS ? 0 : -1;
}
static VkImageView fsr2_view(VkImage img, VkFormat fmt, uint32_t mip, uint32_t count)
{
    VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, mip, count, 0, 1 } };
    VkImageView v = VK_NULL_HANDLE;
    return qvkCreateImageView(P.dev, &vci, NULL, &v) == VK_SUCCESS ? v : VK_NULL_HANDLE;
}
static int fsr2_image(int id, VkFormat fmt, uint32_t w, uint32_t h, uint32_t mips, int storage)
{
    fsr2_img* im = &F2.im[id];
    VkFormatProperties fp;
    qvkGetPhysicalDeviceFormatProperties(P.phys, fmt, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | (storage ? VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT : 0);
    if ((fp.optimalTilingFeatures & need) != need) { PFX_LOG("[up] FSR 2: format %d lacks %s\n", (int)fmt, storage ? "storage" : "sampling"); return -1; }
    VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
        .extent = { w, h, 1 }, .mipLevels = mips, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (qvkCreateImage(P.dev, &ici, NULL, &im->img) != VK_SUCCESS) return -1;
    VkMemoryRequirements req;
    qvkGetImageMemoryRequirements(P.dev, im->img, &req);
    uint32_t type;
    if (pfx_memtype(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) && pfx_memtype(req.memoryTypeBits, 0, &type)) return -1;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type };
    if (qvkAllocateMemory(P.dev, &mai, NULL, &im->mem) != VK_SUCCESS || qvkBindImageMemory(P.dev, im->img, im->mem, 0) != VK_SUCCESS) return -1;
    if (!(im->view = fsr2_view(im->img, fmt, 0, mips))) return -1;
    im->fmt = fmt; im->w = w; im->h = h; im->mips = mips;
    return 0;
}
static void fsr2_free_images(void)
{
    for (int i = 0; i < F_COUNT; i++) {
        fsr2_img* im = &F2.im[i];
        if (im->mip4) qvkDestroyImageView(P.dev, im->mip4, NULL);
        if (im->mip5) qvkDestroyImageView(P.dev, im->mip5, NULL);
        if (im->view) qvkDestroyImageView(P.dev, im->view, NULL);
        if (im->img)  qvkDestroyImage(P.dev, im->img, NULL);
        if (im->mem)  qvkFreeMemory(P.dev, im->mem, NULL);
        memset(im, 0, sizeof *im);
    }
}
static int fsr2_images(uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh)
{
    uint32_t lw = rw / 2u, lh = rh / 2u, lm = 1;
    while ((lw >> lm) || (lh >> lm)) lm++;                 /* the full chain of the half-size luminance */
    if (fsr2_image(F_PREP, VK_FORMAT_R16G16B16A16_SFLOAT, rw, rh, 1, 1) ||
        fsr2_image(F_RECON, VK_FORMAT_R32_UINT, rw, rh, 1, 1) ||
        fsr2_image(F_DMV1, VK_FORMAT_R16G16_SFLOAT, rw, rh, 1, 1) || fsr2_image(F_DMV2, VK_FORMAT_R16G16_SFLOAT, rw, rh, 1, 1) ||
        fsr2_image(F_DDEPTH, VK_FORMAT_R32_SFLOAT, rw, rh, 1, 1) ||
        fsr2_image(F_LOCK1, VK_FORMAT_R16G16_SFLOAT, dw, dh, 1, 1) || fsr2_image(F_LOCK2, VK_FORMAT_R16G16_SFLOAT, dw, dh, 1, 1) ||
        fsr2_image(F_LOCK_LUMA, VK_FORMAT_R16_SFLOAT, rw, rh, 1, 1) ||
        fsr2_image(F_NEW_LOCKS, VK_FORMAT_R8_UNORM, dw, dh, 1, 1) ||
        fsr2_image(F_UP1, VK_FORMAT_R16G16B16A16_SFLOAT, dw, dh, 1, 1) || fsr2_image(F_UP2, VK_FORMAT_R16G16B16A16_SFLOAT, dw, dh, 1, 1) ||
        fsr2_image(F_LUM, VK_FORMAT_R16_SFLOAT, lw, lh, lm, 1) ||
        fsr2_image(F_LHIST1, VK_FORMAT_R8G8B8A8_UNORM, dw, dh, 1, 1) || fsr2_image(F_LHIST2, VK_FORMAT_R8G8B8A8_UNORM, dw, dh, 1, 1) ||
        fsr2_image(F_ATOMIC, VK_FORMAT_R32_UINT, 1, 1, 1, 1) ||
        fsr2_image(F_DREACT, VK_FORMAT_R8G8_UNORM, rw, rh, 1, 1) ||
        fsr2_image(F_LANCZOS, VK_FORMAT_R16_SNORM, 128, 1, 1, 0) ||
        fsr2_image(F_DEF_REACT, VK_FORMAT_R8_UNORM, 1, 1, 1, 0) ||
        fsr2_image(F_MAXBIAS, VK_FORMAT_R16_SNORM, 16, 16, 1, 0) ||
        fsr2_image(F_DEF_EXPO, VK_FORMAT_R32G32_SFLOAT, 1, 1, 1, 0) ||
        fsr2_image(F_AUTO_EXPO, VK_FORMAT_R32G32_SFLOAT, 1, 1, 1, 1) ||
        fsr2_image(F_OUT, VK_FORMAT_R8G8B8A8_UNORM, dw, dh, 1, 1) ||
        fsr2_image(F_REACT, VK_FORMAT_R8_UNORM, rw, rh, 1, 1)) return -1;
    if (lm <= 5u) { PFX_LOG("[up] FSR 2: the internal size is too small (%u mips)\n", lm); return -1; }
    if (!(F2.im[F_LUM].mip4 = fsr2_view(F2.im[F_LUM].img, VK_FORMAT_R16_SFLOAT, 4, 1)) ||
        !(F2.im[F_LUM].mip5 = fsr2_view(F2.im[F_LUM].img, VK_FORMAT_R16_SFLOAT, 5, 1))) return -1;
    F2.rw = rw; F2.rh = rh; F2.dw = dw; F2.dh = dh;
    return 0;
}

static float fsr2_lanczos2(float x)
{
    const float pi = 3.14159265358979f;
    if (x == 0.0f) return 1.0f;
    return (sinf(pi * x) / (pi * x)) * (sinf(0.5f * pi * x) / (0.5f * pi * x));
}

static int fsr2_init(void)
{
    if (F2.tried) return F2.ok;
    F2.tried = 1;
    if (!P.ok) return 0;
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 16.0f };
    if (qvkCreateSampler(P.dev, &sci, NULL, &F2.samp[0]) != VK_SUCCESS) return 0;
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR; sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    if (qvkCreateSampler(P.dev, &sci, NULL, &F2.samp[1]) != VK_SUCCESS) return 0;
    VkDescriptorSetLayoutBinding sb[2] = {
        { 0, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &F2.samp[0] },
        { 1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &F2.samp[1] } };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = sb };
    if (qvkCreateDescriptorSetLayout(P.dev, &lci, NULL, &F2.dsl0) != VK_SUCCESS) return 0;
    for (int p = 0; p < FP_COUNT; p++) if (fsr2_pipeline(p)) return 0;
    VkDescriptorPoolSize ps[4] = { { VK_DESCRIPTOR_TYPE_SAMPLER, 2 }, { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2 * FP_COUNT * 16 },
                                   { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * FP_COUNT * 8 }, { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * FP_COUNT * 2 } };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                        .maxSets = 1 + 2 * FP_COUNT, .poolSizeCount = 4, .pPoolSizes = ps };
    if (qvkCreateDescriptorPool(P.dev, &dpci, NULL, &F2.pool) != VK_SUCCESS) return 0;
    VkDescriptorSetLayout l[1 + 2 * FP_COUNT];
    VkDescriptorSet s[1 + 2 * FP_COUNT];
    l[0] = F2.dsl0;
    for (int p = 0; p < FP_COUNT; p++) l[1 + 2 * p] = l[2 + 2 * p] = F2.dsl1[p];
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = F2.pool,
                                        .descriptorSetCount = 1 + 2 * FP_COUNT, .pSetLayouts = l };
    if (qvkAllocateDescriptorSets(P.dev, &dai, s) != VK_SUCCESS) return 0;
    F2.set0 = s[0];
    for (int p = 0; p < FP_COUNT; p++) { F2.set1[p][0] = s[1 + 2 * p]; F2.set1[p][1] = s[2 + 2 * p]; }
    if (fsr2_buffer(&F2.ubo, &F2.ubo_mem, 1024, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
        fsr2_buffer(&F2.ubo, &F2.ubo_mem, 1024, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0)) return 0;
    /* the lookup tables (ffx_fsr2.cpp fsr2Create): Lanczos 2 (128 x R16_SNORM) and the maximum bias (16 x 16) */
    if (fsr2_buffer(&F2.staging, &F2.staging_mem, 1024, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return 0;
    int16_t* map = NULL;
    if (qvkMapMemory(P.dev, F2.staging_mem, 0, 1024, 0, (void**)&map) != VK_SUCCESS) return 0;
    for (uint32_t i = 0; i < 128u; i++) map[i] = (int16_t)roundf(fsr2_lanczos2(2.0f * (float)i / 127.0f) * 32767.0f);
    for (uint32_t i = 0; i < 256u; i++) map[128 + i] = (int16_t)roundf(ffxFsr2MaximumBias[i] / 2.0f * 32767.0f);
    qvkUnmapMemory(P.dev, F2.staging_mem);
    F2.ok = 1;
    PFX_LOG("[up] FSR 2.2.1 ready (6 compute passes, compiled here)\n");
    return 1;
}

/* GENERAL from UNDEFINED, every image (once) */
static void fsr2_layouts(VkCommandBuffer cmd)
{
    for (int i = 0; i < F_COUNT; i++) {
        VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = F2.im[i].img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, F2.im[i].mips, 0, 1 } };
        qvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    }
}
static void fsr2_clear(VkCommandBuffer cmd, int id, float r, float g)
{
    VkClearColorValue v;
    memset(&v, 0, sizeof v);
    v.float32[0] = r; v.float32[1] = g;
    if (F2.im[id].fmt == VK_FORMAT_R32_UINT) { memset(&v, 0, sizeof v); }
    const VkImageSubresourceRange sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, F2.im[id].mips, 0, 1 };
    qvkCmdClearColorImage(cmd, F2.im[id].img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &sr);
}

static struct { int tried; unsigned bits; float value, fx; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe;
                VkDescriptorPool pool; VkDescriptorSet set; pfx_image img; unsigned n; VkImageView on; } F2R;   /* [up] vk_postfx_reactive */
/* the image a binding names this frame */
static VkImageView fsr2_resolve(int what, int odd, VkImageView in_color, VkImageView in_depth, VkImageView in_mv)
{
    switch (what) {
    case X_PREP: return F2.im[F_PREP].view;        case X_RECON: return F2.im[F_RECON].view;
    case X_DMV_CUR: return F2.im[odd ? F_DMV2 : F_DMV1].view;
    case X_DMV_PREV: return F2.im[odd ? F_DMV1 : F_DMV2].view;
    case X_DDEPTH: return F2.im[F_DDEPTH].view;
    case X_LOCK_SRV: return F2.im[odd ? F_LOCK2 : F_LOCK1].view;
    case X_LOCK_UAV: return F2.im[odd ? F_LOCK1 : F_LOCK2].view;
    case X_LOCK_LUMA: return F2.im[F_LOCK_LUMA].view; case X_NEW_LOCKS: return F2.im[F_NEW_LOCKS].view;
    case X_UP_SRV: return F2.im[odd ? F_UP2 : F_UP1].view;
    case X_UP_UAV: return F2.im[odd ? F_UP1 : F_UP2].view;
    case X_LUM_ALL: return F2.im[F_LUM].view; case X_LUM_MIP4: return F2.im[F_LUM].mip4; case X_LUM_MIP5: return F2.im[F_LUM].mip5;
    case X_LHIST_SRV: return F2.im[odd ? F_LHIST2 : F_LHIST1].view;
    case X_LHIST_UAV: return F2.im[odd ? F_LHIST1 : F_LHIST2].view;
    case X_ATOMIC: return F2.im[F_ATOMIC].view;    case X_DREACT: return F2.im[F_DREACT].view;
    case X_LANCZOS: return F2.im[F_LANCZOS].view;  case X_MAXBIAS: return F2.im[F_MAXBIAS].view;
    case X_REACT: return F2R.on ? F2R.on : F2.im[F_DEF_REACT].view;   /* [up] vk_postfx_reactive's mask */
    case X_TCMASK: return F2.im[F_DEF_REACT].view;
    case X_EXPO: return F2.im[F_DEF_EXPO].view;    case X_AUTO_EXPO: return F2.im[F_AUTO_EXPO].view;
    case X_OUT: return F2.im[F_OUT].view;
    case X_IN_COLOR: return in_color; case X_IN_DEPTH: return in_depth; case X_IN_MV: return in_mv;
    default: return VK_NULL_HANDLE;
    }
}
static void fsr2_write_set(int pass, int odd, VkImageView in_color, VkImageView in_depth, VkImageView in_mv)
{
    VkWriteDescriptorSet w[24];
    VkDescriptorImageInfo ii[24];
    VkDescriptorBufferInfo bi[24];
    const VkDescriptorSet set = F2.set1[pass][odd];
    for (unsigned i = 0; i < F2.nrefl[pass]; i++) {
        unsigned k = 0;
        while (kFsr2Pass[pass].b[k].binding != F2.refl[pass][i].binding) k++;
        const int what = kFsr2Pass[pass].b[k].what;
        w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                       .dstBinding = F2.refl[pass][i].binding, .descriptorCount = 1,
                                       .descriptorType = F2.refl[pass][i].type };
        if (F2.refl[pass][i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            bi[i] = (VkDescriptorBufferInfo){ F2.ubo, what == X_CB_FSR2 ? 0u : what == X_CB_SPD ? 256u : 512u,
                                              what == X_CB_FSR2 ? sizeof(fsr2_consts) : 32u };
            w[i].pBufferInfo = &bi[i];
        } else {
            ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, fsr2_resolve(what, odd, in_color, in_depth, in_mv), VK_IMAGE_LAYOUT_GENERAL };
            w[i].pImageInfo = &ii[i];
        }
    }
    qvkUpdateDescriptorSets(P.dev, F2.nrefl[pass], w, 0, NULL);
}
static void fsr2_dispatch(VkCommandBuffer cmd, int pass, int odd, uint32_t gx, uint32_t gy)
{
    pfx_barrier(cmd);
    qvkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, F2.pipe[pass]);
    VkDescriptorSet sets[2] = { F2.set0, F2.set1[pass][odd] };
    qvkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, F2.pl[pass], 0, 2, sets, 0, NULL);
    qvkCmdDispatch(cmd, gx, gy, 1);
}
static uint32_t fsr2_f32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static uint32_t fsr2_f16(float f)   /* the RCAS constant's half (round to nearest, normal range) */
{
    uint32_t x = fsr2_f32(f);
    const uint32_t s = (x >> 16) & 0x8000u;
    int e = (int)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return s;
    if (e >= 31) return s | 0x7C00u;
    m += 0x1000u;
    if (m & 0x800000u) { m = 0; e++; }
    return s | ((uint32_t)e << 10) | (m >> 13);
}

/* PS3RECOMP_UP_FSR2_DEBUG=<n> (a check): FSR 2's output replaced by one of its internal images
 * (scaled to the window, grey unless said): 1 depth clip (prepared colour .w: white = history kept,
 * black = disoccluded), 2 dilated reactive masks (r, g), 3 lock status (r = lifetime, g = luma),
 * 4 dilated vectors (0.5 + v / 8 px), 5 dilated depth (x 50), 6 accumulated colour before RCAS,
 * 7 the input colour. */
static const char kFsr2DbgCS[] =
    "#version 450\n"
    "#extension GL_EXT_samplerless_texture_functions : require\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform texture2D src;\n"
    "layout(set = 0, binding = 1, rgba8) writeonly uniform image2D dst;\n"
    "layout(push_constant) uniform PC { ivec4 m; vec4 k; } pc;\n"
    "void main() {\n"
    "    ivec2 o = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (o.x >= pc.m.z || o.y >= pc.m.w) return;\n"
    "    ivec2 sz = textureSize(src, 0);\n"
    "    vec4 v = texelFetch(src, ivec2(vec2(o) * vec2(sz) / vec2(pc.m.zw)), 0);\n"
    "    vec4 r;\n"
    "    if (pc.m.x == 0) r = vec4(v.www * pc.k.x, 1.0);\n"
    "    else if (pc.m.x == 1) r = vec4(v.xy * pc.k.x, 0.0, 1.0);\n"
    "    else if (pc.m.x == 2) r = vec4(0.5 + v.xy * pc.k.x, 0.5, 1.0);\n"
    "    else if (pc.m.x == 3) r = vec4(v.xxx * pc.k.x, 1.0);\n"
    "    else r = vec4(v.rgb * pc.k.x, 1.0);\n"
    "    imageStore(dst, o, clamp(r, 0.0, 1.0));\n"
    "}\n";
static struct { int tried, mode; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe; VkDescriptorPool pool; VkDescriptorSet set; } F2D;
static void fsr2_debug(VkCommandBuffer cmd, int odd, VkImageView in_color)
{
    if (!F2D.tried) {
        F2D.tried = 1;
        const char* e = getenv("PS3RECOMP_UP_FSR2_DEBUG");
        F2D.mode = e ? atoi(e) : 0;
        if (F2D.mode <= 0) return;
        static uint32_t spv[1u << 14];
        uint32_t n = 0; char log[1024];
        if (rsx_glsl_to_spirv(kFsr2DbgCS, RSX_SHADER_STAGE_COMPUTE, spv, 1u << 14, &n, log, sizeof log) || !n) {
            PFX_LOG("[up] FSR 2 debug shader: %s\n", log); F2D.mode = 0; return; }
        VkDescriptorSetLayoutBinding b[2] = { { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
                                              { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } };
        VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b };
        VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 32 };
        VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 } };
        VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps };
        if (qvkCreateDescriptorSetLayout(P.dev, &lci, NULL, &F2D.dsl) != VK_SUCCESS) { F2D.mode = 0; return; }
        VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                            .pSetLayouts = &F2D.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
        VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)n * 4u, .pCode = spv };
        VkShaderModule m = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1, .pSetLayouts = &F2D.dsl };
        if (qvkCreatePipelineLayout(P.dev, &plci, NULL, &F2D.pl) != VK_SUCCESS ||
            qvkCreateDescriptorPool(P.dev, &dpci, NULL, &F2D.pool) != VK_SUCCESS ||
            qvkCreateShaderModule(P.dev, &smci, NULL, &m) != VK_SUCCESS) { F2D.mode = 0; return; }
        dai.descriptorPool = F2D.pool;
        VkComputePipelineCreateInfo cci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" },
            .layout = F2D.pl };
        const VkResult r = qvkCreateComputePipelines(P.dev, P.cache, 1, &cci, NULL, &F2D.pipe);
        qvkDestroyShaderModule(P.dev, m, NULL);
        if (r != VK_SUCCESS || qvkAllocateDescriptorSets(P.dev, &dai, &F2D.set) != VK_SUCCESS) { F2D.mode = 0; return; }
        PFX_LOG("[up] FSR 2 debug view %d (PS3RECOMP_UP_FSR2_DEBUG)\n", F2D.mode);
    }
    if (F2D.mode <= 0) return;
    VkImageView v = VK_NULL_HANDLE; int ch = 4; float k = 1.0f;
    switch (F2D.mode) {
    case 1: v = F2.im[F_PREP].view; ch = 0; break;
    case 2: v = F2.im[F_DREACT].view; ch = 1; break;
    case 3: v = F2.im[odd ? F_LOCK1 : F_LOCK2].view; ch = 1; break;
    case 4: v = F2.im[odd ? F_DMV2 : F_DMV1].view; ch = 2; k = 1.0f / 8.0f; break;
    case 5: v = F2.im[F_DDEPTH].view; ch = 3; k = 50.0f; break;
    case 6: v = F2.im[odd ? F_UP1 : F_UP2].view; break;
    case 8: v = F2R.on ? F2R.on : F2.im[F_DEF_REACT].view; ch = 3; break;   /* the reactive mask (vk_postfx_reactive) */
    default: v = in_color; break;
    }
    if (ch == 2) k = (float)F2.rw / 8.0f;   /* the dilated vectors are in UV: back to pixels */
    VkDescriptorImageInfo ii[2] = { { VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL }, { VK_NULL_HANDLE, F2.im[F_OUT].view, VK_IMAGE_LAYOUT_GENERAL } };
    VkWriteDescriptorSet w[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = F2D.set, .dstBinding = 0, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = F2D.set, .dstBinding = 1, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &ii[1] } };
    qvkUpdateDescriptorSets(P.dev, 2, w, 0, NULL);
    struct { int32_t m[4]; float k[4]; } pc = { { ch, 0, (int32_t)F2.dw, (int32_t)F2.dh }, { k, 0, 0, 0 } };
    pfx_barrier(cmd);
    qvkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, F2D.pipe);
    qvkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, F2D.pl, 0, 1, &F2D.set, 0, NULL);
    qvkCmdPushConstants(cmd, F2D.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    qvkCmdDispatch(cmd, (F2.dw + 7u) / 8u, (F2.dh + 7u) / 8u, 1);
}

/* [up] The temporal upscalers' reactive mask (FSR 2's reactive input, DLSS's "bias current colour"
 * mask): where this frame's colour must win over the history because the camera-only vectors are
 * wrong there. The game has no per-object motion (no velocity pass; characters are skinned on the
 * SPU), so everything that moves on its own gets the camera's vector and would trail:
 *   - characters (Cole, people, enemies): stencil bits the G-buffer draws write (bits 5-7 a material
 *     class, write mask 0xE0; bit 7 = characters, checked with PS3RECOMP_UP_FSR2_DEBUG=8);
 *   - particles, smoke, fire, Cole's lightning: the 512x288 particle layer the composite blends in
 *     (scene x (1 - a) + particles), its alpha.
 * PS3RECOMP_UP_FSR2_REACT=<bits>,<value> (default 0x80,0.6; 0 = no character mask) and
 * PS3RECOMP_UP_REACT_FX=<scale> (default 1; 0 = no particle mask), clamped at 0.9 as AMD advises.
 * Read at the composite, before the game clears depth and stencil. */
static const char kFsr2ReactCS[] =
    "#version 450\n"
    "#extension GL_EXT_samplerless_texture_functions : require\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform utexture2D st;\n"
    "layout(set = 0, binding = 1, r8) writeonly uniform image2D outm;\n"
    "layout(set = 0, binding = 2) uniform sampler2D fx;\n"
    "layout(push_constant) uniform PC { uvec4 m; vec4 k; } pc;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (p.x >= int(pc.m.z) || p.y >= int(pc.m.w)) return;\n"
    "    uint s = texelFetch(st, p, 0).r;\n"
    "    float r = (s & pc.m.x) != 0u ? pc.k.x : 0.0;\n"
    "    if (pc.m.y != 0u) r = max(r, textureLod(fx, (vec2(p) + 0.5) / vec2(pc.m.zw), 0.0).a * pc.k.y);\n"
    "    imageStore(outm, p, vec4(min(r, 0.9)));\n"
    "}\n";
static int react_init(void)
{
    if (F2R.tried) return F2R.pipe != VK_NULL_HANDLE;
    F2R.tried = 1;
    const char* e = getenv("PS3RECOMP_UP_FSR2_REACT");
    F2R.bits = 0x80u; F2R.value = 0.6f; F2R.fx = 1.0f;
    if (e && *e) { char* q; F2R.bits = (unsigned)strtoul(e, &q, 0); if (*q == ',') F2R.value = strtof(q + 1, NULL); }
    const char* f = getenv("PS3RECOMP_UP_REACT_FX");
    if (f && *f) F2R.fx = strtof(f, NULL);
    if (!F2R.bits && F2R.fx <= 0.0f) { PFX_LOG("[up] reactive mask off (PS3RECOMP_UP_FSR2_REACT=0, PS3RECOMP_UP_REACT_FX=0)\n"); return 0; }
    static uint32_t spv[1u << 13];
    uint32_t n = 0; char log[1024];
    if (rsx_glsl_to_spirv(kFsr2ReactCS, RSX_SHADER_STAGE_COMPUTE, spv, 1u << 13, &n, log, sizeof log) || !n) {
        PFX_LOG("[up] reactive mask shader: %s\n", log); return 0; }
    VkDescriptorSetLayoutBinding b[3] = { { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
                                          { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
                                          { 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 32 };
    VkDescriptorPoolSize ps[3] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 },
                                   { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 } };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)n * 4u, .pCode = spv };
    VkShaderModule m = VK_NULL_HANDLE;
    if (qvkCreateDescriptorSetLayout(P.dev, &lci, NULL, &F2R.dsl) != VK_SUCCESS) return 0;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                        .pSetLayouts = &F2R.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (qvkCreatePipelineLayout(P.dev, &plci, NULL, &F2R.pl) != VK_SUCCESS ||
        qvkCreateDescriptorPool(P.dev, &dpci, NULL, &F2R.pool) != VK_SUCCESS ||
        qvkCreateShaderModule(P.dev, &smci, NULL, &m) != VK_SUCCESS) return 0;
    VkComputePipelineCreateInfo cci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" },
        .layout = F2R.pl };
    const VkResult r = qvkCreateComputePipelines(P.dev, P.cache, 1, &cci, NULL, &F2R.pipe);
    qvkDestroyShaderModule(P.dev, m, NULL);
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = F2R.pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &F2R.dsl };
    if (r != VK_SUCCESS || qvkAllocateDescriptorSets(P.dev, &dai, &F2R.set) != VK_SUCCESS) {
        if (F2R.pipe) qvkDestroyPipeline(P.dev, F2R.pipe, NULL);
        F2R.pipe = VK_NULL_HANDLE; return 0; }
    PFX_LOG("[up] reactive mask: characters (stencil 0x%02X) %.2f, particle layer x %.2f (PS3RECOMP_UP_FSR2_REACT, PS3RECOMP_UP_REACT_FX)\n",
            F2R.bits, (double)F2R.value, (double)F2R.fx);
    return 1;
}
int vk_postfx_reactive(VkCommandBuffer cmd, VkImageView stencil, VkImageView particles, uint32_t rw, uint32_t rh,
                       VkImage* img, VkImageView* view)
{
    *img = VK_NULL_HANDLE; *view = VK_NULL_HANDLE;
    if (!P.ok || !stencil || !react_init()) return 0;
    if (F2R.img.w != rw || F2R.img.h != rh) {
        qvkDeviceWaitIdle(P.dev);
        pfx_image_destroy(&F2R.img);
        if (pfx_image_make(&F2R.img, VK_FORMAT_R8_UNORM, rw, rh,
                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_NULL_HANDLE)) return 0;
        pfx_to_general(cmd, F2R.img.img);
    }
    const int fx = particles && F2R.fx > 0.0f;
    VkDescriptorImageInfo ii[3] = { { VK_NULL_HANDLE, stencil, VK_IMAGE_LAYOUT_GENERAL },
                                    { VK_NULL_HANDLE, F2R.img.view, VK_IMAGE_LAYOUT_GENERAL },
                                    { P.linear, fx ? particles : F2R.img.view, VK_IMAGE_LAYOUT_GENERAL } };   /* (not read without fx) */
    VkWriteDescriptorSet w[3] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = F2R.set, .dstBinding = 0, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = F2R.set, .dstBinding = 1, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &ii[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = F2R.set, .dstBinding = 2, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[2] } };
    qvkUpdateDescriptorSets(P.dev, 3, w, 0, NULL);
    struct { uint32_t m[4]; float k[4]; } pc = { { F2R.bits, (uint32_t)fx, rw, rh }, { F2R.value, F2R.fx, 0, 0 } };
    pfx_barrier(cmd);
    qvkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, F2R.pipe);
    qvkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, F2R.pl, 0, 1, &F2R.set, 0, NULL);
    qvkCmdPushConstants(cmd, F2R.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    qvkCmdDispatch(cmd, (rw + 7u) / 8u, (rh + 7u) / 8u, 1);
    pfx_barrier(cmd);
    if (F2R.n++ == 0u) PFX_LOG("[up] reactive mask: first pass %ux%u%s\n", rw, rh, fx ? " with the particle layer" : " (no particle layer bound)");
    *img = F2R.img.img; *view = F2R.img.view;
    return 1;
}

int vk_postfx_fsr2(VkCommandBuffer cmd, VkImageView color, VkImageView depth, VkImageView mv, VkImageView react,
                   uint32_t rw, uint32_t rh, uint32_t dw, uint32_t dh, const vk_fsr_cam* cam,
                   VkImage* out, uint32_t* ow, uint32_t* oh)
{
    if (!fsr2_init() || !color || !depth || !mv || !cam) return 0;
    int reset = cam->reset;
    if (F2.rw != rw || F2.rh != rh || F2.dw != dw || F2.dh != dh) {
        qvkDeviceWaitIdle(P.dev);
        fsr2_free_images();
        if (fsr2_images(rw, rh, dw, dh)) { fsr2_free_images(); F2.ok = 0; return 0; }
        F2.first = 1; F2.luts_done = 0;
        PFX_LOG("[up] FSR 2: %ux%u -> %ux%u\n", rw, rh, dw, dh);
    }
    const int odd = (int)(F2.res_frame & 1u);
    if (F2.first) {
        fsr2_layouts(cmd);
        pfx_barrier(cmd);
        for (int i = 0; i < F_COUNT; i++) if (i != F_LANCZOS && i != F_MAXBIAS) fsr2_clear(cmd, i, 0.0f, 0.0f);
    }
    if (!F2.luts_done) {
        pfx_barrier(cmd);
        VkBufferImageCopy c[2];
        memset(c, 0, sizeof c);
        c[0].imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        c[0].imageExtent = (VkExtent3D){ 128, 1, 1 };
        c[1] = c[0]; c[1].bufferOffset = 256; c[1].imageExtent = (VkExtent3D){ 16, 16, 1 };
        qvkCmdCopyBufferToImage(cmd, F2.staging, F2.im[F_LANCZOS].img, VK_IMAGE_LAYOUT_GENERAL, 1, &c[0]);
        qvkCmdCopyBufferToImage(cmd, F2.staging, F2.im[F_MAXBIAS].img, VK_IMAGE_LAYOUT_GENERAL, 1, &c[1]);
        F2.luts_done = 1;
    }
    reset = reset || F2.first;
    F2.first = 0;
    if (reset) {   /* fsr2Dispatch's clears on a reset */
        pfx_barrier(cmd);
        fsr2_clear(cmd, odd ? F_LOCK2 : F_LOCK1, 0.0f, 0.0f);
        fsr2_clear(cmd, odd ? F_UP2 : F_UP1, 0.0f, 0.0f);
        fsr2_clear(cmd, F_LUM, 0.0f, 0.0f);
        fsr2_clear(cmd, F_AUTO_EXPO, -1.0f, 1e8f);
    }
    /* the constants (fsr2Dispatch) */
    fsr2_consts* c = &F2.c;
    const float n = cam->near_z, f = cam->far_z, tx = cam->tan_half[0], ty = cam->tan_half[1];   /* (fx1) vk_fsr_cam */
    c->renderSize[0] = c->maxRenderSize[0] = c->inputColorResourceDimensions[0] = (int32_t)rw;
    c->renderSize[1] = c->maxRenderSize[1] = c->inputColorResourceDimensions[1] = (int32_t)rh;
    c->displaySize[0] = (int32_t)dw; c->displaySize[1] = (int32_t)dh;
    c->lumaMipLevelToUse = 4;
    c->lumaMipDimensions[0] = (int32_t)((float)rw / 32.0f); c->lumaMipDimensions[1] = (int32_t)((float)rh / 32.0f);
    c->frameIndex = reset ? 0 : c->frameIndex + 1;
    const float fq = f / (n - f);
    c->deviceToViewDepth[0] = -fq; c->deviceToViewDepth[1] = fq * n;
    c->deviceToViewDepth[2] = tx;  c->deviceToViewDepth[3] = ty;
    c->jitterOffset[0] = cam->jitter[0]; c->jitterOffset[1] = cam->jitter[1];
    c->motionVectorScale[0] = 1.0f / (float)rw; c->motionVectorScale[1] = 1.0f / (float)rh;
    c->downscaleFactor[0] = (float)rw / (float)dw; c->downscaleFactor[1] = (float)rh / (float)dh;
    c->motionVectorJitterCancellation[0] = c->motionVectorJitterCancellation[1] = 0.0f;
    c->previousFramePreExposure = c->preExposure ? c->preExposure : 1.0f;
    c->preExposure = cam->pre_exposure;
    c->tanHalfFOV = ty;   /* tan(vertical fov / 2), as ffxFsr2ContextDispatch sets it */
    { const int32_t ph = (int32_t)(8.0f * ((float)dw / (float)rw) * ((float)dw / (float)rw));
      if (reset || c->jitterPhaseCount == 0.0f) c->jitterPhaseCount = (float)ph;
      else if ((float)ph > c->jitterPhaseCount) c->jitterPhaseCount += 1.0f;
      else if ((float)ph < c->jitterPhaseCount) c->jitterPhaseCount -= 1.0f; }
    if (cam->fix) c->deltaTime = cam->frame_s;   /* (fx1) the wall clock (only the auto exposure reads it) */
    else { const double now = pfx_now_s();      /* before: the process's CPU time */
      c->deltaTime = F2.t_last > 0.0 ? (float)fmin(1.0, fmax(0.0, now - F2.t_last)) : 1.0f / 60.0f;
      F2.t_last = now; }
    c->dynamicResChangeFactor = 0.0f;
    c->viewSpaceToMetersFactor = cam->meters;   /* (fx1) 0.01 (cm) with the fix, 1 before; FSR 2.2.1 uses it in a ratio only */
    /* SPD (SpdSetup over the render rect) */
    const uint32_t gx = (rw - 1u) / 64u + 1u, gy = (rh - 1u) / 64u + 1u;
    uint32_t spd[8] = { 0 };
    { uint32_t r = rw > rh ? rw : rh, m = 0; while ((r >> (m + 1)) && m < 12u) m++;
      spd[0] = m; spd[1] = gx * gy; spd[2] = 0; spd[3] = 0; spd[4] = rw; spd[5] = rh; }
    /* RCAS: sharpness 0.8 (AMD's sample default), FsrRcasCon(2 - 2 * s) */
    uint32_t rcas[4];
    { const float stops = -2.0f * 0.8f + 2.0f, sh = exp2f(-stops);
      rcas[0] = fsr2_f32(sh); rcas[1] = fsr2_f16(sh) | (fsr2_f16(sh) << 16); rcas[2] = rcas[3] = 0; }
    pfx_barrier(cmd);
    qvkCmdUpdateBuffer(cmd, F2.ubo, 0, sizeof *c, c);
    qvkCmdUpdateBuffer(cmd, F2.ubo, 256, sizeof spd, spd);
    qvkCmdUpdateBuffer(cmd, F2.ubo, 512, sizeof rcas, rcas);
    F2R.on = react;   /* vk_postfx_reactive's mask, or AMD's empty one */
    for (int p = 0; p < FP_COUNT; p++) fsr2_write_set(p, odd, color, depth, mv);
    const uint32_t sx = (rw + 7u) / 8u, sy = (rh + 7u) / 8u, dx = (dw + 7u) / 8u, dy = (dh + 7u) / 8u;
    fsr2_dispatch(cmd, FP_LUM, odd, gx, gy);
    fsr2_dispatch(cmd, FP_RECON, odd, sx, sy);
    fsr2_dispatch(cmd, FP_DCLIP, odd, sx, sy);
    fsr2_dispatch(cmd, FP_LOCK, odd, sx, sy);
    fsr2_dispatch(cmd, FP_ACCUM, odd, dx, dy);
    fsr2_dispatch(cmd, FP_RCAS, odd, (dw + 15u) / 16u, (dh + 15u) / 16u);
    fsr2_debug(cmd, odd, color);
    pfx_barrier(cmd);
    F2.res_frame = (F2.res_frame + 1u) % 16u;
    if (F2.n++ == 0u) PFX_LOG("[up] FSR 2: first frame, %u jitter phases\n", (unsigned)c->jitterPhaseCount);
    *out = F2.im[F_OUT].img; *ow = dw; *oh = dh;
    return 1;
}

static void react_shutdown(void)   /* [up] vk_postfx_reactive's objects (DLSS uses them without FSR 2) */
{
    pfx_image_destroy(&F2R.img);
    if (F2R.pipe) qvkDestroyPipeline(P.dev, F2R.pipe, NULL);
    if (F2R.pool) qvkDestroyDescriptorPool(P.dev, F2R.pool, NULL);
    if (F2R.pl) qvkDestroyPipelineLayout(P.dev, F2R.pl, NULL);
    if (F2R.dsl) qvkDestroyDescriptorSetLayout(P.dev, F2R.dsl, NULL);
    memset(&F2R, 0, sizeof F2R);
}
static void fsr2_shutdown(void)
{
    if (!P.dev) return;
    react_shutdown();
    if (!F2.tried) return;
    fsr2_free_images();
    for (int p = 0; p < FP_COUNT; p++) {
        if (F2.pipe[p]) qvkDestroyPipeline(P.dev, F2.pipe[p], NULL);
        if (F2.pl[p]) qvkDestroyPipelineLayout(P.dev, F2.pl[p], NULL);
        if (F2.dsl1[p]) qvkDestroyDescriptorSetLayout(P.dev, F2.dsl1[p], NULL);
    }
    if (F2.dsl0) qvkDestroyDescriptorSetLayout(P.dev, F2.dsl0, NULL);
    if (F2.pool) qvkDestroyDescriptorPool(P.dev, F2.pool, NULL);
    for (int i = 0; i < 2; i++) if (F2.samp[i]) qvkDestroySampler(P.dev, F2.samp[i], NULL);
    if (F2.ubo) qvkDestroyBuffer(P.dev, F2.ubo, NULL);
    if (F2.ubo_mem) qvkFreeMemory(P.dev, F2.ubo_mem, NULL);
    if (F2.staging) qvkDestroyBuffer(P.dev, F2.staging, NULL);
    if (F2.staging_mem) qvkFreeMemory(P.dev, F2.staging_mem, NULL);
    memset(&F2, 0, sizeof F2);
}
