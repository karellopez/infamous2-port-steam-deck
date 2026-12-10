"""The game module's PGO profile, trained ONCE at release on the port's PC and shipped to players (2026-12-07).

    python -I tools/module_profile.py export  --profdata work/pgo/<name>-mod.profdata --out <dir>/Infamous2Game.proftext
    python -I tools/module_profile.py prepare --text <...>/Infamous2Game.proftext[.gz] --out work/pgo-setup/release-<sha>.profdata
                                              [--abi itanium]
    python -I tools/module_profile.py check   --profdata <file.profdata> [--port work/port] [--jobs 8] [--host linux]
    python -I tools/module_profile.py asset [--key engine_profile]   (Linux setup: "<url> <sha256> <name>" of the release's
                                              profile, or nothing)

Players' Setup never runs the game: the release's module profile comes inside the prebuilt-engine zip
(tools/make_slim_assets.py --module-profile, SHA-256 checked like the engine), and Setup compiles the game module with
it (-fprofile-use). Why one profile fits every player: the build accepts only the 1.04 code (rebuild_win.py PPU_HASH;
every supported disc and PSN version has it) and the lift is deterministic, so a player's lifted functions have the
same names (func_<address>) and the same control flow (the profile's per-function hash) as ours at the same port
commit. A function whose code changed since the training (a later commit, another firmware's libsre) just compiles
without its counts, as before.

export   llvm-profdata's TEXT form of the profile, checked line by line: function names, the compiler's control-flow
         hashes and execution counts, nothing else (no game bytes, no code: lines are names of at most 1,024 printable
         characters, numbers, or "name:count" pairs of the indirect-call value profile). Text, so anyone can read what
         is in it; about 12 MB, about 1 MB zipped. (1,024, not 200: a profile trained on Linux has Itanium C++ names,
         and the engine's std:: template functions run to ~320 characters; 200 refused the whole profile.)
prepare  Setup's side: the text back into the indexed .profdata clang reads (llvm-profdata merge, about a second).
         --abi itanium (Linux, tools/setup.sh): ONE profile serves both systems. It is trained on Windows, where the
         lifted PPU functions carry MSVC names (?func_00010200@@YAXPEAUppu_context@@@Z); Linux names the same function
         _Z13func_00010200P11ppu_context. Every lifted PPU function has that one signature, so the names are rewritten
         by rule (and a C function's __vectorcall suffix "@@24" is dropped); the SPU code is C, its names are the same
         on both. The control-flow hashes match where the compiled code is the same (check --host linux counts it);
         a function whose code differs just gets no counts.
check    a developer check: compiles every module unit with the profile and counts the functions that found no
         record ("no profile data") or a changed one ("hash mismatch"), with the warnings the normal build hides.
         --host linux: the Linux module's flags (build_module.linux_flags); on Windows cross-compiled for
         x86_64-linux-gnu against work/crossplat/sysroot (PORT_LINUX_SYSROOT), as tools/linux_syncheck.py does.
asset    the module_profile entry of tools/slim_assets.json: the same text gzipped, a release asset of its own
         (tools/make_slim_assets.py), so Linux, which compiles its own engine, does not download the Windows engine zip.
         --key engine_profile: the same for an engine profile (Linux compiles the engine too: tools/setup.sh gives it
         to PORT_ENGINE_PGO). An entry of the same form; a release without one ships none (nothing printed).
         "only_on": "steam-deck" in an entry (2026-12-09, the Steam Deck fork's profiles): that profile is for a Steam
         Deck only (board vendor Valve, the check tools/setup.sh's engine flags use). Elsewhere asset prints
         "only_on steam-deck <name>" instead of its URL, and setup neither downloads nor uses it. An entry without
         the key: every PC, as before. PORT_TEST_BOARD_VENDOR=<text> stands for the board vendor (tests only).
"""
import argparse
import gzip
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HEADER = ("# inFAMOUS 2 port: the game module's PGO counts (llvm-profdata text format), trained once at release on the\n"
          "# port's PC (tools/pgo_release.ps1). Function names, control-flow hashes and execution counts only.\n")
