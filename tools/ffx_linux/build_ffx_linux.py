#!/usr/bin/env python3
"""Build AMD's FSR 3.1 upscaler (FSR SDK 2.4.0, MIT) for Linux as libffx_fsr3_vk.so (agent fsr1, 2026-12-10).

AMD ships the FSR 3.1.6 upscaler's host code, its HLSL passes, the Vulkan backend and the FSR API layer as MIT source
(Kits/FidelityFX/docs/license.md), but not the pieces its Windows build makes or keeps elsewhere:
  * the shader permutation headers (SPIR-V + reflection) that AMD's own offline shader compiler writes;
  * the provider registry (GetProvider / GetProviderVersions) and the driver-side external provider type;
  * miniz.h (blob decompression; our blobs are not compressed) and git_hash_branch.h.
This script makes them on Linux:
  1. copies Kits/FidelityFX into <out>/src (the SDK itself is never changed) and applies three small patches there
     (export macro, a never-valid external provider stand-in, messages to the callback off Windows);
  2. compiles every pass x permutation with glslang's HLSL front end (the compiler the port already uses for
     FSR 2.2), shader model 6.0 types, FP32 (FFX_HALF 0); the wave64 and 16-bit tables point at the same blobs;
  3. reads each SPIR-V's bindings / names (a small SPIR-V reader) and writes the *_permutations.h headers;
  4. compiles the .so with tools/ffx_linux/ffx_linux_glue.cpp (the provider list: FSR 3.1.6 only).

usage: build_ffx_linux.py --sdk deps/fidelityfx-sdk-2.4.0 --out <dir> --vk-include deps/Vulkan-Headers/include
                          [--cxx clang++] [--glslang glslangValidator] [--jobs 4]
"""
import argparse, concurrent.futures, hashlib, os, re, shutil, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))

PASSES = ["autogen_reactive", "accumulate", "luma_pyramid", "prepare_reactivity", "prepare_inputs", "shading_change",
          "rcas", "shading_change_pyramid", "luma_instability", "debug_view"]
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
                out["cb"].append((names.get(t, name) or name, binding, count, space))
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


def compile_one(job):
    glslang, src, pass_name, idx, spv = job
    shader = os.path.join(src, "upscalers/fsr3/internal/shaders", f"ffx_fsr3upscaler_{pass_name}_pass.hlsl")
    defs = ["-DFFX_GPU=1", "-DFFX_HLSL=1", "-DFFX_HLSL_SM=60", "-DFFX_HALF=0"]
    defs += [f"-D{o}={(idx >> b) & 1}" for b, o in enumerate(OPTIONS)] + EXTRA_DEFS
    cmd = [glslang, "-V", "-D", "-e", "CS", "-S", "comp", "--target-env", "vulkan1.1", "--hlsl-iomap", *SHIFTS, *defs,
           "-I" + os.path.join(src, "upscalers/fsr3/include/gpu"), "-I" + os.path.join(src, "api/internal/gpu"),
           shader, "-o", spv]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        return f"{pass_name} #{idx}: glslang failed:\n" + (r.stdout + r.stderr)[-3000:]
    v = subprocess.run(["spirv-val", "--target-env", "vulkan1.1", spv], capture_output=True, text=True) \
        if shutil.which("spirv-val") else None
    if v is not None and v.returncode != 0:
        return f"{pass_name} #{idx}: spirv-val failed:\n" + (v.stdout + v.stderr)[-2000:]
    return None


def c_list(vals, ctype):
    return "{ " + ", ".join(vals) + " }" if vals else None


def write_headers(src, spvdir, gen):
    os.makedirs(gen, exist_ok=True)
    blobs, blob_of = {}, {}
    order = []
    for p in PASSES:
        for idx in range(64):
            with open(os.path.join(spvdir, f"{p}_{idx}.spv"), "rb") as f:
                data = f.read()
            h = hashlib.sha256(data).hexdigest()[:16]
            if h not in blobs:
                blobs[h] = data
                order.append(h)
            blob_of[(p, idx)] = h
    lines = ["/* generated by tools/ffx_linux/build_ffx_linux.py: FSR 3.1.6's passes as SPIR-V (glslang, HLSL SM 6.0, FP32)",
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
        uniq = []
        for idx in range(64):
            if blob_of[(p, idx)] not in uniq:
                uniq.append(blob_of[(p, idx)])
        for v in VARIANTS:
            hl = [f"/* generated by tools/ffx_linux/build_ffx_linux.py ({base}{v}: "
                  + ("the FP32 / wave-agnostic blobs, as the plain table" if v else "FP32, SM 6.0") + ") */",
                  "#pragma once", '#include "ffx_fsr3upscaler_linux_blobs.h"',
                  f"#ifndef FFXL_KEY_{base}", f"#define FFXL_KEY_{base}", f"typedef union {base}_PermutationKey {{", "    struct {"]
            hl += [f"        uint32_t {o} : 1;" for o in OPTIONS]
            hl += ["    };", "    uint32_t index;", f"}} {base}_PermutationKey;", "#endif"]
            hl.append(f"static const int32_t g_{base}{v}_IndirectionTable[64] = {{ "
                      + ", ".join(str(uniq.index(blob_of[(p, i)])) for i in range(64)) + " };")
            hl.append(f"static const ffx_linux_PermutationInfo g_{base}{v}_PermutationInfo[{len(uniq)}] = {{")
            hl += ["    " + info[h] + "," for h in uniq]
            hl.append("};")
            with open(os.path.join(gen, f"{base}{v}_permutations.h"), "w") as f:
                f.write("\n".join(hl) + "\n")
    return len(order), sum(len(blobs[h]) for h in order)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sdk", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--vk-include", required=True)
    ap.add_argument("--cxx", default="clang++")
    ap.add_argument("--cxxflags", default="-O2")
    ap.add_argument("--glslang", default="glslangValidator")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--skip-shaders", action="store_true")
    ap.add_argument("--shader-define", action="append", default=[], help="an extra -D for every pass (diagnosis)")
    a = ap.parse_args()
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
        jobs = [(a.glslang, src, p, i, os.path.join(spv, f"{p}_{i}.spv")) for p in PASSES for i in range(64)]
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            errs = [e for e in ex.map(compile_one, jobs) if e]
        if errs:
            sys.exit("\n".join(errs[:3]) + f"\n({len(errs)} failures)")
        nb, sz = write_headers(src, spv, gen)
        print(f"shaders: {len(jobs)} permutations compiled, {nb} distinct blobs, {sz} bytes of SPIR-V")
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
    r = subprocess.run([a.cxx, "-shared", "-o", so, *objs, "-Wl,--no-undefined", "-Wl,-soname,libffx_fsr3_vk.so",
                        "-l:libvulkan.so.1", "-ldl", "-lpthread"], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("link failed:\n" + (r.stdout + r.stderr)[-6000:])
    print("built", so)


if __name__ == "__main__":
    main()
