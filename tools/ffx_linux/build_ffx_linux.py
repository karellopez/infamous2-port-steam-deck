#!/usr/bin/env python3
"""Build AMD's FSR 3.1 upscaler (FSR SDK 2.4.0, MIT) for Linux as libffx_fsr3_vk.so (agent fsr1, 2026-12-10; fx2 2026-12-11).

AMD ships the FSR 3.1.6 upscaler's host code, its HLSL passes, the Vulkan backend and the FSR API layer as MIT source
(Kits/FidelityFX/docs/license.md), but not the pieces its Windows build makes or keeps elsewhere:
  * the shader permutation headers (SPIR-V + reflection) that AMD's own offline shader compiler writes;
  * the provider registry (GetProvider / GetProviderVersions) and the driver-side external provider type;
  * miniz.h (blob decompression; our blobs are not compressed) and git_hash_branch.h.
This script makes them on Linux:
  1. copies Kits/FidelityFX into <out>/src (the SDK itself is never changed) and applies small patches there
     (export macro, a never-valid external provider stand-in, messages to the callback off Windows, the 4-byte
     wchar_t context size, PS3RECOMP_FFX_FP16=0 = report no fp16 to the passes (a comparison switch));
  2. compiles every pass x permutation:
       with DXC (Microsoft's DirectXShaderCompiler, --dxc; AMD's own compiler for these passes) -- FP32 (FFX_HALF 0,
       shader model 6.0) for the plain tables and FP16 (FFX_HALF 1, shader model 6.2, -enable-16bit-types) for the
       16-bit tables, which AMD's backend picks on a GPU with shaderFloat16 (as AMD's own DLLs do on RDNA);
       or, without DXC, with glslang's HLSL front end (--glslang; FP32 only: glslang cannot compile the FP16 path) --
       the 16-bit tables then point at the FP32 blobs.
     The wave64 tables point at the same blobs as their wave32 twins: AMD's Vulkan backend reports shader model 5.1,
     so it never asks for the wave64 permutations (ffx_fsr3upscaler.cpp canForceWave64);
  3. reads each SPIR-V's bindings / names (a small SPIR-V reader) and writes the *_permutations.h headers;
  4. compiles the .so with tools/ffx_linux/ffx_linux_glue.cpp (the provider list: FSR 3.1.6 only; the 13 Vulkan calls
     the backend makes by name, resolved from the system's libvulkan.so.1 at run time, so the build needs no Vulkan
     library, only the headers).

usage: build_ffx_linux.py --sdk deps/fidelityfx-sdk-2.4.0 --out <dir> --vk-include deps/Vulkan-Headers/include
                          [--dxc deps/dxc-1.10.2611/bin/dxc] [--glslang glslangValidator] [--cxx clang++] [--jobs 4]
"""
import argparse, concurrent.futures, hashlib, os, re, shutil, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))

PASSES = ["autogen_reactive", "accumulate", "luma_pyramid", "prepare_reactivity", "prepare_inputs", "shading_change",
          "rcas", "shading_change_pyramid", "luma_instability", "debug_view", "accumulate_h0"]
# (fs3) pseudo-passes: the same pass file built with extra defines (accumulate_h0 = AMD's history reprojection at rest,
# picked by PS3RECOMP_FFX_HISTFIX=0; see copy_and_patch)
PASS_FILE = {"accumulate_h0": ("accumulate", ["-DFFX_PS3_HISTORY_LOAD=0"])}
OPTIONS = ["FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE", "FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT",
           "FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS", "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS",
           "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH", "FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING"]
VARIANTS = ["", "_wave64", "_16bit", "_wave64_16bit"]
# register shifts for the Vulkan bindings (one set: t / u / b / s must not collide); samplers at 320 + sN is what
# AMD's backend uses for its static samplers (ffx_vk.cpp SAMPLER_BINDING_SHIFT)
SHIFTS = ["--stb", "0", "--suavb", "64", "--scb", "128", "--ssb", "320"]


def patch_once(path, old, new):
    with open(path, encoding="utf-8", newline="") as f:
        s = f.read()
    n = s.count(old)
    if n != 1:
        sys.exit(f"patch: {path}: expected the text once, found it {n} times:\n{old[:200]}")
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(s.replace(old, new))


