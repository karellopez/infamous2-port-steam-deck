#!/usr/bin/env python3
"""Build AMD's FSR 3.1.6 frame generation (FSR SDK 2.4.0, MIT) for Linux as libffx_fg_vk.so (agent fx3, 2026-12-11).

The game's "Frame generation" option (engine/libs/video/vk_fg.cpp) dlopens this library beside the program. It is a
library of its own, apart from libffx_fsr3_vk.so (the FSR 3.1 upscaler): frame generation works with any upscaler or
none, and needs neither the other library nor the FSR 3.1 upscaler row.

What it carries (all MIT, Kits/FidelityFX of the SDK 2.4.0, the same files fsr1 / fx2 pinned for the upscaler):
  * the FSR API layer (api/internal) and the Vulkan backend (backend/vk), as libffx_fsr3_vk.so has them;
  * framegeneration/fsr3/internal: the frame generation provider (ffx_provider_fsr3framegeneration.cpp), frame
    interpolation (ffx_frameinterpolation.cpp, 11 HLSL passes) and optical flow (ffx_opticalflow.cpp, 7 HLSL passes).
  NOT AMD's frame interpolation swapchain (framegeneration/fsr3/vk/FrameInterpolationSwapchainVK*): the game keeps its
  own swapchain, presents the generated frames itself (its pacing, its menu / FPS HUD drawn on every shown frame) and
  calls the provider without a swapchain (FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY). The backend's one
  call into that swapchain (ffxSetFrameGenerationConfigToSwapchainVK, never reached with that flag) is a stub in the
  glue that returns an error.

The pieces AMD's Windows build makes elsewhere are made here as build_ffx_linux.py makes them for the upscaler (that
script's copy / patch, SPIR-V reader and DXC / glslang compile are reused): the permutation headers (SPIR-V + bindings)
and the provider registry (tools/ffx_linux/ffx_linux_glue.cpp with FFXL_FG: the frame generation provider only).
Shaders: AMD's code picks only the FP32 wave32 tables for these passes (the selection ignores the 16-bit flag; wave64
needs shader model 6.6, which the Vulkan backend does not report), so every table points at the FP32 blobs; DXC
(shader model 6.0, AMD's compiler) when there is one, else glslang.

usage: build_ffx_fg_linux.py --sdk deps/fidelityfx-sdk-2.4.0 --out <dir> --vk-include deps/Vulkan-Headers/include
                             [--dxc deps/dxc-1.10.2611/bin/dxc] [--glslang glslangValidator] [--cxx clang++] [--jobs 4]
                             [--optional] [--install <dir beside the game>] [--stamp <file>]
"""
import argparse, concurrent.futures, hashlib, os, shutil, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)   # (python -I leaves the script's folder out of sys.path: the upscaler's build script, by path)
import build_ffx_linux as U   # noqa: E402

FI_OPTIONS = ["FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS", "FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS",
              "FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH"]
OF_OPTIONS = ["FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT"]
FI_PASSES = ["reconstruct_and_dilate", "disocclusion_mask", "reconstruct_previous_depth", "setup", "game_motion_vector_field",
             "optical_flow_vector_field", "", "compute_game_vector_field_inpainting_pyramid", "compute_inpainting_pyramid",
             "inpainting", "debug_view"]
OF_PASSES = ["prepare_luma", "compute_luminance_pyramid", "generate_scd_histogram", "compute_scd_divergence",
             "compute_optical_flow_advanced_pass_v5", "filter_optical_flow_pass_v5", "scale_optical_flow_advanced_pass_v5"]
VARIANTS = ["", "_wave64", "_16bit", "_wave64_16bit"]


def passes():
    """(base name of the permutation header, the HLSL file, its option list)"""
    out = []
    for p in FI_PASSES:
        base = "ffx_frameinterpolation_" + (p + "_pass" if p else "pass")
        out.append((base, base + ".hlsl", FI_OPTIONS))
    for p in OF_PASSES:
        base = "ffx_opticalflow_" + (p if p.endswith("_v5") else p + "_pass")
        out.append((base, base + ".hlsl", OF_OPTIONS))
    return out