NAME = re.compile(r"^[\x21-\x7e]{1,1024}$")
VALUE = re.compile(r"^(\*\* External Symbol \*\*|[\x21-\x7e]{1,1024}):\d+$")


def llvm_profdata(arg=None):
    if arg:
        return arg
    for p in (os.environ.get("PORT_LLVM"), os.path.join(ROOT, "tools-cache", "slim", "llvm"), r"C:\Program Files\LLVM"):
        if p:
            exe = os.path.join(p, "bin", "llvm-profdata.exe" if os.name == "nt" else "llvm-profdata")
            if os.path.isfile(exe):
                return exe
    return "llvm-profdata"


def open_text(path):
    """a text profile, plain or gzipped (the Linux release asset)"""
    if path.endswith(".gz"):
        return gzip.open(path, "rt", encoding="ascii", errors="strict", newline="\n")
    return open(path, encoding="ascii", errors="strict", newline="\n")


def validate(path):
    """(functions, lines) of a text profile that holds names, hashes and counts only; SystemExit otherwise"""
    funcs = n = 0
    prev = ""
    with open_text(path) as f:
        for n, line in enumerate(f, 1):
            s = line.rstrip("\r\n")   # llvm-profdata merge --text on Windows writes CRLF (export rewrites it as LF)
            if not s or s.startswith("#") or (s.startswith(":") and s[1:].replace("_", "").isalnum()):
                pass
            elif s.isdigit():
                pass
            elif VALUE.match(s):
                pass
            elif NAME.match(s):
                funcs += prev == "" or prev.startswith("#") or prev.startswith(":")
            else:
                raise SystemExit(f"module_profile: {path}:{n}: not a name, hash or count: {s[:80]!r}")
            prev = s
    return funcs, n


def export(profdata, out, tool):
    tmp = out + ".tmp"
    subprocess.run([tool, "merge", "--text", "-o", tmp, profdata], check=True)
    funcs, n = validate(tmp)
    with open(tmp, encoding="ascii") as f:
        body = f.read()
    with open(out, "w", encoding="ascii", newline="\n") as f:
        f.write(HEADER + body)
    os.remove(tmp)
    print(f"  module profile: {out}: {funcs} functions, {n} lines, {os.path.getsize(out) / 1048576:.1f} MB "
          f"(names, hashes and counts only)")


MSVC_PPU = re.compile(r"^\?([A-Za-z_][A-Za-z0-9_]*)@@YAXPEAUppu_context@@@Z$")   # void name(struct ppu_context *)
VECTORCALL = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*)@@\d+$")                       # a C __vectorcall function


def itanium_name(name):
    """the Linux (Itanium C++ ABI) PGO name of a Windows one; None = no rule (that record is left out)"""
    head, sep, fn = name.rpartition(";")   # "file;name": a static function (static-func-full-module-prefix=false)
    m = MSVC_PPU.match(fn)
    if m:
        fn = "_Z%d%sP11ppu_context" % (len(m.group(1)), m.group(1))
    elif fn.startswith("?"):
        return None
    else:
        v = VECTORCALL.match(fn)
        if v:
            fn = v.group(1)
    return head + sep + fn


def to_itanium(text, out):
    """the text profile with Linux names: (records kept, records left out)"""
    kept = dropped = 0
    with open_text(text) as f:
        blocks = f.read().split("\n\n")
    res = []
    for b in blocks:
        lines = b.split("\n")
        i = 0
        while i < len(lines) and (not lines[i] or lines[i].startswith("#") or lines[i].startswith(":")):
            i += 1   # the first block: the header comment and the flags (":ir")
        if i + 1 >= len(lines) or not lines[i + 1].startswith("# Func Hash"):
            res.append(b)
            continue
        new = itanium_name(lines[i])
        if new is None:
            dropped += 1
            res.append("\n".join(lines[:i]))   # keep the first block's header lines
            continue
        lines[i] = new
        for j in range(i + 2, len(lines)):   # the indirect-call targets' "name:count" lines
            if VALUE.match(lines[j]) and not lines[j].startswith("**"):
                nm, _, cnt = lines[j].rpartition(":")
                lines[j] = (itanium_name(nm) or nm) + ":" + cnt
        res.append("\n".join(lines))
        kept += 1
    with open(out, "w", encoding="ascii", newline="\n") as f:
        f.write("\n\n".join(r for r in res if r))
        f.write("\n")
    return kept, dropped


