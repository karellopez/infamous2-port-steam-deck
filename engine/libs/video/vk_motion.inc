/* [up] Camera motion vectors (upscale.md section 8 step 3), included at the end of
 * vk_postfx.c. One full-screen pass at the internal size: each pixel's depth back
 * to the camera's clip space, through R = inverse(VP_now) * VP_prev (row-vector
 * form, the game's GL clip space), to where it was last frame; out: the screen
 * delta in internal pixels (previous - current, both without this frame's jitter)
 * in an RG16F image. Camera motion only: a moving object or character gets the
 * camera's vector (the temporal upscalers' reactive mask covers those later).
 *
 * PS3RECOMP_UP_MV_DEBUG=1 (a check, not a feature): the frame shown is replaced by
 * red = |now - last frame moved by the vectors| x 4 and green = |now - last frame
 * unmoved| x 4 (luma). Right vectors: red stays dark on still scenery while the
 * camera moves and green shows its edges. =2: the vectors themselves (0.5 = none,
 * 1/8 per pixel). =3: the depth the pass reads, as bands (red = log2 of 1 / (1 - d),
 * green = d): one flat colour means a cleared depth and camera-turn-only vectors.
 * (fx1) PS3RECOMP_FSR_DEPTH_FIX (default 1) runs kMvFSFlip instead of kMvFS: the vertex stage's y flip
 * taken into account (below).
 *
 * Push constants (MvPC, 128 bytes):
 *   R      the reprojection, row-major as C writes it (GLSL reads it as R^T, so
 *          R_glsl * v is the row-vector product v * R)
 *   S      (sx, sy, sz, oz): the viewport epilogue's scales and z offset (xf[0],
 *          xf[1], xf[2], xf[6]): host NDC = GL NDC * S + offset
 *   O      (ox, oy) now, (ox, oy) last frame, both without jitter (xf[4], xf[5])
 *   J      this frame's jitter in host NDC
 *   sz     (w, h, 1/w, 1/h)
 */
static const char kMvVS[] =
    "#version 450\n"
    "void main() {\n" VK_PFX_TRI "}\n";
#define VK_MV_PC \
    "layout(push_constant) uniform MvPC { mat4 R; vec4 S; vec4 O; vec4 J; vec4 sz; } pc;\n"
static const char kMvFS[] =
    "#version 450\n" VK_MV_PC
    "layout(set = 0, binding = 0) uniform sampler2D depthTex;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "    vec2 px = gl_FragCoord.xy;\n"
    "    float d = texelFetch(depthTex, ivec2(px), 0).r;\n"
    "    if (pc.J.w > 0.5) { float v = 1.0 / max(1.0 - d, 1e-6); o = vec4(fract(log2(v)) * 8.0 - 4.0, clamp(d * 8.0 - 4.0, -4.0, 4.0), 0.0, 1.0); return; }\n"   /* =3: depth bands */
    "    vec2 un = px * pc.sz.zw * 2.0 - 1.0 - pc.J.xy;\n"
    "    vec3 g = vec3((un - pc.O.xy) / pc.S.xy, (d - pc.S.w) / pc.S.z);\n"
    "    vec4 p = pc.R * vec4(g, 1.0);\n"
    "    if (p.w <= 1e-6) { o = vec4(0.0, 0.0, 0.0, 1.0); return; }\n"
    "    vec2 prev = (p.xy / p.w) * pc.S.xy + pc.O.zw;\n"
    "    o = vec4((prev - un) * 0.5 * pc.sz.xy, 0.0, 1.0);\n"
    "}\n";
/* (fx1) PS3RECOMP_FSR_DEPTH_FIX (default 1): the same pass with the vertex stage's y flip taken into account. The
 * scene's vertex programs are compiled with glslang's setInvertY (rsx_shader_spirv.cpp): a pixel's Vulkan NDC y is
 * MINUS the host clip-space y the epilogue (S, O) and the jitter (J) are in. kMvFS above reads pixel y as host y, i.e.
 * the scene mirrored top-to-bottom in the camera's own frame, and takes the jitter off y the wrong way: the vertical
 * part of the vectors is wrong whenever the move is not mirror-symmetric in the view (a pitch, an up / down move, a
 * level walk with the camera tilted down 1.4 degrees as on the street): measured with PS3RECOMP_FSR_PROBE +
 * work/bench/fx1/probe.py on the street walk, 0.7 px median / 2.5 px p90 in y, and the previous frame moved by the
 * vectors misses the current one by 6.9 / 6.3 (luma) against 5.4 / 4.4 with this pass (NOTES.md "FSR depth / camera
 * inputs (agent fx1)"). Here: host y = -pixel y, the jitter taken off in host space, the result turned back into
 * pixels (y down). =0: kMvFS as before. */
