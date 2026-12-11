#!/usr/bin/env python3
"""Fetch the files of AMD's FSR SDK 2.4.0 (MIT) that Linux's FSR 3.1 is built from (agent fx2, 2026-12-11).

tools/ffx_linux/build_ffx_linux.py builds libffx_fsr3_vk.so (the Upscaler row's "FSR 3.1" on Linux) from about 100 files of
the SDK's Kits/FidelityFX (the FSR API, the Vulkan backend, the FSR 3.1 upscaler and its HLSL passes) plus the licence;
the engine's vk_ffxup.cpp includes four of its headers. The whole repository is 559 MB (325 MB without its history,
mostly AMD's signed Windows DLLs and the samples), so tools/setup.sh fetches only these, at the release's commit, each
checked against its SHA-256 in tools/ffx_linux/sdk_files.txt (made from a clone of tag v2.4.0). A folder that already
has every file with the right SHA-256 (a full clone) is left as it is.

usage: fetch_sdk.py --dest deps/fidelityfx-sdk-2.4.0 [--jobs 8]      exit 0: all there; 1: something could not be had
"""
import argparse
import concurrent.futures
import hashlib
import os
import shutil
import sys
import urllib.request

REPO = "GPUOpen-LibrariesAndSDKs/FidelityFX-SDK"
COMMIT = "7539ae8b6568ad29ed78a753404351daf3b5cca7"   # tag v2.4.0 (AMD FSR SDK 2.4.0, 2026-10-28)
URL = "https://raw.githubusercontent.com/{repo}/{commit}/{path}"
HERE = os.path.dirname(os.path.abspath(__file__))


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 16), b""):
            h.update(b)
    return h.hexdigest()


def manifest():
    rows = []
    with open(os.path.join(HERE, "sdk_files.txt"), encoding="utf-8") as f:
        for ln in f:
            ln = ln.strip()
            if ln and not ln.startswith("#"):
                sha, path = ln.split(None, 1)
                if os.path.isabs(path) or ".." in path.split("/"):
                    sys.exit(f"fetch_sdk: a bad path in sdk_files.txt: {path}")
                rows.append((sha, path))
    return rows


def fetch(stage, sha, path):
    out = os.path.join(stage, *path.split("/"))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    url = URL.format(repo=REPO, commit=COMMIT, path=path)
    last = ""
    for _ in range(3):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "inFAMOUS2-port-setup"})
            with urllib.request.urlopen(req, timeout=60) as r:
                data = r.read()
            if hashlib.sha256(data).hexdigest() != sha:
                last = "wrong SHA-256"
                continue
            with open(out + ".part", "wb") as f:
                f.write(data)
            os.replace(out + ".part", out)
            return None
        except OSError as e:
            last = str(e)
    return f"{path}: {last}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dest", required=True)
    ap.add_argument("--jobs", type=int, default=8)
    a = ap.parse_args()
    rows = manifest()
    need = [(sha, p) for sha, p in rows
            if not (os.path.isfile(os.path.join(a.dest, *p.split("/"))) and sha256(os.path.join(a.dest, *p.split("/"))) == sha)]
    if need:
        # into a staging folder first, then all at once: a half-fetched SDK would make the engine's build include
        # headers that are not there (the build only checks for two of them), so either every file or none
        stage = a.dest.rstrip("/\\") + ".fetch"
        shutil.rmtree(stage, ignore_errors=True)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            errs = [e for e in ex.map(lambda r: fetch(stage, *r), need) if e]
        if errs:
            shutil.rmtree(stage, ignore_errors=True)
            print(f"  AMD FSR SDK 2.4.0: {len(errs)} of {len(need)} files could not be had, e.g. {errs[0]}")
            return 1
        for _, p in need:
            dst = os.path.join(a.dest, *p.split("/"))
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            os.replace(os.path.join(stage, *p.split("/")), dst)
        shutil.rmtree(stage, ignore_errors=True)
    print(f"  AMD FSR SDK 2.4.0 (FSR 3.1's source, MIT): {len(rows)} files ({len(need)} fetched now), checked")
    return 0


if __name__ == "__main__":
    sys.exit(main())