def compile_one(job):
    tool, kind, src, base, hlsl, opts, idx, spv, spv_env = job
    shader = os.path.join(src, "framegeneration/fsr3/internal/shaders", hlsl)
    defs = ["-DFFX_GPU=1", "-DFFX_HLSL=1", "-DFFX_HALF=0", "-DFFX_HLSL_SM=60"]
    defs += [f"-D{o}={(idx >> b) & 1}" for b, o in enumerate(opts)]
    incs = ["-I" + os.path.join(src, "framegeneration/fsr3/include/gpu"), "-I" + os.path.join(src, "api/internal/gpu"),
            "-I" + os.path.join(src, "framegeneration/fsr3/include")]
    if kind == "dxc":
        cmd = [tool, "-spirv", "-fspv-target-env=" + spv_env, "-T", "cs_6_0", "-E", "CS", "-Wno-for-redefinition",
               "-Wno-ambig-lit-shift", "-Wno-conversion", *U.DXC_SHIFTS, *defs, *incs, shader, "-Fo", spv]
    else:
        cmd = [tool, "-V", "-D", "-e", "CS", "-S", "comp", "--target-env", spv_env, "--hlsl-iomap", *U.SHIFTS, *defs, *incs,
               shader, "-o", spv]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        return f"{base} #{idx}: {kind} failed:\n" + (r.stdout + r.stderr)[-3000:]
    v = subprocess.run(["spirv-val", "--target-env", spv_env, spv], capture_output=True, text=True) \
        if shutil.which("spirv-val") else None
    if v is not None and v.returncode != 0:
        return f"{base} #{idx}: spirv-val failed:\n" + (v.stdout + v.stderr)[-2000:]
    return None


def reflect(words):
    """build_ffx_linux.spirv_reflect plus storage buffers (optical flow's counters / histograms, RWStructuredBuffer):
    a buffer block (Uniform + BufferBlock, or StorageBuffer + Block) is a UAV buffer, or an SRV buffer when every member
    is NonWritable."""
    names, deco, types, consts, ptrs, variables, nonwr = {}, {}, {}, {}, {}, [], {}
    entry = None
    i = 5
    while i < len(words):
        op = words[i] & 0xFFFF
        n = words[i] >> 16
        a = words[i + 1:i + n]
        if op == 5:  # OpName
            names[a[0]] = struct.pack("<%dI" % (n - 2), *a[1:]).split(b"\0")[0].decode()
        elif op == 15:  # OpEntryPoint
            entry = struct.pack("<%dI" % (n - 3), *a[2:]).split(b"\0")[0].decode()
        elif op == 71:  # OpDecorate
            deco.setdefault(a[0], {})[a[1]] = a[2] if len(a) > 2 else True
        elif op == 72:  # OpMemberDecorate: per member, NonWritable (24) or not
            # (fg2, 2026-12-11) per member, not per decoration: DXC gives a StructuredBuffer's member both Offset (35) and
            # NonWritable, and the old list of "is this decoration NonWritable" was never all True -- so frame
            # interpolation's read-only r_counters was taken for a UAV buffer, looked up in the UAV table (no such name)
            # and bound to the wrong resource: FrameIndexSinceLastReset() read 0 every frame and every "generated" frame
            # was a copy of the current one.
            m = nonwr.setdefault(a[0], {})
            m[a[1]] = m.get(a[1], False) or a[2] == 24
        elif op in (25, 26, 27, 28, 29, 30):
            types[a[0]] = (op, a[1:])
        elif op == 43:  # OpConstant
            consts[a[1]] = a[2]
        elif op == 32:  # OpTypePointer
            ptrs[a[0]] = (a[1], a[2])
        elif op == 59:  # OpVariable
            variables.append((a[0], a[1], a[2]))
        i += n
    out = {k: [] for k in ("cb", "srvt", "uavt", "srvb", "uavb", "smp")}
    for ptype, vid, sc in variables:
        if sc not in (0, 2, 12):
            continue
        t = ptrs[ptype][1]
        count = 1
        if types.get(t, (0,))[0] == 28:
            count = consts[types[t][1][1]]
            t = types[t][1][0]
        elif types.get(t, (0,))[0] == 29:
            count = 0
            t = types[t][1][0]
        op, args = types[t]
        d = deco.get(vid, {})
        binding, space = d.get(33, 0), d.get(34, 0)
        name = names.get(vid, "")
        if op == 30:
            td = deco.get(t, {})
            if sc == 2 and 2 in td:
                tn = names.get(t, "")
                if tn.startswith("type."):
                    tn = tn[5:]
                out["cb"].append((tn or name, binding, count, space))
            elif (sc == 2 and 3 in td) or (sc == 12 and 2 in td):
                ro = bool(nonwr.get(t)) and all(nonwr[t].values())
                out["srvb" if ro else "uavb"].append((name, binding, count, space))
            else:
                sys.exit(f"reflect: struct resource {name}: not a uniform or storage block")
        elif op == 25:
            dim, sampled = args[1], args[5]
            if dim == 5:
                sys.exit(f"reflect: texel buffer {name}: not expected")
            out["srvt" if sampled == 1 else "uavt"].append((name, binding, count, space))
        elif op == 26:
            out["smp"].append((name, binding, count, space))
        else:
            sys.exit(f"reflect: resource {name} of type op {op}: not expected")
    for k in out:
        out[k].sort(key=lambda r: r[1])
    return entry or "CS", out