static const char kMvFSFlip[] =
    "#version 450\n" VK_MV_PC
    "layout(set = 0, binding = 0) uniform sampler2D depthTex;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "    vec2 px = gl_FragCoord.xy;\n"
    "    float d = texelFetch(depthTex, ivec2(px), 0).r;\n"
    "    if (pc.J.w > 0.5) { float v = 1.0 / max(1.0 - d, 1e-6); o = vec4(fract(log2(v)) * 8.0 - 4.0, clamp(d * 8.0 - 4.0, -4.0, 4.0), 0.0, 1.0); return; }\n"
    "    vec2 nd = px * pc.sz.zw * 2.0 - 1.0;\n"
    "    vec2 un = vec2(nd.x, -nd.y) - pc.J.xy;\n"
    "    vec3 g = vec3((un - pc.O.xy) / pc.S.xy, (d - pc.S.w) / pc.S.z);\n"
    "    vec4 p = pc.R * vec4(g, 1.0);\n"
    "    if (p.w <= 1e-6) { o = vec4(0.0, 0.0, 0.0, 1.0); return; }\n"
    "    vec2 prev = (p.xy / p.w) * pc.S.xy + pc.O.zw;\n"
    "    o = vec4((prev - un) * vec2(0.5, -0.5) * pc.sz.xy, 0.0, 1.0);\n"
    "}\n";
static const char kMvDbgFS[] =
    "#version 450\n" VK_MV_PC
    "layout(set = 0, binding = 0) uniform sampler2D curTex;\n"
    "layout(set = 0, binding = 1) uniform sampler2D prevTex;\n"
    "layout(set = 0, binding = 2) uniform sampler2D mvTex;\n"
    "layout(location = 0) out vec4 o;\n"
    "float L(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "void main() {\n"
    "    ivec2 ip = ivec2(gl_FragCoord.xy);\n"
    "    vec3 c = texelFetch(curTex, ip, 0).rgb;\n"
    "    vec2 mv = texelFetch(mvTex, ip, 0).xy;\n"
    "    if (pc.J.z > 0.5) { o = vec4(clamp(0.5 + mv / 8.0, 0.0, 1.0), 0.0, 1.0); return; }   /* =2: the vectors, 0.5 = none, 1/8 per pixel */\n"
    "    vec3 w =textureLod(prevTex, (gl_FragCoord.xy + mv) * pc.sz.zw, 0.0).rgb;\n"
    "    vec3 u = texelFetch(prevTex, ip, 0).rgb;\n"
    "    o = vec4(min(abs(L(c) - L(w)) * 4.0, 1.0), min(abs(L(c) - L(u)) * 4.0, 1.0), 0.0, 1.0);\n"
    "}\n";

static struct {
    int           tried, ok;
    VkRenderPass  rp_rg16f;
    VkPipelineLayout pl;
    VkDescriptorPool pool;
    VkDescriptorSet ds_mv, ds_dbg;
    VkPipeline    mv, dbg;
    pfx_image     img, prev, out;     /* the vectors; debug: last frame's colour, the debug picture */
    int           prev_ok;
    unsigned      n;
} M;

static VkPipeline mv_pipeline(const char* fs_src, VkRenderPass rp, const char* what)
{
    const char* vsp[1] = { kMvVS };
    const char* fsp[1] = { fs_src };
    VkShaderModule vs = pfx_module(vsp, 1, RSX_SHADER_STAGE_VERTEX, what);
    VkShaderModule fs = vs ? pfx_module(fsp, 1, RSX_SHADER_STAGE_FRAGMENT, what) : VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vs && fs) {
        VkPipelineShaderStageCreateInfo st[2] = {
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
        VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
        VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                  .viewportCount = 1, .scissorCount = 1 };
        VkPipelineRasterizationStateCreateInfo ras = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                       .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                       .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
        VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
        VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xFu };
        VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                   .attachmentCount = 1, .pAttachments = &cba };
        VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                .dynamicStateCount = 2, .pDynamicStates = dyn };
        VkGraphicsPipelineCreateInfo gci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
            .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
            .pRasterizationState = &ras, .pMultisampleState = &ms, .pColorBlendState = &cb,
            .pDynamicState = &dy, .layout = M.pl, .renderPass = rp, .subpass = 0 };
        if (qvkCreateGraphicsPipelines(P.dev, P.cache, 1, &gci, NULL, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
    }
    if (vs) qvkDestroyShaderModule(P.dev, vs, NULL);
    if (fs) qvkDestroyShaderModule(P.dev, fs, NULL);
    if (!pipe) PFX_LOG("[up] %s pipeline failed\n", what);
    return pipe;
}