def prepare(text, out, tool, abi="msvc"):
    validate(text)
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    src, note = text, ""
    if text.endswith(".gz") or abi == "itanium":
        src = out + ".txt"
        if abi == "itanium":
            kept, dropped = to_itanium(text, src)
            note = f" ({kept} functions, Linux names" + (f"; {dropped} with no rule left out" if dropped else "") + ")"
        else:
            with open_text(text) as f, open(src, "w", encoding="ascii", newline="\n") as g:
                g.write(f.read())
    try:
        subprocess.run([tool, "merge", "-o", out, src], check=True)
    finally:
        if src != text:
            os.remove(src)
    print(f"  module profile ready: {out}{note}")


BOARD_VENDOR = "/sys/devices/virtual/dmi/id/board_vendor"


def steam_deck():
    """a Steam Deck: the board vendor is Valve (tools/setup.sh's engine flags check the same file). Tests only:
    PORT_TEST_BOARD_VENDOR=<text> stands for the file's content (=none: another PC's path, on a Deck)."""
    v = os.environ.get("PORT_TEST_BOARD_VENDOR")
    if v is None:
        try:
            with open(BOARD_VENDOR, encoding="utf-8", errors="replace") as f:
                v = f.read()
        except OSError:
            v = ""
    return v.rstrip("\n") == "Valve"


ONLY_ON = {"steam-deck": steam_deck}   # an entry's "only_on" values; an unknown value matches no PC


def asset(key="module_profile"):
    """Linux setup: the release's module profile ("<url> <sha256> <name>"), from tools/slim_assets.json's
    "module_profile" (a key of its own, not in "assets": Windows' Setup takes the copy inside the engine zip), or its
    engine profile ("engine_profile"); nothing when the manifest has none. PORT_SETUP_RELEASES=<base url> as for Windows' assets (tools/slim_tools.ps1).
    An entry for one kind of PC only ("only_on") on another PC: "only_on <value> <name>" (no URL: not downloaded)."""
    try:
        with open(os.path.join(ROOT, "tools", "slim_assets.json"), encoding="utf-8") as f:
            m = json.load(f)
    except (OSError, ValueError):
        return
    e = m.get(key) or {}
    rel = e.get("release") or m.get("release")
    if e.get("name") and e.get("sha256") and rel:
        only = e.get("only_on")
        if only and not ONLY_ON.get(only, lambda: False)():
            print("only_on", only, e["name"])
            return
        # (release v0.6.4-deck2) the Steam Deck fork's releases hold its profiles; Windows' assets stay upstream's
        base = (os.environ.get("PORT_SETUP_RELEASES") or "https://github.com/karellopez/infamous2-port-steam-deck/releases/download").rstrip("/")
        print(f"{base}/{rel}/{e['name']}", e["sha256"].lower(), e["name"])