def copy_and_patch(sdk, src):
    kit = os.path.join(sdk, "Kits", "FidelityFX")
    if os.path.exists(src):
        shutil.rmtree(src)
    shutil.copytree(kit, src, ignore=shutil.ignore_patterns("signedbin", "docs", "dx12", "*.dll", "*.lib"))
    patch_once(os.path.join(src, "api/include/ffx_api.h"),
               "#define FFX_API_ENTRY __declspec(dllexport)",
               "#if defined(_WIN32)\n#define FFX_API_ENTRY __declspec(dllexport)\n#else  /* fsr1: Linux build */\n"
               "#define FFX_API_ENTRY __attribute__((visibility(\"default\")))\n#endif")
    patch_once(os.path.join(src, "api/internal/ffx_provider.h"),
               "struct InternalContextHeader\n",
               "/* fsr1 (Linux build): AMD's driver-side external provider (an override the AMD Windows driver may offer)\n"
               " * has no Linux counterpart and its type is not in the SDK: a stand-in that is never valid, so only the\n"
               " * providers built into this library are used. */\n"
               "class ffxProviderExternal final : public ffxProvider\n{\npublic:\n"
               "    ffxProviderExternal(void* device, uint64_t descType) : ffxProvider(0, 0, \"\") { (void)device; (void)descType; }\n"
               "    bool Valid() const { return false; }\n"
               "    bool CanProvide(uint64_t) const override { return false; }\n"
               "    bool IsSupported(void*) const override { return false; }\n"
               "    ffxReturnCode_t CreateContext(ffxContext*, ffxCreateContextDescHeader*, Allocator&) override { return FFX_API_RETURN_NO_PROVIDER; }\n"
               "    ffxReturnCode_t DestroyContext(ffxContext*, Allocator&) override { return FFX_API_RETURN_NO_PROVIDER; }\n"
               "    ffxReturnCode_t Configure(ffxContext*, const ffxConfigureDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }\n"
               "    ffxReturnCode_t Query(ffxContext*, ffxQueryDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }\n"
               "    ffxReturnCode_t Dispatch(ffxContext*, const ffxDispatchDescHeader*) const override { return FFX_API_RETURN_NO_PROVIDER; }\n"
               "};\n\nstruct InternalContextHeader\n")
    patch_once(os.path.join(src, "api/internal/ffx_message.cpp"),
               "#else\n    FFX_UNUSED(type);\n    FFX_UNUSED(message);\n",
               "#else  /* fsr1: Linux build: to the application's callback */\n"
               "    if (s_messageCallback && s_debugLevel >= type + 1u)\n        s_messageCallback(type, message);\n")
    # the context's opaque size is set for Windows' 2-byte wchar_t; its pipelines keep wchar_t names, 4 bytes here
    patch_once(os.path.join(src, "upscalers/fsr3/include/ffx_fsr3upscaler.h"),
               "#define FFX_FSR3UPSCALER_CONTEXT_SIZE (FFX_SDK_DEFAULT_CONTEXT_SIZE)",
               "#define FFX_FSR3UPSCALER_CONTEXT_SIZE (FFX_SDK_DEFAULT_CONTEXT_SIZE * 2)  /* fsr1: Linux, 4-byte wchar_t */")
    # (fs3, 2026-12-11) the history at rest: AMD's reprojection resamples the previous output through its 4x4 Lanczos
    # sampler (HistorySample) every frame; on the Deck (RADV, DXC and glslang builds alike) that blurs it a little even
    # where the vector is exactly zero, and at rest the blur adds up frame after frame (fs3: the plaza at rest kept
    # 21-35 % of FSR 2.2's fine detail; loading the history texel itself there: 90-100 %). Where the vector is exactly
    # zero and the output size did not change, the reprojection IS that texel: load it. FFX_PS3_HISTORY_LOAD=0 = AMD's
    # (the accumulate pass is built both ways; PS3RECOMP_FFX_HISTFIX=0 picks AMD's at run time, shaderblobs below).
    patch_once(os.path.join(src, "upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_reproject.h"),
               "void ReprojectHistoryColor(const AccumulationPassCommonParams params, FFX_PARAMETER_INOUT AccumulationPassData data)\n",
               "#ifndef FFX_PS3_HISTORY_LOAD\n#define FFX_PS3_HISTORY_LOAD 1\n#endif\n"
               "void ReprojectHistoryColor(const AccumulationPassCommonParams params, FFX_PARAMETER_INOUT AccumulationPassData data)\n")
    for half in ("FfxFloat32x4(HistorySample16(params.fReprojectedHrUv, PreviousFrameUpscaleSize()))",
                 "HistorySample(params.fReprojectedHrUv, PreviousFrameUpscaleSize())"):
        patch_once(os.path.join(src, "upscalers/fsr3/include/gpu/fsr3upscaler/ffx_fsr3upscaler_reproject.h"),
                   f"    const FfxFloat32x4 fReprojectedHistory = {half};\n",
                   f"    FfxFloat32x4 fReprojectedHistory = {half};\n"
                   "#if FFX_PS3_HISTORY_LOAD   /* fs3 (build_ffx_linux.py): at rest the history texel itself */\n"
                   "    if (params.fMotionVector.x == 0.0f && params.fMotionVector.y == 0.0f &&\n"
                   "        all(PreviousFrameUpscaleSize() == UpscaleSize()))\n"
                   "        fReprojectedHistory = LoadHistory(params.iPxHrPos);\n"
                   "#endif\n")
    patch_once(os.path.join(src, "upscalers/fsr3/internal/ffx_fsr3upscaler_shaderblobs.cpp"),
               "#include <ffx_fsr3upscaler_accumulate_pass_permutations.h>\n",
               "#include <ffx_fsr3upscaler_accumulate_pass_permutations.h>\n"
               "#include <ffx_fsr3upscaler_accumulate_h0_pass_permutations.h>        /* fs3: AMD's history reprojection */\n"
               "#include <ffx_fsr3upscaler_accumulate_h0_pass_16bit_permutations.h>\n"
               "#include <stdlib.h>\n"
               "static int ffxl_histfix_off(void)   /* fs3: PS3RECOMP_FFX_HISTFIX=0 = AMD's reprojection at rest too */\n"
               "{ static int v = -1; if (v < 0) { const char* e = getenv(\"PS3RECOMP_FFX_HISTFIX\"); v = e && *e == '0'; } return v; }\n")
    patch_once(os.path.join(src, "upscalers/fsr3/internal/ffx_fsr3upscaler_shaderblobs.cpp"),
               "    ffx_fsr3upscaler_accumulate_pass_PermutationKey key;\n\n    POPULATE_PERMUTATION_KEY(permutationOptions, key);\n",
               "    ffx_fsr3upscaler_accumulate_pass_PermutationKey key;\n\n    POPULATE_PERMUTATION_KEY(permutationOptions, key);\n"
               "    if (ffxl_histfix_off()) {   /* fs3: the same permutation, built with FFX_PS3_HISTORY_LOAD=0 */\n"
               "        if (is16bit) {\n"
               "            const int32_t tableIndex = g_ffx_fsr3upscaler_accumulate_h0_pass_16bit_IndirectionTable[key.index];\n"
               "            return POPULATE_SHADER_BLOB_FFX(g_ffx_fsr3upscaler_accumulate_h0_pass_16bit_PermutationInfo, tableIndex);\n"
               "        }\n"
               "        const int32_t tableIndex = g_ffx_fsr3upscaler_accumulate_h0_pass_IndirectionTable[key.index];\n"
               "        return POPULATE_SHADER_BLOB_FFX(g_ffx_fsr3upscaler_accumulate_h0_pass_PermutationInfo, tableIndex);\n"
               "    }\n")
    # (fx2) PS3RECOMP_FFX_FP16=0: the backend reports no fp16, so the passes take the FP32 permutations (a comparison
    # switch; the default is AMD's own choice: FP16 wherever the GPU has shaderFloat16)
    patch_once(os.path.join(src, "backend/vk/ffx_vk.cpp"),
               "            deviceCapabilities->fp16Supported = (bool)shaderFloat18Int8Features.shaderFloat16;\n",
               "            deviceCapabilities->fp16Supported = (bool)shaderFloat18Int8Features.shaderFloat16;\n"
               "            {   /* fx2 (Linux build): PS3RECOMP_FFX_FP16=0 = the FP32 passes (a comparison switch) */\n"
               "                const char* e = getenv(\"PS3RECOMP_FFX_FP16\");\n"
               "                if (e && *e == '0') deviceCapabilities->fp16Supported = false;\n"
               "            }\n")
    # (fx3, 2026-12-11) the backend's memory type pick (findMemoryTypeIndex) takes the LAST type with the asked-for flags;
    # RADV on the Steam Deck lists after the plain device-local types one that is DEVICE_LOCAL | DEVICE_COHERENT_AMD |
    # DEVICE_UNCACHED_AMD (type 7: GPU caches bypassed, meant for debugging tools; the spec forbids allocating it without
    # the deviceCoherentMemory feature, which the game does not turn on). AMD's internal images went there: every access
    # uncached, the atomic passes 10-30x slower (measured: frame generation's GAME_MOTION_VECTOR_FIELD 14.7 ms a frame).
    # Never those types; PS3RECOMP_FFX_MEMFIX=0 = AMD's pick as it was (a comparison switch).
    patch_once(os.path.join(src, "backend/vk/ffx_vk.cpp"),
               "        if ((memRequirements.memoryTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & requestedProperties)) {\n",
               "        if ((memRequirements.memoryTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & requestedProperties)) {\n"
               "            {   /* fx3 (Linux build): never the AMD device-coherent / uncached types (PS3RECOMP_FFX_MEMFIX=0: as AMD) */\n"
               "                static int fix = -1;\n"
               "                if (fix < 0) { const char* e = getenv(\"PS3RECOMP_FFX_MEMFIX\"); fix = !(e && *e == '0'); }\n"
               "                if (fix && (memProperties.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD)))\n"
               "                    continue;\n"
               "            }\n")
    # MSVC's 64-bit literal suffix (0x...ui64) -> ull, wherever it is in the sources compiled here
    rx = re.compile(r"\b((?:0[xX][0-9A-Fa-f']+)|(?:[0-9][0-9']*))ui64\b")
    for root, _, files in os.walk(src):
        for fn in files:
            if fn.endswith((".cpp", ".h", ".hpp")):
                fp = os.path.join(root, fn)
                with open(fp, encoding="utf-8", errors="surrogateescape", newline="") as f:
                    s = f.read()
                t = rx.sub(r"\1ull", s)
                if t != s:
                    with open(fp, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
                        f.write(t)


# ---- SPIR-V reflection -------------------------------------------------------------------------------------------
def spirv_reflect(words):
    names, deco, types, consts, ptrs, variables = {}, {}, {}, {}, {}, []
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
        elif op in (25, 26, 27, 28, 29, 30):  # image / sampler / sampled image / array / runtime array / struct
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
                if tn.startswith("type."):   # DXC names the block type "type.<cbuffer>", the variable "<cbuffer>"
                    tn = tn[5:]
                out["cb"].append((tn or name, binding, count, space))
            else:
                sys.exit(f"reflect: storage buffer {name}: not expected in FSR 3.1's passes")
        elif op == 25:
            dim, sampled = args[1], args[5]
            if dim == 5:
                sys.exit(f"reflect: texel buffer {name}: not expected in FSR 3.1's passes")
            out["srvt" if sampled == 1 else "uavt"].append((name, binding, count, space))
        elif op == 26:
            out["smp"].append((name, binding, count, space))
        else:
            sys.exit(f"reflect: resource {name} of type op {op}: not expected")
    for k in out:
        out[k].sort(key=lambda r: r[1])
    return entry or "CS", out


# ---- shaders --------------------------------------------------------------------------------------------------------
EXTRA_DEFS = []
# DXC's register shifts: the same bindings as glslang's SHIFTS above (t 0, u 64, b 128, s 320; space 0)
DXC_SHIFTS = ["-fvk-t-shift", "0", "0", "-fvk-u-shift", "64", "0", "-fvk-b-shift", "128", "0", "-fvk-s-shift", "320", "0"]
# the two flavours: FP32 (the plain tables) and FP16 (the 16-bit tables; DXC only)
FLAVOURS = {"f32": ["-DFFX_HALF=0", "-DFFX_HLSL_SM=60"], "f16": ["-DFFX_HALF=1", "-DFFX_HLSL_SM=62"]}


def compile_one(job):
    tool, kind, src, pass_name, idx, flav, spv, spv_env = job
    pfile, pdefs = PASS_FILE.get(pass_name, (pass_name, []))
    shader = os.path.join(src, "upscalers/fsr3/internal/shaders", f"ffx_fsr3upscaler_{pfile}_pass.hlsl")
    defs = ["-DFFX_GPU=1", "-DFFX_HLSL=1", *FLAVOURS[flav], *pdefs]
    defs += [f"-D{o}={(idx >> b) & 1}" for b, o in enumerate(OPTIONS)] + EXTRA_DEFS
    incs = ["-I" + os.path.join(src, "upscalers/fsr3/include/gpu"), "-I" + os.path.join(src, "api/internal/gpu")]
    if kind == "dxc":
        cmd = [tool, "-spirv", "-fspv-target-env=" + spv_env, "-T", "cs_6_2" if flav == "f16" else "cs_6_0", "-E", "CS",
               *(["-enable-16bit-types"] if flav == "f16" else []), "-Wno-for-redefinition", "-Wno-ambig-lit-shift",
               *DXC_SHIFTS, *defs, *incs, shader, "-Fo", spv]
    else:
        cmd = [tool, "-V", "-D", "-e", "CS", "-S", "comp", "--target-env", spv_env, "--hlsl-iomap", *SHIFTS, *defs, *incs,
               shader, "-o", spv]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        return f"{pass_name} #{idx} {flav}: {kind} failed:\n" + (r.stdout + r.stderr)[-3000:]
    v = subprocess.run(["spirv-val", "--target-env", spv_env, spv], capture_output=True, text=True) \
        if shutil.which("spirv-val") else None
    if v is not None and v.returncode != 0:
        return f"{pass_name} #{idx} {flav}: spirv-val failed:\n" + (v.stdout + v.stderr)[-2000:]
    return None


def spirv_caps(words):
    """The SPIR-V capabilities a module declares (OpCapability operands)."""
    caps, i = set(), 5
    while i < len(words):
        op, n = words[i] & 0xFFFF, words[i] >> 16
        if n == 0:
            break
        if op == 17:
            caps.add(words[i + 1])
        i += n
    return caps


def c_list(vals, ctype):
    return "{ " + ", ".join(vals) + " }" if vals else None


def write_headers(src, spvdir, gen, flavours, compiler):
    os.makedirs(gen, exist_ok=True)
    blobs, blob_of = {}, {}
    order = []
    for fl in flavours:
        for p in PASSES:
            for idx in range(64):
                with open(os.path.join(spvdir, f"{p}_{idx}_{fl}.spv"), "rb") as f:
                    data = f.read()
                h = hashlib.sha256(data).hexdigest()[:16]
                if h not in blobs:
                    blobs[h] = data
                    order.append(h)
                blob_of[(p, idx, fl)] = h
    lines = ["/* generated by tools/ffx_linux/build_ffx_linux.py: FSR 3.1.6's passes as SPIR-V (" + compiler + ", "
             + ("FP32 SM 6.0 + FP16 SM 6.2" if "f16" in flavours else "FP32 SM 6.0") + ")",
             " * with their bindings; one copy of each distinct blob. */", "#pragma once", "#include <stdint.h>", "",
             "typedef struct ffx_linux_PermutationInfo {", "    const unsigned char* blobData; uint32_t blobSize; const char* entryName;",
             "    uint32_t numConstantBuffers, numSRVTextures, numUAVTextures, numSRVBuffers, numUAVBuffers, numSamplers, numRTAccelerationStructures;"]
    for k in ("constantBuffer", "srvTexture", "uavTexture", "srvBuffer", "uavBuffer", "sampler", "rtAccelerationStructure"):
        lines.append(f"    const char** {k}Names; const uint32_t* {k}Bindings; const uint32_t* {k}Counts; const uint32_t* {k}Spaces;")
    lines.append("} ffx_linux_PermutationInfo;\n")
    info = {}
    for h in order:
        data = blobs[h]
        words = struct.unpack("<%dI" % (len(data) // 4), data)
        entry, refl = spirv_reflect(words)
        lines.append(f"alignas(4) static const unsigned char g_ffxl_{h}[{len(data)}] = {{")
        for o in range(0, len(data), 32):
            lines.append("    " + ",".join(str(b) for b in data[o:o + 32]) + ",")
        lines.append("};")
        fields = []
        for key, kname in (("cb", "constantBuffer"), ("srvt", "srvTexture"), ("uavt", "uavTexture"), ("srvb", "srvBuffer"),
                           ("uavb", "uavBuffer"), ("smp", "sampler")):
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
    with open(os.path.join(gen, "ffx_fsr3upscaler_linux_blobs.h"), "w") as f:
        f.write("\n".join(lines) + "\n")
    for p in PASSES:
        base = f"ffx_fsr3upscaler_{p}_pass"
        for v in VARIANTS:
            fl = "f16" if ("16bit" in v and "f16" in flavours) else "f32"   # wave64 = its wave32 twin (see the top)
            uniq = []
            for idx in range(64):
                if blob_of[(p, idx, fl)] not in uniq:
                    uniq.append(blob_of[(p, idx, fl)])
            hl = [f"/* generated by tools/ffx_linux/build_ffx_linux.py ({base}{v}: {compiler}, "
                  + ("FP16, SM 6.2" if fl == "f16" else "FP32, SM 6.0") + (", the wave32 blobs" if "wave64" in v else "") + ") */",
                  "#pragma once", '#include "ffx_fsr3upscaler_linux_blobs.h"',
                  f"#ifndef FFXL_KEY_{base}", f"#define FFXL_KEY_{base}", f"typedef union {base}_PermutationKey {{", "    struct {"]
            hl += [f"        uint32_t {o} : 1;" for o in OPTIONS]
            hl += ["    };", "    uint32_t index;", f"}} {base}_PermutationKey;", "#endif"]
            hl.append(f"static const int32_t g_{base}{v}_IndirectionTable[64] = {{ "
                      + ", ".join(str(uniq.index(blob_of[(p, i, fl)])) for i in range(64)) + " };")
            hl.append(f"static const ffx_linux_PermutationInfo g_{base}{v}_PermutationInfo[{len(uniq)}] = {{")
            hl += ["    " + info[h] + "," for h in uniq]
            hl.append("};")
            with open(os.path.join(gen, f"{base}{v}_permutations.h"), "w") as f:
                f.write("\n".join(hl) + "\n")
    caps = {}
    for fl in flavours:
        c = set()
        for p in PASSES:
            for idx in range(64):
                d = blobs[blob_of[(p, idx, fl)]]
                c |= spirv_caps(struct.unpack("<%dI" % (len(d) // 4), d))
        caps[fl] = sorted(c)
    return len(order), sum(len(blobs[h]) for h in order), caps


def dxc_works(dxc):
    try:
        r = subprocess.run([dxc, "--version"], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None
    return (r.stdout + r.stderr).strip().splitlines()[0] if r.returncode == 0 and (r.stdout + r.stderr).strip() else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sdk", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--vk-include", required=True)
    ap.add_argument("--cxx", default="clang++")
    ap.add_argument("--cxxflags", default="-O2")
    ap.add_argument("--dxc", default="", help="Microsoft's DXC (bin/dxc): FP32 + FP16 passes, as AMD builds them")
    ap.add_argument("--glslang", default="", help="glslangValidator, when there is no DXC: FP32 passes only")
    ap.add_argument("--no-fp16", action="store_true", help="with DXC: FP32 only (the 16-bit tables point at FP32 blobs)")
    ap.add_argument("--spirv-env", default="vulkan1.1")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--skip-shaders", action="store_true")
    ap.add_argument("--shader-define", action="append", default=[], help="an extra -D for every pass (diagnosis)")
    ap.add_argument("--ldflags", default="", help="link flags (the game's build: -fuse-ld=lld)")
    ap.add_argument("--install", default="", help="copy the library here (beside the game program) when built")
    ap.add_argument("--optional", action="store_true",
                    help="the game's build: a failure is a note, not an error (the game then runs FSR 2.2 for FSR 3.1); "
                         "a stale library in --install is removed")
    ap.add_argument("--stamp", default="", help="written when done (built or, with --optional, not): the build's output")
    a = ap.parse_args()
    if a.optional:
        try:
            build(a)
        except SystemExit as e:
            msg = e.code if isinstance(e.code, str) else f"exit {e.code}"
            if e.code not in (0, None):
                print("note: AMD FSR 3.1 for Linux (libffx_fsr3_vk.so) was not built; the game runs FSR 2.2 when FSR 3.1 is "
                      "picked. Why:\n" + "\n".join(str(msg).splitlines()[-12:]))
                if a.install and os.path.exists(os.path.join(a.install, "libffx_fsr3_vk.so")):
                    os.remove(os.path.join(a.install, "libffx_fsr3_vk.so"))
        except Exception as e:   # (any other failure: the same, the game's build goes on)
            print(f"note: AMD FSR 3.1 for Linux was not built ({type(e).__name__}: {e}); the game runs FSR 2.2 for FSR 3.1")
            if a.install and os.path.exists(os.path.join(a.install, "libffx_fsr3_vk.so")):
                os.remove(os.path.join(a.install, "libffx_fsr3_vk.so"))
        if a.stamp:
            with open(a.stamp, "w") as f:
                f.write("done\n")
        return
    build(a)
    if a.stamp:
        with open(a.stamp, "w") as f:
            f.write("done\n")


def build(a):
    EXTRA_DEFS.extend("-D" + d for d in a.shader_define)
    out = os.path.abspath(a.out)
    src, spv, gen, obj = (os.path.join(out, d) for d in ("src", "spv", "gen", "obj"))
    for d in (spv, gen, obj):
        os.makedirs(d, exist_ok=True)
    copy_and_patch(os.path.abspath(a.sdk), src)
    with open(os.path.join(gen, "git_hash_branch.h"), "w") as f:
        f.write("/* generated by tools/ffx_linux/build_ffx_linux.py (the SDK's build writes its git hash here) */\n#pragma once\n")
    with open(os.path.join(gen, "miniz.h"), "w") as f:
        f.write("/* generated by tools/ffx_linux/build_ffx_linux.py: the blobs here are never compressed, so the\n"
                " * decompressor (ffx_blob_decompress.h) passes them through and never calls this. */\n#pragma once\n"
                "typedef unsigned char mz_uint8;\ntypedef unsigned long mz_ulong;\n#define MZ_OK 0\n"
                "static inline int mz_uncompress(mz_uint8*, mz_ulong*, const mz_uint8*, mz_ulong) { return -1; }\n")
    if not a.skip_shaders:
        dxc_ver = dxc_works(a.dxc) if a.dxc else None
        if a.dxc and not dxc_ver:
            print(f"note: DXC ({a.dxc}) does not run here: the FP32 passes through glslang instead")
        glslang = a.glslang or shutil.which("glslangValidator") or ""
        if dxc_ver:
            kind, tool, flavours, compiler = "dxc", a.dxc, (["f32"] if a.no_fp16 else ["f32", "f16"]), "DXC " + dxc_ver.split(":")[-1].strip()
        elif glslang:
            kind, tool, flavours, compiler = "glslang", glslang, ["f32"], "glslang"
        else:
            sys.exit("no shader compiler: neither DXC (--dxc) nor glslangValidator (--glslang / PATH)")
        jobs = [(tool, kind, src, p, i, fl, os.path.join(spv, f"{p}_{i}_{fl}.spv"), a.spirv_env)
                for fl in flavours for p in PASSES for i in range(64)]
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            errs = [e for e in ex.map(compile_one, jobs) if e]
        if errs:
            sys.exit("\n".join(errs[:3]) + f"\n({len(errs)} failures)")
        nb, sz, caps = write_headers(src, spv, gen, flavours, compiler)
        # what the engine must turn on for these passes (vk_ffxup.cpp reads it): 1 = FP16 passes (Float16 + Int16, picked by
        # AMD's backend whenever the GPU has shaderFloat16), 2 = compute derivative groups (DXC gives the pyramid passes'
        # quad operations DerivativeGroupLinearKHR: VK_KHR_compute_shader_derivatives)
        allcaps = set(c for fl in flavours for c in caps[fl])
        bflags = (1 if "f16" in flavours else 0) | (2 if 5350 in allcaps else 0)
        info = f"{compiler}, " + ("FP32 + FP16" if "f16" in flavours else "FP32") + " passes, FSR 3.1.6 (AMD FSR SDK 2.4.0)"
        with open(os.path.join(gen, "ffx_linux_build_info.h"), "w") as f:
            f.write("/* generated by tools/ffx_linux/build_ffx_linux.py */\n#pragma once\n"
                    f"#define FFXL_BUILD_FLAGS {bflags}u\n#define FFXL_BUILD_INFO \"{info}\"\n")
        print(f"shaders ({compiler}, {'+'.join(flavours)}, {a.spirv_env}): {len(jobs)} permutations compiled, {nb} distinct blobs, "
              f"{sz} bytes of SPIR-V; capabilities " + "; ".join(f"{fl} {caps[fl]}" for fl in flavours))
    sources = ["api/internal/ffx_api.cpp", "api/internal/ffx_assert.cpp", "api/internal/ffx_message.cpp",
               "api/internal/ffx_object_management.cpp", "api/internal/ffx_query_fallback.cpp",
               "backend/vk/ffx_vk.cpp", "backend/vk/ffx_backends_vk.cpp",
               "upscalers/fsr3/internal/ffx_provider_fsr3upscale.cpp", "upscalers/fsr3/internal/ffx_fsr3upscaler.cpp",
               "upscalers/fsr3/internal/ffx_fsr3upscaler_shaderblobs.cpp"]
    srcs = [os.path.join(src, s) for s in sources] + [os.path.join(HERE, "ffx_linux_glue.cpp")]
    flags = [*a.cxxflags.split(), "-std=c++20", "-fPIC", "-fvisibility=hidden", "-DFFX_BACKEND_VK=1", "-DFFX_UPSCALER=1", "-DFFX_GCC=1",
             "-I" + gen, "-I" + os.path.abspath(a.vk_include), "-I" + os.path.join(src, "api/include"),
             "-I" + os.path.join(src, "api/internal"), "-I" + os.path.join(src, "upscalers/fsr3/include"),
             "-include", os.path.join(HERE, "ffx_linux_compat.h"), "-Wno-nested-anon-types", "-Wno-gnu-anonymous-struct", "-Wno-deprecated-declarations"]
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
    so = os.path.join(out, "libffx_fsr3_vk.so")
    # (fx2) no libvulkan at link time: the glue resolves the backend's Vulkan calls from libvulkan.so.1 at run time
    r = subprocess.run([a.cxx, "-shared", *a.ldflags.split(), "-o", so + ".part", *objs, "-Wl,--no-undefined",
                        "-Wl,-soname,libffx_fsr3_vk.so", "-ldl", "-lpthread"], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("link failed:\n" + (r.stdout + r.stderr)[-6000:])
    os.replace(so + ".part", so)
    print("built", so)
    if a.install:
        dst = os.path.join(a.install, "libffx_fsr3_vk.so")
        shutil.copy2(so, dst + ".part")
        os.replace(dst + ".part", dst)
        print("  beside the game program:", dst)
        # AMD's licence (MIT) goes with the library, as with AMD's DLLs on Windows (amd_fidelityfx_LICENSE.md)
        lic = os.path.join(os.path.abspath(a.sdk), "Kits", "FidelityFX", "docs", "license.md")
        if os.path.isfile(lic):
            shutil.copy2(lic, os.path.join(a.install, "amd_fidelityfx_LICENSE.md"))


if __name__ == "__main__":
    main()