def write_headers(spvdir, gen, plist, compiler):
    os.makedirs(gen, exist_ok=True)
    blobs, blob_of, order = {}, {}, []
    for base, _, opts in plist:
        for idx in range(1 << len(opts)):
            with open(os.path.join(spvdir, f"{base}_{idx}.spv"), "rb") as f:
                data = f.read()
            h = hashlib.sha256(data).hexdigest()[:16]
            if h not in blobs:
                blobs[h] = data
                order.append(h)
            blob_of[(base, idx)] = h
    lines = ["/* generated by tools/ffx_linux/build_ffx_fg_linux.py: FSR 3.1.6 frame interpolation + optical flow passes as",
             " * SPIR-V (" + compiler + ", FP32 SM 6.0) with their bindings; one copy of each distinct blob. */",
             "#pragma once", "#include <stdint.h>", "",
             "#ifndef FFXL_PERMUTATION_INFO_DEFINED", "#define FFXL_PERMUTATION_INFO_DEFINED",
             "typedef struct ffx_linux_PermutationInfo {", "    const unsigned char* blobData; uint32_t blobSize; const char* entryName;",
             "    uint32_t numConstantBuffers, numSRVTextures, numUAVTextures, numSRVBuffers, numUAVBuffers, numSamplers, numRTAccelerationStructures;"]
    for k in ("constantBuffer", "srvTexture", "uavTexture", "srvBuffer", "uavBuffer", "sampler", "rtAccelerationStructure"):
        lines.append(f"    const char** {k}Names; const uint32_t* {k}Bindings; const uint32_t* {k}Counts; const uint32_t* {k}Spaces;")
    lines += ["} ffx_linux_PermutationInfo;", "#endif", ""]
    info = {}
    for h in order:
        data = blobs[h]
        words = struct.unpack("<%dI" % (len(data) // 4), data)
        entry, refl = reflect(words)
        lines.append(f"alignas(4) static const unsigned char g_ffxl_{h}[{len(data)}] = {{")
        for o in range(0, len(data), 32):
            lines.append("    " + ",".join(str(b) for b in data[o:o + 32]) + ",")
        lines.append("};")
        fields = []
        for key in ("cb", "srvt", "uavt", "srvb", "uavb", "smp"):
            rs = refl[key]
            if rs:
                lines.append(f"static const char* g_ffxl_{h}_{key}_n[] = {{ " + ", ".join(f'"{r[0]}"' for r in rs) + " };")
                for j, suf in ((1, "b"), (2, "c"), (3, "s")):
                    lines.append(f"static const uint32_t g_ffxl_{h}_{key}_{suf}[] = {{ " + ", ".join(str(r[j]) for r in rs) + " };")
                fields.append((len(rs), f"g_ffxl_{h}_{key}_n, g_ffxl_{h}_{key}_b, g_ffxl_{h}_{key}_c, g_ffxl_{h}_{key}_s"))
            else:
                fields.append((0, "nullptr, nullptr, nullptr, nullptr"))
        counts = ", ".join(str(f[0]) for f in fields) + ", 0"
        ptrs = ", ".join(f[1] for f in fields) + ", nullptr, nullptr, nullptr, nullptr"
        info[h] = f"{{ g_ffxl_{h}, {len(data)}u, \"{entry}\", {counts}, {ptrs} }}"
    with open(os.path.join(gen, "ffx_fg_linux_blobs.h"), "w") as f:
        f.write("\n".join(lines) + "\n")
    for base, _, opts in plist:
        n = 1 << len(opts)
        uniq = []
        for idx in range(n):
            if blob_of[(base, idx)] not in uniq:
                uniq.append(blob_of[(base, idx)])
        for v in VARIANTS:
            hl = [f"/* generated by tools/ffx_linux/build_ffx_fg_linux.py ({base}{v}: {compiler}, FP32 SM 6.0"
                  + ("; the same blobs as the plain table: AMD's code never picks this one here" if v else "") + ") */",
                  "#pragma once", '#include "ffx_fg_linux_blobs.h"',
                  f"#ifndef FFXL_KEY_{base}", f"#define FFXL_KEY_{base}", f"typedef union {base}_PermutationKey {{", "    struct {"]
            hl += [f"        uint32_t {o} : 1;" for o in opts]
            hl += ["    };", "    uint32_t index;", f"}} {base}_PermutationKey;", "#endif"]
            hl.append(f"static const int32_t g_{base}{v}_IndirectionTable[{n}] = {{ "
                      + ", ".join(str(uniq.index(blob_of[(base, i)])) for i in range(n)) + " };")
            hl.append(f"static const ffx_linux_PermutationInfo g_{base}{v}_PermutationInfo[{len(uniq)}] = {{")
            hl += ["    " + info[h] + "," for h in uniq]
            hl.append("};")
            with open(os.path.join(gen, f"{base}{v}_permutations.h"), "w") as f:
                f.write("\n".join(hl) + "\n")
    caps = set()
    for h in order:
        d = blobs[h]
        caps |= U.spirv_caps(struct.unpack("<%dI" % (len(d) // 4), d))
    return len(order), sum(len(blobs[h]) for h in order), sorted(caps)


def patch_fg(src):
    # the contexts' opaque sizes are set for Windows' 2-byte wchar_t; their pipelines keep wchar_t names, 4 bytes here
    U.patch_once(os.path.join(src, "framegeneration/fsr3/include/ffx_frameinterpolation.h"),
                 "#define FFX_FRAMEINTERPOLATION_CONTEXT_SIZE (FFX_SDK_DEFAULT_CONTEXT_SIZE)",
                 "#define FFX_FRAMEINTERPOLATION_CONTEXT_SIZE (FFX_SDK_DEFAULT_CONTEXT_SIZE * 2)  /* fx3: Linux, 4-byte wchar_t */")
    U.patch_once(os.path.join(src, "framegeneration/fsr3/include/ffx_opticalflow.h"),
                 "#define FFX_OPTICALFLOW_CONTEXT_SIZE (FFX_SDK_DEFAULT_CONTEXT_SIZE)",
                 "#define FFX_OPTICALFLOW_CONTEXT_SIZE (FFX_SDK_DEFAULT_CONTEXT_SIZE * 2)  /* fx3: Linux, 4-byte wchar_t */")


# (fx3) PS3RECOMP_FG_PASSPROF=1 (a diagnostic, off by default): every compute job of the backend between two GPU timestamps,
# the mean ms per job label (AMD's pass names) printed every 600 calls. Only in this library's copy of the backend.
PASSPROF = r'''
/* fx3 (Linux build of frame generation): PS3RECOMP_FG_PASSPROF=1 -- per-pass GPU times (a diagnostic) */
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
namespace fgprof {
static int on = -1;
static VkQueryPool pool = VK_NULL_HANDLE;
static PFN_vkCmdWriteTimestamp wts; static PFN_vkCmdResetQueryPool rqp; static PFN_vkGetQueryPoolResults gqr;
static double period_ns = 1.0;
enum { NQ = 4096, NL = 64 };
static struct { wchar_t label[64]; double ms; unsigned n; } lab[NL]; static int nlab;
static struct { int li; } slot[NQ / 2]; static unsigned next, calls; static unsigned pend_lo, pend_hi;   /* slots in flight */
static VkDevice dev;
static int find(const wchar_t* l) { for (int i = 0; i < nlab; i++) if (!wcscmp(lab[i].label, l)) return i;
    if (nlab >= NL) return -1; wcsncpy(lab[nlab].label, l, 63); lab[nlab].label[63] = 0; return nlab++; }
static bool init(VkDevice d, VkPhysicalDevice pd)
{
    if (on < 0) { const char* e = getenv("PS3RECOMP_FG_PASSPROF"); on = e && *e == '1'; }
    if (!on) return false;
    if (pool) return true;
    dev = d;
    PFN_vkCreateQueryPool cqp = (PFN_vkCreateQueryPool)vkGetDeviceProcAddr(d, "vkCreateQueryPool");
    wts = (PFN_vkCmdWriteTimestamp)vkGetDeviceProcAddr(d, "vkCmdWriteTimestamp");
    rqp = (PFN_vkCmdResetQueryPool)vkGetDeviceProcAddr(d, "vkCmdResetQueryPool");
    gqr = (PFN_vkGetQueryPoolResults)vkGetDeviceProcAddr(d, "vkGetQueryPoolResults");
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp); period_ns = pp.limits.timestampPeriod;
    VkQueryPoolCreateInfo ci = {}; ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO; ci.queryType = VK_QUERY_TYPE_TIMESTAMP; ci.queryCount = NQ;
    if (!cqp || !wts || !rqp || !gqr || cqp(d, &ci, nullptr, &pool) != VK_SUCCESS) { on = 0; return false; }
    fprintf(stderr, "[fg-passprof] on: GPU time per frame generation pass (PS3RECOMP_FG_PASSPROF)\n");
    return true;
}
static void collect(bool all)
{
    /* the slots older than 512 (long done) */
    while (pend_lo != pend_hi && (all || pend_hi - pend_lo > 512u)) {
        const unsigned s = pend_lo % (NQ / 2); uint64_t t[2];
        if (gqr(dev, pool, s * 2, 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && slot[s].li >= 0 && t[1] >= t[0]) {
            lab[slot[s].li].ms += (double)(t[1] - t[0]) * period_ns / 1e6; lab[slot[s].li].n++; }
        pend_lo++;
    }
}
static unsigned begin(VkCommandBuffer cb, const wchar_t* l)
{
    const unsigned s = pend_hi % (NQ / 2);
    if (pend_hi - pend_lo >= NQ / 2 - 1) collect(true);
    slot[s].li = find(l && l[0] ? l : L"?");
    rqp(cb, pool, s * 2, 2);
    wts(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, s * 2);
    return s;
}
static void end(VkCommandBuffer cb, unsigned s) { wts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, s * 2 + 1); pend_hi++; }
static void call_done(void)
{
    if (++calls % 600u) return;
    collect(false);
    fprintf(stderr, "[fg-passprof] after %u calls (ms a job, jobs):", calls);
    for (int i = 0; i < nlab; i++) if (lab[i].n) fprintf(stderr, " %ls %.3f x%u;", lab[i].label, lab[i].ms / lab[i].n, lab[i].n);
    fprintf(stderr, "\n");
    for (int i = 0; i < nlab; i++) { lab[i].ms = 0; lab[i].n = 0; }
}
}  // namespace fgprof
'''


def patch_passprof(src):
    f = os.path.join(src, "backend/vk/ffx_vk.cpp")
    U.patch_once(f, "FfxErrorCode ExecuteGpuJobsVK(FfxInterface* backendInterface, FfxCommandList commandList, FfxUInt32 effectContextId)\n{",
                 PASSPROF + "FfxErrorCode ExecuteGpuJobsVK(FfxInterface* backendInterface, FfxCommandList commandList, FfxUInt32 effectContextId)\n{")
    U.patch_once(f, "            errorCode = executeGpuJobCompute(backendContext, gpuJob, vkCommandBuffer, effectContextId);\n",
                 "            const bool pp = fgprof::init(backendContext->device, backendContext->physicalDevice);   /* fx3 */\n"
                 "            const unsigned ps = pp ? fgprof::begin(vkCommandBuffer, gpuJob->jobLabel) : 0u;\n"
                 "            errorCode = executeGpuJobCompute(backendContext, gpuJob, vkCommandBuffer, effectContextId);\n"
                 "            if (pp) fgprof::end(vkCommandBuffer, ps);\n")
    U.patch_once(f, "    backendContext->gpuJobCount = 0;\n\n    return FFX_OK;\n}\n\nvoid ffxRegisterConstantBufferAllocatorVK",
                 "    backendContext->gpuJobCount = 0;\n    if (fgprof::on > 0) fgprof::call_done();   /* fx3 */\n\n    return FFX_OK;\n}\n\nvoid ffxRegisterConstantBufferAllocatorVK")


def build(a):
    out = os.path.abspath(a.out)
    src, spv, gen, obj = (os.path.join(out, d) for d in ("src", "spv", "gen", "obj"))
    for d in (spv, gen, obj):
        os.makedirs(d, exist_ok=True)
    U.copy_and_patch(os.path.abspath(a.sdk), src)
    patch_fg(src)
    patch_passprof(src)
    with open(os.path.join(gen, "git_hash_branch.h"), "w") as f:
        f.write("/* generated by tools/ffx_linux/build_ffx_fg_linux.py (the SDK's build writes its git hash here) */\n#pragma once\n")
    with open(os.path.join(gen, "miniz.h"), "w") as f:
        f.write("/* generated by tools/ffx_linux/build_ffx_fg_linux.py: the blobs here are never compressed */\n#pragma once\n"
                "typedef unsigned char mz_uint8;\ntypedef unsigned long mz_ulong;\n#define MZ_OK 0\n"
                "static inline int mz_uncompress(mz_uint8*, mz_ulong*, const mz_uint8*, mz_ulong) { return -1; }\n")
    plist = passes()
    dxc_ver = U.dxc_works(a.dxc) if a.dxc else None
    if a.dxc and not dxc_ver:
        print(f"note: DXC ({a.dxc}) does not run here: the passes through glslang instead")
    glslang = a.glslang or shutil.which("glslangValidator") or ""
    if dxc_ver:
        kind, tool, compiler = "dxc", a.dxc, "DXC " + dxc_ver.split(":")[-1].strip()
    elif glslang:
        kind, tool, compiler = "glslang", glslang, "glslang"
    else:
        sys.exit("no shader compiler: neither DXC (--dxc) nor glslangValidator (--glslang / PATH)")
    jobs = [(tool, kind, src, base, hlsl, opts, i, os.path.join(spv, f"{base}_{i}.spv"), a.spirv_env)
            for base, hlsl, opts in plist for i in range(1 << len(opts))]
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        errs = [e for e in ex.map(compile_one, jobs) if e]
    if errs:
        sys.exit("\n".join(errs[:3]) + f"\n({len(errs)} failures)")
    nb, sz, caps = write_headers(spv, gen, plist, compiler)
    bflags = 2 if 5350 in caps else 0   # as the upscaler's: 2 = compute derivative groups wanted (none expected here)
    info = f"{compiler}, FP32 passes, FSR 3.1.6 frame generation (AMD FSR SDK 2.4.0)"
    with open(os.path.join(gen, "ffx_linux_build_info.h"), "w") as f:
        f.write("/* generated by tools/ffx_linux/build_ffx_fg_linux.py */\n#pragma once\n"
                f"#define FFXL_BUILD_FLAGS {bflags}u\n#define FFXL_BUILD_INFO \"{info}\"\n")
    print(f"shaders ({compiler}, {a.spirv_env}): {len(jobs)} permutations of {len(plist)} passes compiled, {nb} distinct blobs, "
          f"{sz} bytes of SPIR-V; capabilities {caps}")
    sources = ["api/internal/ffx_api.cpp", "api/internal/ffx_assert.cpp", "api/internal/ffx_message.cpp",
               "api/internal/ffx_object_management.cpp", "api/internal/ffx_query_fallback.cpp",
               "backend/vk/ffx_vk.cpp", "backend/vk/ffx_backends_vk.cpp",
               "framegeneration/fsr3/internal/ffx_provider_fsr3framegeneration.cpp",
               "framegeneration/fsr3/internal/ffx_frameinterpolation.cpp", "framegeneration/fsr3/internal/ffx_opticalflow.cpp",
               "framegeneration/fsr3/internal/ffx_frameinterpolation_shaderblobs.cpp",
               "framegeneration/fsr3/internal/ffx_opticalflow_shaderblobs.cpp"]
    srcs = [os.path.join(src, s) for s in sources] + [os.path.join(HERE, "ffx_linux_glue.cpp")]
    flags = [*a.cxxflags.split(), "-std=c++20", "-fPIC", "-fvisibility=hidden", "-DFFX_BACKEND_VK=1", "-DFFX_FRAMEGENERATION=1",
             "-DFFX_GCC=1", "-DFFXL_FG=1",
             "-I" + gen, "-I" + os.path.abspath(a.vk_include), "-I" + os.path.join(src, "api/include"),
             "-I" + os.path.join(src, "api/internal"), "-I" + os.path.join(src, "framegeneration/include"),
             "-I" + os.path.join(src, "framegeneration/fsr3/include"), "-I" + os.path.join(src, "backend/vk"),
             "-include", os.path.join(HERE, "ffx_linux_compat.h"), "-Wno-nested-anon-types", "-Wno-gnu-anonymous-struct",
             "-Wno-deprecated-declarations"]
    objs = []

    def cc(s):
        o = os.path.join(obj, os.path.basename(s) + ".o")
        r = subprocess.run([a.cxx, *flags, "-c", s, "-o", o], capture_output=True, text=True)
        return o, s, r

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        bad = 0
        for o, s, r in ex.map(cc, srcs):
            if r.returncode != 0:
                bad += 1
                print(f"== {s}\n" + (r.stdout + r.stderr)[-6000:])
            objs.append(o)
    if bad:
        sys.exit(f"{bad} source files failed")
    so = os.path.join(out, "libffx_fg_vk.so")
    # no libvulkan at link time (as the upscaler's library): the glue resolves the backend's Vulkan calls at run time;
    # -Bsymbolic: the FSR API's entry points inside this library bind to its own, whatever else the process has loaded
    # (libffx_fsr3_vk.so exports the same names)
    r = subprocess.run([a.cxx, "-shared", *a.ldflags.split(), "-o", so + ".part", *objs, "-Wl,--no-undefined", "-Wl,-Bsymbolic",
                        "-Wl,-soname,libffx_fg_vk.so", "-ldl", "-lpthread"], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("link failed:\n" + (r.stdout + r.stderr)[-6000:])
    os.replace(so + ".part", so)
    print("built", so)
    if a.install:
        dst = os.path.join(a.install, "libffx_fg_vk.so")
        shutil.copy2(so, dst + ".part")
        os.replace(dst + ".part", dst)
        print("  beside the game program:", dst)
        lic = os.path.join(os.path.abspath(a.sdk), "Kits", "FidelityFX", "docs", "license.md")
        if os.path.isfile(lic):
            shutil.copy2(lic, os.path.join(a.install, "amd_fidelityfx_LICENSE.md"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sdk", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--vk-include", required=True)
    ap.add_argument("--cxx", default="clang++")
    ap.add_argument("--cxxflags", default="-O2")
    ap.add_argument("--dxc", default="")
    ap.add_argument("--glslang", default="")
    ap.add_argument("--spirv-env", default="vulkan1.1")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--ldflags", default="")
    ap.add_argument("--install", default="")
    ap.add_argument("--optional", action="store_true",
                    help="the game's build: a failure is a note, not an error (Frame generation then says it is not "
                         "available); a stale library in --install is removed")
    ap.add_argument("--stamp", default="")
    a = ap.parse_args()
    if a.optional:
        try:
            build(a)
        except SystemExit as e:
            if e.code not in (0, None):
                msg = e.code if isinstance(e.code, str) else f"exit {e.code}"
                print("note: AMD FSR 3 frame generation for Linux (libffx_fg_vk.so) was not built; the Frame generation "
                      "option then says it is not available. Why:\n" + "\n".join(str(msg).splitlines()[-12:]))
                if a.install and os.path.exists(os.path.join(a.install, "libffx_fg_vk.so")):
                    os.remove(os.path.join(a.install, "libffx_fg_vk.so"))
        except Exception as e:
            print(f"note: AMD FSR 3 frame generation for Linux was not built ({type(e).__name__}: {e})")
            if a.install and os.path.exists(os.path.join(a.install, "libffx_fg_vk.so")):
                os.remove(os.path.join(a.install, "libffx_fg_vk.so"))
    else:
        build(a)
    if a.stamp:
        with open(a.stamp, "w") as f:
            f.write("done\n")


if __name__ == "__main__":
    main()