def check(profdata, port, jobs, host):
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import build_module as bm
    from concurrent.futures import ThreadPoolExecutor
    tk = os.path.join(ROOT, "engine")
    linux = host == "linux"
    llvm = os.environ.get("PORT_LLVM") or (r"C:\Program Files\LLVM" if os.name == "nt" else "/usr")

    class A:
        lift_opt, spu_arch = "/clang:-O2;/arch:AVX2;/GS-", "/arch:AVX2;-DSPU_LS_FASTPATH=1;-DSPU_FLOAT_RZ_ONLY=1"
        no_direct, msvc_env, xdata, kit, static = False, False, None, "check", []
        pgo = "use:" + profdata
    cross = []
    if linux:   # rebuild_win.py LINUX_LIFT_OPT / LINUX_SPU_ARCH
        A.lift_opt = "-O2;-march=x86-64-v3;-fno-stack-protector"
        A.spu_arch = "-march=x86-64-v3;-fno-stack-protector;-DSPU_LS_FASTPATH=1;-DSPU_FLOAT_RZ_ONLY=1"
        cc = os.path.join(llvm, "bin", "clang.exe" if os.name == "nt" else "clang")
        if os.name == "nt":
            sysroot = os.environ.get("PORT_LINUX_SYSROOT") or os.path.join(ROOT, "work", "crossplat", "sysroot")
            if not os.path.isdir(sysroot):   # a worktree (wt-proj/<name>): the main checkout's
                sysroot = os.path.join(os.path.dirname(os.path.dirname(ROOT)), "work", "crossplat", "sysroot")
            cross = ["--target=x86_64-linux-gnu", "--sysroot=" + sysroot.replace("\\", "/")]
    else:
        cc = os.path.join(llvm, "bin", "clang-cl.exe")
    tus = [t for t in bm.sources(port, tk, host) if t[0] in ("ppu", "spu")]
    tmp = tempfile.mkdtemp(prefix="mprof-")
    miss, mism = [], []

    def one(t):
        group, src = t
        obj = os.path.join(tmp, "%d.o" % abs(hash(src)))
        warn = ["-mllvm", "-pgo-warn-missing-function", "-Wno-everything", "-Wbackend-plugin"]
        if linux:
            fl = [f for f in bm.linux_flags(group, port, tk, A, src) if f not in ("/w", "-w")] + cross + warn
            cmd = [cc] + fl + ["-c", "-o", obj, src]
        else:
            fl = [f for f in bm.win_flags(group, port, tk, A) if f not in ("/w", "-w")] + warn
            cmd = [cc] + fl + ["/c", "/Fo" + obj, src]
        p = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
        try:
            os.remove(obj)
        except OSError:
            pass
        return src, p.returncode, p.stderr
    with ThreadPoolExecutor(jobs) as ex:
        for src, rc, err in ex.map(one, tus):
            for ln in err.splitlines():
                if "no profile data available for function" in ln:
                    miss.append(ln)
                elif "hash mismatch" in ln or "control flow change" in ln:
                    mism.append(ln)
            if rc:
                print(f"  {os.path.basename(src)}: clang exit {rc}")
    show = subprocess.run([llvm_profdata(None), "show", profdata], capture_output=True, text=True).stdout
    total = re.search(r"Total functions: (\d+)", show)
    if miss or mism:
        with open(os.path.join(tmp, "unmatched.txt"), "w", encoding="utf-8") as f:
            f.write("\n".join(miss + mism) + "\n")
        print(f"  the unmatched functions: {os.path.join(tmp, 'unmatched.txt')}")
    print(f"  {len(tus)} units ({host}); profile records {total.group(1) if total else '?'}; compiled functions with no record: "
          f"{len(miss)}; with a changed control flow (record dropped): {len(mism)}")
    for ln in mism[:10]:
        print("   ", ln.strip()[:200])


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("cmd", choices=("export", "prepare", "check", "asset"))
    ap.add_argument("--profdata")
    ap.add_argument("--text")
    ap.add_argument("--out")
    ap.add_argument("--port", default=os.path.join(ROOT, "work", "port"))
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--llvm-profdata")
    ap.add_argument("--abi", choices=("msvc", "itanium"), default="msvc")
    ap.add_argument("--key", choices=("module_profile", "engine_profile"), default="module_profile")
    ap.add_argument("--host", choices=("windows", "linux"), default="windows" if os.name == "nt" else "linux")
    a = ap.parse_args()
    if a.cmd == "asset":
        return asset(a.key)
    tool = llvm_profdata(a.llvm_profdata)
    if a.cmd == "export":
        if not (a.profdata and a.out):
            ap.error("export needs --profdata and --out")
        export(a.profdata, a.out, tool)
    elif a.cmd == "prepare":
        if not (a.text and a.out):
            ap.error("prepare needs --text and --out")
        prepare(a.text, a.out, tool, a.abi)
    else:
        if not a.profdata:
            ap.error("check needs --profdata")
        check(os.path.abspath(a.profdata), os.path.abspath(a.port), a.jobs, a.host)


if __name__ == "__main__":
    main()