static int mv_init(void)
{
    if (M.tried) return M.ok;
    M.tried = 1;
    if (!P.ok) return 0;
    if (!(M.rp_rg16f = pfx_render_pass(VK_FORMAT_R16G16_SFLOAT, VK_ATTACHMENT_LOAD_OP_DONT_CARE))) return 0;
    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128 };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &P.dsl,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (qvkCreatePipelineLayout(P.dev, &plci, NULL, &M.pl) != VK_SUCCESS) return 0;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6 };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                        .maxSets = 2, .poolSizeCount = 1, .pPoolSizes = &ps };
    if (qvkCreateDescriptorPool(P.dev, &dpci, NULL, &M.pool) != VK_SUCCESS) return 0;
    VkDescriptorSetLayout l2[2] = { P.dsl, P.dsl };
    VkDescriptorSet s2[2];
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = M.pool, .descriptorSetCount = 2, .pSetLayouts = l2 };
    if (qvkAllocateDescriptorSets(P.dev, &dai, s2) != VK_SUCCESS) return 0;
    M.ds_mv = s2[0]; M.ds_dbg = s2[1];
    const char* fx = getenv("PS3RECOMP_FSR_DEPTH_FIX");   /* (fx1) default 1: the y flip taken into account */
    const int flip = !(fx && *fx == '0');
    if (!(M.mv = mv_pipeline(flip ? kMvFSFlip : kMvFS, M.rp_rg16f, "motion vectors"))) return 0;
    M.ok = 1;
    PFX_LOG("[up] camera motion vectors ready (RG16F at the internal size%s)\n",
            flip ? "; the vertex stage's y flip taken into account (PS3RECOMP_FSR_DEPTH_FIX)" : "; as before (PS3RECOMP_FSR_DEPTH_FIX=0)");
    return 1;
}

static void mv_full_pass(VkCommandBuffer cmd, VkPipeline pipe, VkRenderPass rp, const pfx_image* dst,
                         VkDescriptorSet set, const float* pc)
{
    pfx_barrier(cmd);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp,
                                  .framebuffer = dst->fb, .renderArea = { { 0, 0 }, { dst->w, dst->h } } };
    qvkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    qvkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = { 0.0f, 0.0f, (float)dst->w, (float)dst->h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { dst->w, dst->h } };
    qvkCmdSetViewport(cmd, 0, 1, &vp);
    qvkCmdSetScissor(cmd, 0, 1, &sc);
    qvkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, M.pl, 0, 1, &set, 0, NULL);
    qvkCmdPushConstants(cmd, M.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128, pc);
    qvkCmdDraw(cmd, 3, 1, 0, 0);
    qvkCmdEndRenderPass(cmd);
}

static void mv_copy(VkCommandBuffer cmd, VkImage from, VkImage to, uint32_t w, uint32_t h)
{
    pfx_barrier(cmd);
    VkImageCopy c;
    memset(&c, 0, sizeof c);
    c.srcSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    c.dstSubresource = c.srcSubresource;
    c.extent.width = w; c.extent.height = h; c.extent.depth = 1;
    qvkCmdCopyImage(cmd, from, VK_IMAGE_LAYOUT_GENERAL, to, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

int vk_postfx_motion(VkCommandBuffer cmd, VkImageView depth, VkImage color, VkImageView color_view,
                     uint32_t w, uint32_t h, const float pc[28], int debug, VkImageView* out_view)
{
    if (!mv_init() || !depth) return -1;
    if (M.img.w != w || M.img.h != h) {
        qvkDeviceWaitIdle(P.dev);
        pfx_image_destroy(&M.img); pfx_image_destroy(&M.prev); pfx_image_destroy(&M.out);
        M.prev_ok = 0;
        /* (fx1) PS3RECOMP_FSR_PROBE (a check) copies the vectors out: only then may they be a transfer source */
        static int probe = -1;
        if (probe < 0) { const char* e = getenv("PS3RECOMP_FSR_PROBE"); probe = e && *e; }
        if (pfx_image_make(&M.img, VK_FORMAT_R16G16_SFLOAT, w, h,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                           (probe ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u), M.rp_rg16f)) return -1;
        pfx_to_general(cmd, M.img.img);
    }
    float buf[32];
    memcpy(buf, pc, 28u * sizeof(float));
    buf[26] = debug >= 2 ? 1.0f : 0.0f;
    buf[27] = debug >= 3 ? 1.0f : 0.0f;   /* =3: the depth it reads, as bands (a check) */
    buf[28] = (float)w; buf[29] = (float)h; buf[30] = 1.0f / (float)w; buf[31] = 1.0f / (float)h;
    pfx_write_set(M.ds_mv, depth, P.point, VK_NULL_HANDLE, P.point, VK_NULL_HANDLE, P.point);
    mv_full_pass(cmd, M.mv, M.rp_rg16f, &M.img, M.ds_mv, buf);
    if (out_view) *out_view = M.img.view;
    if (M.n++ == 0u) PFX_LOG("[up] motion vectors: first pass %ux%u%s\n", w, h, debug ? " (PS3RECOMP_UP_MV_DEBUG)" : "");
    if (!debug || !color) return 0;
    /* the check: needs the RGBA8 targets and the debug pipeline */
    if (!M.prev.img) {
        if (pfx_image_make(&M.prev, VK_FORMAT_R8G8B8A8_UNORM, w, h,
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_NULL_HANDLE) ||
            pfx_image_make(&M.out, VK_FORMAT_R8G8B8A8_UNORM, w, h,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, P.rp_rgba8)) return 0;
        pfx_to_general(cmd, M.prev.img); pfx_to_general(cmd, M.out.img);
    }
    if (!M.dbg && !(M.dbg = mv_pipeline(kMvDbgFS, P.rp_rgba8, "motion vector check"))) return 0;
    if (!M.prev_ok) { mv_copy(cmd, color, M.prev.img, w, h); M.prev_ok = 1; }
    pfx_write_set(M.ds_dbg, color_view, P.point, M.prev.view, P.linear, M.img.view, P.point);
    mv_full_pass(cmd, M.dbg, P.rp_rgba8, &M.out, M.ds_dbg, buf);
    mv_copy(cmd, color, M.prev.img, w, h);     /* this frame becomes "last frame" */
    mv_copy(cmd, M.out.img, color, w, h);      /* and the check is what is shown */
    pfx_barrier(cmd);
    return 0;
}

/* [up] the vectors image itself (vk_dlss.cpp wraps image + view) */
VkImage vk_postfx_motion_image(void) { return M.img.img; }

static void mv_shutdown(void)
{
    if (!P.dev) return;
    pfx_image_destroy(&M.img); pfx_image_destroy(&M.prev); pfx_image_destroy(&M.out);
    if (M.mv)  qvkDestroyPipeline(P.dev, M.mv, NULL);
    if (M.dbg) qvkDestroyPipeline(P.dev, M.dbg, NULL);
    if (M.pool) qvkDestroyDescriptorPool(P.dev, M.pool, NULL);
    if (M.pl) qvkDestroyPipelineLayout(P.dev, M.pl, NULL);
    if (M.rp_rg16f) qvkDestroyRenderPass(P.dev, M.rp_rg16f, NULL);
    memset(&M, 0, sizeof M);
}
