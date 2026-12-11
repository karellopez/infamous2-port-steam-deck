#!/usr/bin/env bash
# Linux Setup (tools/setup_build.ps1's counterpart): from your own copy of inFAMOUS 2 to a native
# Linux build, in this folder only (nothing is installed system-wide, no root needed).
#   tools/setup.sh --disc <your game> [--rap <license .rap>] [--disc-key <.dkey | .ird>] [--rpcs3 <RPCS3's folder>]
#                  [--rpcs3-bin <rpcs3 AppImage>] [--no-rpcs3] [--eboot <decrypted EBOOT.elf>] [--jobs N] [--no-desktop]
#                  [--pgo | --no-pgo] [--link-game | --copy-game]
#   --disc       your game, the same picks as Windows' Setup.exe (GitHub #124): the disc's folder (the one holding
#                PS3_GAME), the digital (PSN) version's NPUA80638 / NPEA00318 folder (for example RPCS3's
#                dev_hdd0/game/NPUA80638, or RPCS3's own folder), its .pkg file, or a disc image (.iso). A PSN copy, a
#                .pkg and an .iso are put into game/disc by tools/game_source.py (Setup.exe's own code); --game = --disc.
#   --rap        the PSN version's license, <CONTENT_ID>.rap (the file RPCS3 or your PS3 uses for this game). Not
#                needed when it is next to your game (or the .pkg), in game/gamedata/dev_hdd0/home/00000001/exdata, or
#                in RPCS3's dev_hdd0/home/<user>/exdata: setup finds it there. It is kept in the port's own exdata.
#   --disc-key   an encrypted disc image's key (.dkey or .ird); not needed beside the image or inside it (3K3Y)
# RPCS3 is not needed: the game's update (1.01 + 1.03 + 1.04, 236 MB) and the PS3 system software (197 MB, of
# which three firmware modules are kept) come from Sony's own servers (tools/sony_files.py), unpacked and
# decrypted with tools/ps3tool.py (downloaded from the port's GitHub when a zip came without it).
#   --rpcs3      optional: RPCS3's data folder (holding dev_hdd0/ and dev_flash/). When it has the 1.04
#                update and the firmware, they are copied from there instead (nothing to download).
#                Default: ~/.config/rpcs3 (the AppImage, EmuDeck), else the Flatpak's
#                ~/.var/app/net.rpcs3.RPCS3/config/rpcs3, when it holds dev_hdd0/
#   --rpcs3-bin  optional: the RPCS3 AppImage (or rpcs3 program), used to decrypt only when ps3tool cannot.
#                Default: rpcs3 on PATH, an rpcs3*.AppImage in ~/Applications (EmuDeck), else the Flatpak.
#   --no-rpcs3   do not look for RPCS3 at all
#   --eboot      an already decrypted 1.04 EBOOT.elf instead
#   --jobs       compile jobs (default: from the physical cores and the free memory, about 1 GB a job; PORT_JOBS too)
#   --link-game  use your game folder where it is (game/disc is a link to it): no copy, 15 GB less on this disk; the
#                folder (and the SD card or drive it is on) has to be there whenever you play. Nothing is ever written
#                into it (the game's update, its HDD data, saves and settings are in this folder either way).
#   --copy-game  copy your game folder into game/disc (the default): from then on the port needs nothing outside its
#                folder. The choice is remembered (work/setup-game); switching to --link-game deletes the copy only
#                when every file in it is also in your game folder with the same size.
#   (2026-12-07) Setup never runs the game: step 7 compiles the game module with the release's PGO profile (trained once
#                on the port's PC; a release asset, tools/module_profile.py) and says "  pgo: used (the release's
#                profile ...)". --pgo below is ignored unless PORT_TRAIN_PGO=1 (developers: the old training).
#   --pgo        "Optimise for this PC" (Setup.exe's checkbox; tools/setup_build.ps1 -Pgo): profile-guided
#                optimisation trained on this PC, 10 steps instead of 8 (steps 1-6 as below):
#                 7. translate the game, then compile a training build (instrumented: PORT_PGO=gen) -> work/port/build-train
#                 8. train it (engine + module): a new game plays by itself in a window for about 7 minutes, sound off (tools/pgo_train.py)
#                 9. compile the game with what it learned (PORT_PGO=use:<profile>)   10. the desktop launcher
#                PGO never makes setup fail: when the training build, the training or the optimised compile fails, the
#                game is compiled the normal way and the line "  pgo: not used: <why>" says why. The profile stays in
#                work/pgo-setup (never published); an update compiles with it and trains again only when hot code
#                changed. The choice is remembered (work/setup-pgo: ./setup.sh passes --pgo again); --no-pgo forgets it.
#                On Linux the engine is compiled here too, so the training build instruments both the engine and the
#                game module (PORT_ENGINE_PGO=gen; Windows trains the module only: its engine comes prebuilt), and step 9
#                compiles both with their profiles (work/pgo-setup/setup-<time>.profdata + engine-<time>.profdata).
#                Tests: PORT_PGO_TEST=fail:llvm|fail:trainbuild|fail:enginetrain|fail:compile|stale|stopafter:<s>,
#                PORT_PGO_KEEP_TRAIN=1 keeps the training build, PORT_PGO_TRAIN=<runs> picks the runs (tools/pgo_train.py:
#                opening, save, street, plaza; default: see pgo_runs below), PORT_PGO_ENGINE=0 trains the module only.
# Steps:
#   1. check this PC and the game; Python      6. Vulkan headers, SDL3, glslang -> deps/, tools-cache/sdl3
#      -> tools-cache/python                    7. translate and compile the game (15-60 min)
#   2. the build tools -> tools-cache/             -> work/port/build/Infamous2Recomp
#      (LLVM 22.1.8, the sysroot, CMake, Ninja)  8. a desktop launcher (~/.local/share/applications)
#      and the Python tools -> work/venv
#   3. your game copied (or linked: --link-game) into game/disc, its update and the firmware files into game/
#      (RPCS3's or Sony's)
#   4. the 1.04 EBOOT and the firmware modules decrypted -> eboot/EBOOT_upd104.elf, work/fw
#   5. (the Python tools: made in step 2)
# The same on every x86-64 distribution (SteamOS, Bazzite, Ubuntu, Fedora, Arch, ...), with nothing to install and no
# root: everything the build needs is downloaded into tools-cache/, pinned and SHA-256 checked (tools/buildenv.sh):
# Python 3.14 (python-build-standalone), the C/C++ headers and libraries (a sysroot of Ubuntu 22.04's glibc 2.35 and
# GCC 12 packages: clang --sysroot, libstdc++ and libgcc linked statically), LLVM, CMake, Ninja, SDL3 (built here from
# its official source and put beside the game program; or the system's), the Vulkan headers and glslang. This PC needs: a 64-bit x86 CPU with
# AVX2, glibc 2.35 or newer, a Vulkan driver, about 20 GB of free space, curl and tar. When the sysroot cannot be had
# or its compiler check fails here, setup builds the way it did before (the system's own headers and libraries; on
# SteamOS its own glibc, linux-api-headers and gcc packages: tools/libc_headers.sh, GitHub #81).
# Play with tools/play.sh (or the desktop launcher).
set -eu   # (no pipefail: 'ldconfig -p | grep -q' would fail on grep's early exit)
root="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
disc=""; rpcs3=""; rpcs3bin=""; eboot=""; desktop=1; norpcs3=0; pgo=0; gamemode=""; rap=""; disckey=""
# (specs, 2026-12-07) compile jobs from what Linux reports, never a timing: the physical cores (distinct package +
# core id in /sys, for the CPUs this process may use) and MemAvailable. One job = one clang on one lifted chunk: the
# largest peaked at 740 MB (789 MB in the PGO training build; measured once, 2026-12-07, on Windows: a compile's memory
# follows the code), so 1 GB a job, and 1.5 GB kept for the system. jobs = max(1, min(cores, (MemAvailable - 1.5 GB) /
# 1 GB)). Before: half the threads, at most 8. --jobs <n> or PORT_JOBS=<n> overrides.
jobs_cores=$(for c in $(awk '/^Cpus_allowed_list/{print $2}' /proc/$$/status 2>/dev/null | tr ',' ' ' | xargs -n1 2>/dev/null | awk -F- '{ if (NF == 2) for (i = $1; i <= $2; i++) print i; else print $1 }'); do
                 t=/sys/devices/system/cpu/cpu$c/topology
                 [ -r "$t/core_id" ] && echo "$(cat "$t/physical_package_id" 2>/dev/null || echo 0):$(cat "$t/core_id")"
             done | sort -u | wc -l)
[ "$jobs_cores" -ge 1 ] 2>/dev/null || jobs_cores=$(( $(nproc) / 2 ))
[ "$jobs_cores" -ge 1 ] || jobs_cores=1
jobs_free_mb=$(awk '/MemAvailable/{printf "%d", $2/1024}' /proc/meminfo 2>/dev/null || true)
[ "${jobs_free_mb:-0}" -gt 0 ] 2>/dev/null || jobs_free_mb=5632   # not reported: as if 4 jobs' worth were free
jobs_ram=$(( (${jobs_free_mb:-0} - 1536) / 1024 )); [ "$jobs_ram" -lt 1 ] && jobs_ram=1
jobs=$jobs_cores; [ "$jobs_ram" -lt "$jobs" ] && jobs=$jobs_ram
jobs_why="$jobs = min($jobs_cores physical cores, ($jobs_free_mb MB free - 1.5 GB) / 1 GB a job = $jobs_ram)"
if [ -n "${PORT_JOBS:-}" ] && [ "$PORT_JOBS" -ge 1 ] 2>/dev/null; then jobs=$PORT_JOBS; jobs_why="$jobs (PORT_JOBS set)"; fi
while [ $# -gt 0 ]; do
    case "$1" in
        --disc|--game) disc="$2"; shift ;;
        --disc=*|--game=*) disc="${1#*=}" ;;
        --rap) rap="$2"; shift ;;
        --rap=*) rap="${1#*=}" ;;
        --disc-key) disckey="$2"; shift ;;
        --disc-key=*) disckey="${1#*=}" ;;
        --rpcs3) rpcs3="$2"; shift ;;
        --rpcs3-bin) rpcs3bin="$2"; shift ;;
        --eboot) eboot="$2"; shift ;;
        --jobs) jobs="$2"; jobs_why="$2 (--jobs)"; shift ;;
        --no-desktop) desktop=0 ;;
        --no-rpcs3) norpcs3=1 ;;
        --pgo) pgo=1 ;;
        --no-pgo) pgo=0; rm -f "$root/work/setup-pgo" ;;
        --link-game) gamemode=link ;;
        --copy-game) gamemode=copy ;;
        -h|--help) sed -n '2,67p' "$0"; exit 0 ;;
        *) echo "unknown option $1 (--help)"; exit 2 ;;
    esac
    shift
done
if [ $norpcs3 = 1 ]; then rpcs3=""; rpcs3bin=""
elif [ -z "$rpcs3" ]; then
    rpcs3="${XDG_CONFIG_HOME:-$HOME/.config}/rpcs3"
    fp="$HOME/.var/app/net.rpcs3.RPCS3/config/rpcs3"
    [ ! -d "$rpcs3/dev_hdd0" ] && [ ! -f "$rpcs3/config/vfs.yml" ] && [ -d "$fp" ] && rpcs3="$fp"
    [ -d "$rpcs3/dev_hdd0" ] || [ -f "$rpcs3/config/vfs.yml" ] || rpcs3=""      # (RPCS3 is optional)
fi
# RPCS3's data folders to look in (GitHub #46, Bazzite: Flatpak RPCS3 and a dev_hdd0 moved by vfs.yml): the
# one given/chosen above, then the AppImage/package folder, then the Flatpak's.
rpcs3_dirs=()
[ -n "$rpcs3" ] && rpcs3_dirs=("$rpcs3")
if [ -n "$rpcs3" ]; then
    for d in "${XDG_CONFIG_HOME:-$HOME/.config}/rpcs3" "$HOME/.var/app/net.rpcs3.RPCS3/config/rpcs3" "$HOME/.local/share/rpcs3"; do
        if [ -d "$d" ] && [ "$d" != "$rpcs3" ]; then rpcs3_dirs+=("$d"); fi
    done
fi
# vfs_dir <dev_hdd0|dev_flash> <a path inside it>: RPCS3's config/vfs.yml of each data folder may say where it
# is ("/dev_hdd0/: $(EmulatorDir)dev_hdd0/", or a path on another disk); else <data folder>/<name>. The first
# place that holds the probe path, else the first place.
vfs_dir() {
    local name="$1" probe="$2" d v first="" emu='$(EmulatorDir)'
    for d in "${rpcs3_dirs[@]}"; do
        v=""
        if [ -f "$d/config/vfs.yml" ]; then
            v=$(sed -nE "s#^[[:space:]]*[\"']?/?${name}/?[\"']?[[:space:]]*:[[:space:]]*(.*[^[:space:]])?[[:space:]]*\$#\1#p" "$d/config/vfs.yml" | head -1 | tr -d "\r\"'")
            case "$v" in
                "$emu"*) v="${d%/}/${v:${#emu}}" ;;
                ""|/*) ;;
                *) v="${d%/}/$v" ;;
            esac
        fi
        for c in ${v:+"$v"} "$d/$name"; do
            [ -z "$first" ] && first="$c"
            [ -e "$c/$probe" ] && { printf '%s' "${c%/}"; return 0; }
        done
    done
    printf '%s' "${first%/}"
}
t0=$(date +%s)
# (2026-12-07) setup never runs the game: the game module is compiled with the release's profile (trained once on the
# port's PC, see step 7); --pgo trains here only with PORT_TRAIN_PGO=1 (developers)
[ $pgo = 1 ] && [ "${PORT_TRAIN_PGO:-0}" != 1 ] && pgo=0
nsteps=8; [ $pgo = 1 ] && nsteps=10
step() { echo "== [$1/$nsteps] $2   ($(( ($(date +%s) - t0) / 60 )) min so far)"; }
# Something that moves while a long, silent command runs: a line every 5 seconds until tick_stop
tick_pid=""
tick_start() { ( s=0; while sleep 5; do s=$((s+5)); echo "  progress: $1, $((s/60)):$(printf '%02d' $((s%60))) so far"; done ) & tick_pid=$!; }
tick_stop() { if [ -n "$tick_pid" ]; then kill "$tick_pid" 2>/dev/null || true; tick_pid=""; fi; return 0; }
fail() { tick_stop; echo "== FAILED: $*"; exit 1; }
# the game module in a folder: the default (x86-64-v3) one or, on a processor without AVX2, the v2 one (tools/build_module.py --isa)
hasmod() { [ -f "$1/libInfamous2Game.so" ] || [ -f "$1/libInfamous2Game_v2.so" ]; }
# Folder names (GitHub #34): spaces, "&", "(", brackets, other alphabets build fine here (every path is quoted, and
# CMake / Ninja take UTF-8), but CMake reads ";" as a list separator, and the desktop launcher can't hold a few others
case "$root$disc" in
    *';'*|*'"'*|*'\'*|*'`'*|*'$'*|*$'\n'*)
        fail "a folder name with one of these characters: ; \" \\ \` \$ (or a line break) can't be built: rename the folder ($root) or your game folder, then run Setup again" ;;
esac
cache="$root/tools-cache"; deps="$root/deps"; dl="$cache/dl"
mkdir -p "$cache" "$deps" "$dl"
. "$root/tools/libc_headers.sh"   # lh_*: downloads with a SHA-256, the compiler self-test, the old way's SteamOS headers
. "$root/tools/buildenv.sh"       # be_*: the build environment of every distribution (Python, the sysroot, SDL3)
ldlist() { ldconfig -p 2>/dev/null || /sbin/ldconfig -p 2>/dev/null || true; }

# download <url> <file> <sha256 or ""> <what>: retried once, checked when a SHA-256 is given
download() {
    local url="$1" out="$2" sha="$3" what="$4"
    if [ -f "$out" ] && { [ -z "$sha" ] || [ "$(sha256sum "$out" | cut -c1-64)" = "$sha" ]; }; then return 0; fi
    for try in 1 2; do
        echo "  downloading $what"
        if curl -fL $([ -t 1 ] && echo -# || echo -sS) --retry 2 --connect-timeout 30 -A "inFAMOUS2-port-setup" -o "$out.part" "$url"; then
            if [ -n "$sha" ] && [ "$(sha256sum "$out.part" | cut -c1-64)" != "$sha" ]; then
                rm -f "$out.part"; echo "  $what: wrong SHA-256"
            else
                mv -f "$out.part" "$out"; return 0
            fi
        fi
        [ $try = 1 ] && { echo "  $what: trying once more"; sleep 3; }
    done
    fail "downloading $what failed ($url)"
}
sfo() {   # sfo <PARAM.SFO> <KEY>
    "${PORT_PY:-python3}" -I - "$1" "$2" <<'EOF'
import struct, sys
b = open(sys.argv[1], "rb").read()
assert b[:4] == b"\0PSF", "not a PARAM.SFO"
keys, data, n = struct.unpack_from("<III", b, 8)
for i in range(n):
    ko, fmt, ln, mx, off = struct.unpack_from("<HHIII", b, 20 + 16 * i)
    k = b[keys + ko:b.index(b"\0", keys + ko)].decode()
    if k == sys.argv[2]:
        v = b[data + off:data + off + ln]
        print(struct.unpack("<I", v[:4])[0] if fmt == 0x0404 else v.rstrip(b"\0").decode("utf-8", "replace"))
EOF
}

# ------------------------------------------------------------------------------------------------
step 1 "checking"
miss=0
ok() { printf '  %-5s %s: %s\n' "$1" "$2" "$3"; [ "$1" = MISS ] && miss=1; return 0; }
# What this PC must have (everything else is downloaded into tools-cache/ in step 2, the same on every distribution):
# a 64-bit x86 CPU with SSE4.2 (AVX2 for the faster build), the GNU C library 2.35 or newer (what the game is built for: tools/buildenv.sh), a
# Vulkan driver, room on the disk, and curl + tar to download with.
[ "$(uname -m)" = x86_64 ] && ok ok "64-bit x86 Linux" "$(uname -sr)" || ok MISS "64-bit x86 Linux" "$(uname -m): the port is built for x86-64 CPUs"
fl=$(grep -m1 '^flags' /proc/cpuinfo || true)
v3=1; for f in avx2 fma bmi2 movbe f16c; do echo "$fl" | grep -qw $f || v3=0; done
v2=1; for f in sse4_2 popcnt cx16; do echo "$fl" | grep -qw $f || v2=0; done
# (cpu-compat) no AVX2 but x86-64-v2: the build makes libInfamous2Game_v2.so (build_module.py --isa auto), slower but it plays
if [ $v3 = 1 ]; then ok ok "Processor" "AVX2 (x86-64-v3)"
elif [ $v2 = 1 ]; then ok note "Processor" "no AVX2: the version for older processors is built (slower, but it plays)"
else ok MISS "Processor" "the port needs a processor with SSE4.2 (x86-64-v2: Intel Core from 2009 / AMD from 2011 or newer)"; fi
gv=$(lh_glibc)
if [ -z "$gv" ]; then ok MISS "C library" "this system does not use glibc (the GNU C library), which the game is built for (systems on musl, such as Alpine, cannot run it)"
elif printf '%s\n%s\n' "$BE_GLIBC_MIN" "$gv" | sort -V -C; then ok ok "C library" "glibc $gv (the game is built for $BE_GLIBC_MIN and newer)"
else ok MISS "C library" "glibc $gv is older than $BE_GLIBC_MIN, the oldest the game is built for (Ubuntu 22.04, Debian 12, Fedora 36, SteamOS 3.5 and every later release have it)"; fi
ram=$(awk '/MemTotal/{printf "%d", $2/1048576 + 0.5}' /proc/meminfo)
[ "$ram" -ge 16 ] && ok ok Memory "$ram GB" || ok note Memory "$ram GB (16 GB or more recommended: the build is large; try --jobs 2)"
free=$(df -P -BG "$root" | awk 'NR==2{gsub("G","",$4); print $4}')
if [ "$free" -ge 30 ]; then ok ok "Free disk space" "$free GB"
elif [ "$free" -ge 12 ]; then ok note "Free disk space" "$free GB (the build needs about 20 GB while it runs, 6 GB after)"
else ok MISS "Free disk space" "$free GB: the build needs about 20 GB while it runs (6 GB after); make room on this drive, or put the port's folder on another one"; fi
be_vulkan && ok ok "Vulkan driver" found \
          || ok MISS "Vulkan driver" "none found (no libvulkan.so.1, or no driver in vulkan/icd.d). The game draws with Vulkan, which comes with the graphics driver (Mesa for AMD and Intel, NVIDIA's own driver); most desktops have it already"
for t in curl tar gzip; do command -v $t >/dev/null && ok ok $t found || ok MISS $t "not on this system: setup downloads and unpacks its tools with it (every desktop Linux comes with it)"; done
# Python for everything setup runs (tools-cache/python; the build's own packages go into work/venv in step 2)
if be_python "$cache" "$dl"; then ok ok Python "$("$PORT_PY" -V 2>&1) (tools-cache/python)"
else ok MISS Python "it could not be downloaded ($BE_WHY): check the internet connection and run setup again"; fi
title=""
# (GitHub #124) the same picks as Windows' Setup.exe: a disc's folder is used where it is or copied (below, as before);
# the digital (PSN) version's title folder, its .pkg and a disc image (.iso) are put into game/disc by
# tools/game_source.py (Setup.exe's own code) in step 3: gsrc. tools/game_source.py info says what a pick is.
gsrc=""; gkind=""; gcid=""; genc=""
gs_info() {   # gs_info <path>: kind, layout, title, name, app_ver, content_id, encrypted, source, problem; one a line
    "$PORT_PY" -I "$root/tools/game_source.py" info "$1" --json 2>/dev/null | "$PORT_PY" -I -c '
import json, sys
d = json.load(sys.stdin)
for k in ("kind", "layout", "title", "name", "app_ver", "content_id", "encrypted", "source", "problem"):
    print(" ".join(str(d.get(k, "")).split("\n")))' 2>/dev/null || true
}
# RPCS3's dev_hdd0 folders (the one vfs.yml names, then each data folder's own), for the PSN copy and its license
rp_hdds() {
    local d h; [ -n "$rpcs3" ] || return 0
    h="$(vfs_dir dev_hdd0 home)"; [ -d "$h" ] && printf '%s\n' "$h"
    for d in "${rpcs3_dirs[@]}"; do [ -d "$d/dev_hdd0" ] && [ "$d/dev_hdd0" != "$h" ] && printf '%s\n' "$d/dev_hdd0"; done
    return 0
}
psn_dir() { [ -f "$1/PARAM.SFO" ] && [ -f "$1/USRDIR/EBOOT.BIN" ]; }   # a PSN title folder with its game
if [ -n "$disc" ] && { [ -f "$disc" ] || [ ! -f "$disc/PS3_GAME/PARAM.SFO" ] || [ "$(sfo "$disc/PS3_GAME/PARAM.SFO" TITLE_ID 2>/dev/null | cut -c1-2)" = NP ]; }; then
    # not a disc's folder: RPCS3's own folder (its dev_hdd0/game/<ID>), else what tools/game_source.py finds (PS3_GAME
    # picked itself, the folder above the game's folder, a PSN title folder, a .pkg, an .iso)
    if [ -d "$disc" ]; then
        for id in NPUA80638 NPEA00318; do psn_dir "$disc/dev_hdd0/game/$id" && { disc="$disc/dev_hdd0/game/$id"; break; }; done
    fi
    gi=(); [ -n "${PORT_PY:-}" ] && mapfile -t gi < <(gs_info "$disc")
    gkind="${gi[0]:-}"; glay="${gi[1]:-}"; title="${gi[2]:-}"; gname="${gi[3]:-}"; gver="${gi[4]:-}"
    gcid="${gi[5]:-}"; genc="${gi[6]:-}"; gsource="${gi[7]:-}"; gprob="${gi[8]:-}"
    if [ "$gkind" = folder ] && [ "$glay" = disc ] && [ -z "$gprob" ] && [ -f "$gsource/PS3_GAME/PARAM.SFO" ]; then
        disc="$gsource"; gkind=""   # a disc's folder after all (the checks below, as for any disc folder)
    elif [ -z "$gkind" ] && [ -n "$gprob" ]; then gkind=none   # (no such file or folder)
    fi
fi
if [ -n "$gkind" ]; then
    what="Game"; [ "$gkind" = folder ] && what="Game folder"; [ "$gkind" = pkg ] && what="Game package (PSN)"; [ "$gkind" = iso ] && what="Game disc image"
    if [ -n "$gprob" ]; then ok MISS "$what" "$gprob"; title=""
    elif [ -z "$title" ] && [ "$gkind" = iso ] && [ "$genc" = True ]; then ok note "$what" "$(basename "$disc"): an encrypted disc image"; gsrc="$disc"
    elif [ -z "$title" ]; then ok MISS "$what" "setup can't tell which game this is ($disc)"
    else
        gsrc="$(readlink -f "$disc")"; [ "$gkind" = folder ] && gsrc="$(readlink -f "$gsource")"
        case "$title" in
            BCES01143|BCES01229|BCUS98125|NPUA80638) ok ok "$what" "${gname:-inFAMOUS 2} [$title] ${gver:+$gver }(tested)" ;;
            *) ok note "$what" "${gname:-inFAMOUS 2} [$title] ${gver:+$gver }(please report how it goes)" ;;
        esac
        if [ "${title:0:2}" = NP ] && [ "$gkind" = folder ] && [ ! -f "$gsrc/USRDIR/EBOOT.BIN" ]; then
            # (GitHub #40) a PS3_GAME folder made by hand from a PSN copy, without its EBOOT: RPCS3's own copy instead
            rpg=""; while IFS= read -r h; do psn_dir "$h/game/$title" && { rpg="$h/game/$title"; break; }; done < <(rp_hdds)
            if [ -n "$rpg" ]; then gsrc="$rpg"; gver=$(sfo "$rpg/PARAM.SFO" APP_VER); ok note "Game (digital)" "your folder has no USRDIR/EBOOT.BIN: RPCS3's copy is used ($rpg)"
            else ok MISS "Game (digital)" "this folder holds a PSN copy without its USRDIR/EBOOT.BIN, and RPCS3 has no $title folder (dev_hdd0/game/$title). Give the $title folder itself (it holds PARAM.SFO and USRDIR)"; fi
        fi
        if [ "${title:0:2}" = NP ] && [ "$gkind" = folder ] && [ -n "$gver" ] && [ "$gver" != "01.03" ]; then
            ok MISS "Digital game" "this PSN copy is version $gver; the port needs 01.03 (the PSN version's last update: install it in RPCS3, File > Install Packages, and give RPCS3's $title folder)"
        fi
        [ "$gamemode" = link ] && ok note "Game copy" "--link-game is for a disc's folder: a PSN copy, a .pkg or an .iso is put into the port's folder (game/disc)"
        if [ "$gkind" = iso ] && [ "$genc" = True ]; then
            if [ -n "$disckey" ] && [ -f "$disckey" ]; then ok ok "Disc key" "$(basename "$disckey") (handed to ps3tool with the image)"
            elif [ -n "$disckey" ]; then ok MISS "Disc key" "there is no such file: $disckey"
            else ok note "Disc key" "this disc image is encrypted: ps3tool looks for its key beside the image (<name>.dkey / .ird) and in it (a 3K3Y image); if there is none, give --disc-key <the .dkey or .ird file>"; fi
        fi
    fi
elif [ -z "$disc" ]; then ok MISS "Game" "--disc <your game: the disc's folder that holds PS3_GAME, the PSN version's NPUA80638 / NPEA00318 folder or its .pkg, or a disc image .iso>"
elif [ ! -f "$disc/PS3_GAME/PARAM.SFO" ]; then ok MISS "Game disc folder" "no PS3_GAME/PARAM.SFO in $disc"
else
    disc="$(readlink -f "$disc")"; title=$(sfo "$disc/PS3_GAME/PARAM.SFO" TITLE_ID)
    case "$title" in
        BCES01143|BCES01229|BCUS98125|NPUA80638|NPEA00318) ok ok "Game" "$(sfo "$disc/PS3_GAME/PARAM.SFO" TITLE) [$title] (tested)" ;;
        BCES01144|BCAS20181) ok note "Game" "$(sfo "$disc/PS3_GAME/PARAM.SFO" TITLE) [$title] (please report how it goes)" ;;
        *) ok MISS "Game" "[$title] is not inFAMOUS 2" ;;
    esac
fi
# The update and the firmware files: the port's own copies in game/ (an earlier setup), RPCS3's when it has them
# (copied), else Sony's servers (tools/sony_files.py). RPCS3 is optional; only the digital version needs it.
upd_ok() {   # upd_ok <folder>: the 1.04 update (the digital version: the game itself, 01.03)
    local v=""; [ -f "$1/PARAM.SFO" ] && [ -f "$1/USRDIR/EBOOT.BIN" ] && v=$(sfo "$1/PARAM.SFO" APP_VER)
    [ "$v" = "01.04" ] || { [ "${title:0:2}" = NP ] && [ "$v" = "01.03" ]; }
}
fw_ok() { [ -f "$1/sys/external/liblv2.sprx" ] && [ -f "$1/sys/external/libsysmodule.sprx" ] && [ -f "$1/sys/external/libsre.sprx" ]; }
hdd0=""; flash=""
if [ -n "$rpcs3" ]; then hdd0=$(vfs_dir dev_hdd0 "game/$title/PARAM.SFO"); flash=$(vfs_dir dev_flash sys/external/liblv2.sprx); fi
upd="${hdd0:+$hdd0/game/$title}"
[ -n "$rpcs3" ] && ok ok RPCS3 "$rpcs3 (optional: its update and firmware files are copied when it has them)" \
                || ok note RPCS3 "not used (not needed: the game's update and the PS3 firmware files come from Sony's servers)"
if [ -n "$title" ]; then
    if upd_ok "$root/game/dev_hdd0/game/$title"; then ok ok "Game update" "in game/dev_hdd0/game/$title"
    elif [ "${title:0:2}" = NP ] && [ -n "$gsrc" ]; then ok ok "Game update" "the PSN version is its own update (01.03): game/dev_hdd0/game/$title is made from your copy in step 3"
    elif [ -n "$upd" ] && upd_ok "$upd"; then ok ok "Game update" "copied from RPCS3 ($upd)"
    elif [ "${title:0:2}" = NP ]; then ok MISS "Digital game in RPCS3" "the digital (PSN) version needs RPCS3 with the game and its license installed (File > Install Packages/Raps/Edats); give --rpcs3 <RPCS3's folder holding dev_hdd0>"
    else ok note "Game update" "downloaded from Sony's servers during the setup: the updates 1.01, 1.03 and 1.04 (236 MB)"; fi
fi
if fw_ok "$root/game/dev_flash"; then ok ok "PS3 firmware files" "in game/dev_flash"
elif [ -n "$flash" ] && fw_ok "$flash"; then ok ok "PS3 firmware files" "copied from RPCS3 ($flash)"
else ok note "PS3 firmware files" "downloaded from Sony's servers during the setup: the system software 4.93 (197 MB), of which 3 modules are kept"; fi
# (GitHub #124; tools/setup_common.ps1 Get-SetupChecks' twin) the PSN version's code (its EBOOT) is unlocked with the
# player's own license, <CONTENT_ID>.rap: the one given (--rap), one next to the game (or the .pkg), the port's own
# (game/gamedata/.../exdata, an earlier setup kept it there), else RPCS3's (File > Install Packages/Raps/Edats puts it in
# dev_hdd0/home/<user>/exdata; a .rif there works through RPCS3). Only file NAMES are looked at here: ps3tool tries each
# .rap in those folders in step 4 and keeps the one that unlocks the EBOOT (GitHub #173 #175).
ownex="$root/game/gamedata/dev_hdd0/home/00000001/exdata"
rp_exdata() { local h u; while IFS= read -r h; do for u in "$h"/home/*/exdata; do [ -d "$u" ] && printf '%s\n' "$u"; done; done < <(rp_hdds); return 0; }
near_dirs() {   # the folders beside the player's pick (Find-RapNear): the game's folder and the one above it, a file's folder
    [ -n "$gsrc" ] || return 0
    if [ -d "$gsrc" ]; then printf '%s\n%s\n' "$gsrc" "$(dirname "$gsrc")"; else dirname "$gsrc"; fi
    [ "$disc" != "$gsrc" ] && [ -e "$disc" ] && { if [ -d "$disc" ]; then printf '%s\n' "$disc"; fi; dirname "$disc"; }
    return 0
}
find_license() {   # find_license <content id>: the license file's path, else nothing
    local c="$1" d f n m C L T
    [ -n "$c" ] || return 0
    while IFS= read -r d; do [ -f "$d/$c.rap" ] && { printf '%s' "$d/$c.rap"; return 0; }; done < <(near_dirs)
    [ -f "$ownex/$c.rap" ] && { printf '%s' "$ownex/$c.rap"; return 0; }
    while IFS= read -r d; do for f in "$d/$c.rap" "$d/$c.rif"; do [ -f "$f" ] && { printf '%s' "$f"; return 0; }; done; done < <(rp_exdata)
    # (GitHub #173 #175) none named for it: a .rap for the same product under another title id (the same label after the
    # title id), else for the same title id
    C="${c^^}"; L="${C:16}"; T="${C:7:9}"
    [ ${#C} -gt 16 ] || return 0
    for m in label title; do
        while IFS= read -r d; do
            for f in "$d"/*.rap "$d"/*.RAP; do
                [ -f "$f" ] || continue; n="$(basename "$f")"; n="${n%.*}"; n="${n^^}"
                if { [ $m = label ] && [ ${#n} -gt 16 ] && [ "${n:16}" = "$L" ]; } || { [ $m = title ] && [ ${#n} -ge 16 ] && [ "${n:7:9}" = "$T" ]; }; then
                    printf '%s' "$f"; return 0
                fi
            done
        done < <(rp_exdata)
    done
    return 0
}
if [ -n "$gsrc" ] && [ "${title:0:2}" = NP ]; then
    if [ -f "$root/eboot/EBOOT_upd104.elf" ] || [ -n "$eboot" ]; then ok note "License (.rap)" "not needed: the game's code is unlocked already"
    elif [ -n "$rap" ] && [ -f "$rap" ]; then ok ok "License (.rap)" "$(basename "$rap") (handed to ps3tool with the game's code)"
    elif [ -n "$rap" ]; then ok MISS "License (.rap)" "there is no such file: $rap"; echo "  needs: rap $gcid"
    else
        lic="$(find_license "$gcid")"
        if [ -n "$lic" ] && [ "${lic#"$ownex"/}" != "$lic" ]; then ok ok "License (.rap)" "in game/gamedata/.../exdata ($(basename "$lic"))"
        elif [ -n "$lic" ] && [ "$(basename "${lic%.*}")" != "$gcid" ]; then ok note "License (.rap)" "there is no $gcid.rap, but there is $(basename "$lic") ($(dirname "$lic"); the same game under another code?). ps3tool tries it, and every other .rap there, and uses the one that unlocks the game; if none does, setup stops and says so"
        elif [ -n "$lic" ]; then ok ok "License (.rap)" "$lic"
        else
            ok MISS "License (.rap)" "the PSN version's code is unlocked with your license for it: give your ${gcid:+$gcid}.rap file with --rap <file> (the one RPCS3 or your PS3 uses for this game; RPCS3 keeps it in dev_hdd0/home/00000001/exdata), or put it next to your game"
            echo "  needs: rap $gcid"
        fi
    fi
fi
# DLC (GitHub #48, #56; optional): the game's unlock files, <dev_hdd0>/game/<ID>/USRDIR/dlc/ulf/unlock_*.edat. RPCS3's
# are copied into the port's folder in step 3 (on a first setup and on every later run), the dlc folder's too.
dlc_files() { [ -d "$1" ] && find "$1" -type f -iname '*.edat' 2>/dev/null | sort; return 0; }
dlc_count() { dlc_files "$1" | wc -l | tr -d ' '; }
dlc_copy() {   # dlc_copy <from> <to> [flat]: missing or different files only, lower-case names; says how many
    local f rel dst n=0
    while IFS= read -r f; do
        rel="${f#"$1"/}"; [ "${3:-}" = flat ] && rel="$(basename "$f")"
        dst="$2/${rel,,}"
        if ! cmp -s "$f" "$dst"; then
            mkdir -p "$(dirname "$dst")" && rm -f "$dst" "$dst.dec" && cp "$f" "$dst" && chmod u+rw "$dst" && n=$((n + 1))
        fi
    done < <(dlc_files "$1")
    printf '%s' "$n"
}
dlc_need_license() {   # how many of a folder's unlock files are bound to a license (.rap): header byte 11 is 1 or 2
    local f n=0
    while IFS= read -r f; do
        if [ "$(head -c 3 "$f" 2>/dev/null)" = NPD ]; then
            case "$(od -An -tu1 -j11 -N1 "$f" 2>/dev/null | tr -d ' ')" in 1|2) n=$((n + 1)) ;; esac
        fi
    done < <(dlc_files "$1")
    printf '%s' "$n"
}
nfiles() { [ "$1" = 1 ] && printf '1 file' || printf '%s files' "$1"; }
rpdlc=""
if [ -n "$rpcs3" ] && [ -n "$title" ]; then rpdlc="$(vfs_dir dev_hdd0 "game/$title/USRDIR/dlc")/game/$title/USRDIR/dlc"; fi
if [ -n "$title" ]; then
    d_rp=0; [ -n "$rpdlc" ] && d_rp=$(dlc_count "$rpdlc")
    d_drop=$(dlc_count "$root/dlc"); d_own=$(dlc_count "$root/game/dev_hdd0/game/$title/USRDIR/dlc")
    d=""
    [ "$d_rp" -gt 0 ] && d="$(nfiles "$d_rp") found in RPCS3 (copied into the port's folder during the setup)"
    [ "$d_drop" -gt 0 ] && d="${d:+$d; }$(nfiles "$d_drop") in the dlc folder"
    [ "$d_own" -gt 0 ] && d="${d:+$d; }$(nfiles "$d_own") in the port's folder already"
    if [ -n "$d" ]; then ok ok DLC "$d"
    else ok note DLC "none (optional: install your DLC in RPCS3 and run setup again, or put its unlock files, *.edat, in the port's dlc folder)"; fi
fi
# RPCS3's program decrypts only when ps3tool cannot (step 4)
if [ $norpcs3 = 0 ]; then
    [ -z "$rpcs3bin" ] && rpcs3bin=$(command -v rpcs3 || true)
    [ -z "$rpcs3bin" ] && rpcs3bin=$(ls -1 "$HOME"/Applications/rpcs3*.AppImage "$HOME"/Applications/RPCS3*.AppImage 2>/dev/null | head -1 || true)
    if [ -z "$rpcs3bin" ] && command -v flatpak >/dev/null && flatpak info net.rpcs3.RPCS3 >/dev/null 2>&1; then
        rpcs3bin="$cache/rpcs3-flatpak.sh"   # one program path for rpcs3_decrypt
        printf '#!/bin/sh\nexec flatpak run --filesystem=%s net.rpcs3.RPCS3 "$@"\n' "$root" > "$rpcs3bin"; chmod +x "$rpcs3bin"
    fi
fi
[ -f "$root/tools/ps3tool.py" ] && ok note ps3tool "tools/ps3tool.py (unpacks and decrypts your game's files)" \
                                || ok note ps3tool "downloaded from GitHub during the setup (tools/ps3tool.py: unpacks and decrypts your game's files)"
for sub in engine/CMakeLists.txt base/infamous2-lle/CMakeLists.txt; do   # (one repository since v0.5.0)
    [ -f "$root/$sub" ] && ok ok "${sub%%/*}" present || ok MISS "${sub%%/*}" "missing: download or git clone the port again"
done
if [ $miss != 0 ]; then
    fail "fix the MISS items above first"
fi
# After an update (a new zip unpacked over this folder, or setup run again): what an older version left that would change
# how this one builds or plays -- port files it no longer has (the engine's CMake compiles every engine/libs and
# engine/runtime file it finds), the old training's profiles, test lines in settings.ini that a later version made
# pointless -- cleaned or taken out, once, each said in one line (tools/after_update.py, shared with Windows' Setup).
# The player's saves, chosen settings, game copy, HD pack, mods and input.toml stay. Never a reason to stop.
# (GitHub #58) with RPCS3's folder: it looks there for inFAMOUS 1's trophies ("Continue your story")
"$PORT_PY" -I "$root/tools/after_update.py" --root "$root" ${rpcs3:+--rpcs3 "$rpcs3"} || echo "  after-update: note: not run"

# ------------------------------------------------------------------------------------------------
step 2 "the build tools (into tools-cache/, nothing is installed) and the Python tools"
LLVM_TOP=LLVM-22.1.8-Linux-X64
if [ ! -f "$cache/llvm/.ready" ]; then
    download "https://github.com/llvm/llvm-project/releases/download/llvmorg-22.1.8/$LLVM_TOP.tar.xz" "$dl/$LLVM_TOP.tar.xz" \
        df0e1ecf16caf3489a272a5eea4eec9b0d82878f6477fa309504f918a0006384 "LLVM 22.1.8 (1.9 GB)"
    echo "  unpacking LLVM (the compiler, linker and profile tool only; a few minutes)"
    rm -rf "$cache/llvm" "$cache/$LLVM_TOP"
    lparts=("$LLVM_TOP/bin/clang*" "$LLVM_TOP/bin/lld" "$LLVM_TOP/bin/ld.lld" "$LLVM_TOP/bin/llvm-profdata" "$LLVM_TOP/bin/llvm-ar" \
            "$LLVM_TOP/bin/llvm-ranlib" "$LLVM_TOP/bin/llvm-symbolizer" "$LLVM_TOP/lib/clang/*")
    if command -v xz >/dev/null; then tar -xJf "$dl/$LLVM_TOP.tar.xz" -C "$cache" --wildcards "${lparts[@]}"
    else "$PORT_PY" -I "$root/tools/buildenv.py" untar "$dl/$LLVM_TOP.tar.xz" "$cache" "${lparts[@]}" || fail "unpacking LLVM failed"; fi
    mv "$cache/$LLVM_TOP" "$cache/llvm"
    touch "$cache/llvm/.ready"
fi
# The C/C++ headers and libraries the compiler builds against: tools-cache/sysroot (tools/buildenv.sh: Ubuntu 22.04's
# glibc 2.35 and GCC 12, the same on every distribution; libstdc++ and libgcc linked statically). Only when that cannot be
# downloaded, or its compiler check fails on this PC, the way before it: the system's own headers and libraries, and on
# SteamOS (no headers in its image) its own glibc / linux-api-headers / gcc packages (tools/libc_headers.sh, GitHub #81).
toolchain=""
old_toolchain() {   # the way before tools/buildenv.sh: writes clang*.cfg; 1 = nothing to build with (why in BE_WHY)
    local gccdir="" d v inc lib grow="" hmiss hrow=""
    # clang picks the newest GCC folder; a system with a newer GCC runtime than its C++ headers (Ubuntu 22.04 +
    # gcc-12-base) then finds no <vector>: name the folder that has them
    for d in $(ls -d /usr/lib/gcc/x86_64-*linux-gnu/* /usr/lib/gcc/x86_64-*linux/* 2>/dev/null | sort -V -r); do
        v=$(basename "$d"); for inc in /usr/include/c++/"$v" /usr/include/c++/"${v%%.*}"; do
            [ -f "$inc/vector" ] || continue
            # libstdc++ sits next to GCC's crt files on Debian/Ubuntu, in the distro's lib dir on others (Fedora's
            # /usr/lib64, NixOS FHS environments): clang's --gcc-install-dir finds it in either place
            for lib in "$d" /usr/lib64 /usr/lib /usr/lib/x86_64-linux-gnu; do
                [ -f "$lib/libstdc++.so" ] || [ -f "$lib/libstdc++.a" ] && { gccdir="$d"; break 3; }
            done; done
    done
    # SteamOS 3.9 has no C++ headers and none of GCC's start files either (only libstdc++.so.6): its own gcc package
    if [ -z "$gccdir" ]; then
        grow=$(lh_gcc_pick "$(lh_glibc)")
        [ -n "$grow" ] || { BE_WHY="this system has no C++ headers of its own either"; return 1; }
        lh_gcc_install "$cache" "$dl" "$grow" || { BE_WHY="SteamOS's own C++ headers could not be downloaded"; return 1; }
        gccdir="<CFGDIR>/../../sysroot-gcc/lib/gcc/x86_64-pc-linux-gnu/$(echo "$grow" | awk '{print $5}')"
    fi
    # the C library's own headers: SteamOS has none (<features.h>, <stdio.h>, <linux/...>): its own glibc packages'
    hmiss=$(lh_missing)
    if [ -n "$hmiss" ]; then
        hrow=$(lh_pick "$(lh_glibc)")
        [ -n "$hrow" ] || { BE_WHY="this system has no C library headers of its own either (<${hmiss// />, <}>)"; return 1; }
        lh_install "$cache" "$dl" "$hrow" || { BE_WHY="SteamOS's own C library headers could not be downloaded"; return 1; }
    fi
    for d in clang clang++; do
        { echo "--gcc-install-dir=$gccdir"; if [ -n "$hrow" ]; then echo '-idirafter <CFGDIR>/../../sysroot-fix/include'; fi; } > "$cache/llvm/bin/$d.cfg"
    done
    echo "  compiler: this system's own C/C++ headers and libraries${grow:+ (SteamOS's gcc package)}${hrow:+ (+ SteamOS's C library headers)}"
    return 0
}
if be_sysroot "$cache" "$dl"; then be_cfg "$cache"; toolchain=sysroot
else
    echo "  note: the build environment could not be made ($BE_WHY): trying this system's own headers and libraries instead"
    old_toolchain || { lh_advice "$root"; fail "there is nothing to build with: $BE_WHY"; }
    toolchain=system
fi
# The LLVM release's linker was built against libxml2.so.2 (used only to merge Windows manifests, never here).
# Ubuntu 25.10 and later ship only libxml2.so.16, so the linker would not start (GitHub #24): it gets a small
# stand-in libxml2.so.2 in its own lib folder (found through its RUNPATH, $ORIGIN/../lib), made here once,
# linked by the system's GNU linker or, without one, by lld itself started against the system's newer libxml2.
if ! "$cache/llvm/bin/ld.lld" --version >/dev/null 2>&1 && "$cache/llvm/bin/ld.lld" --version 2>&1 | grep -q "libxml2\.so\.2"; then
    xs="$cache/xml2stub"; rm -rf "$xs"; mkdir -p "$xs"
    cat > "$xs/stub.c" <<'XEOF'
/* Stand-in for libxml2.so.2: lld names these for COFF manifest merging only. Each one fails softly. */
static void nofree(void* p) { (void)p; }
void (*xmlFree)(void*) = nofree;
void* xmlReadMemory(void) { return 0; }
void* xmlDocGetRootElement(void) { return 0; }
void* xmlNewDoc(void) { return 0; }
void* xmlDocSetRootElement(void) { return 0; }
void xmlDocDumpFormatMemoryEnc(void) {}
void xmlSetGenericErrorFunc(void) {}
void xmlUnlinkNode(void) {}
void xmlFreeNode(void) {}
void* xmlAddChild(void) { return 0; }
void* xmlNewProp(void) { return 0; }
void* xmlNewNs(void) { return 0; }
void* xmlStrdup(void) { return 0; }
void* xmlCopyNamespace(void) { return 0; }
void xmlFreeNs(void) {}
void xmlFreeDoc(void) {}
XEOF
    cat > "$xs/stub.map" <<'XEOF'
LIBXML2_2.4.30 { global: xmlFree; xmlDocGetRootElement; xmlNewDoc; xmlDocSetRootElement; xmlDocDumpFormatMemoryEnc;
    xmlSetGenericErrorFunc; xmlUnlinkNode; xmlFreeNode; xmlAddChild; xmlNewProp; xmlNewNs; xmlStrdup;
    xmlCopyNamespace; xmlFreeNs; xmlFreeDoc; local: *; };
LIBXML2_2.6.0 { global: xmlReadMemory; } LIBXML2_2.4.30;
XEOF
    "$cache/llvm/bin/clang" -c -fPIC -O1 "$xs/stub.c" -o "$xs/stub.o"
    lnk=(-shared -soname libxml2.so.2 --version-script "$xs/stub.map" "$xs/stub.o" -o "$xs/libxml2.so.2")
    if command -v ld >/dev/null 2>&1 && ld "${lnk[@]}" > "$xs/log" 2>&1; then :
    else
        sys=$(ls /usr/lib/x86_64-linux-gnu/libxml2.so.[1-9]* /usr/lib64/libxml2.so.[1-9]* /usr/lib/libxml2.so.[1-9]* 2>/dev/null | head -n 1 || true)
        if [ -n "$sys" ]; then
            ln -sf "$sys" "$cache/llvm/lib/libxml2.so.2"
            "$cache/llvm/bin/ld.lld" "${lnk[@]}" >> "$xs/log" 2>&1 || true
            rm -f "$cache/llvm/lib/libxml2.so.2"
        fi
    fi
    [ -f "$xs/libxml2.so.2" ] && cp -f "$xs/libxml2.so.2" "$cache/llvm/lib/libxml2.so.2"
    "$cache/llvm/bin/ld.lld" --version >/dev/null 2>&1 || fail "LLVM's linker cannot start: it needs libxml2.so.2. Install the GNU linker (sudo apt install binutils) or libxml2 (sudo apt install libxml2-16 on Ubuntu 25.10 and later), then run setup.sh again"
    echo "  LLVM's linker: made a stand-in libxml2.so.2 (this system has a newer libxml2)"
fi
"$cache/llvm/bin/clang" --version | sed -n '1s/^/  /p'
# The compiler tried for real (GitHub #81: the check in step 1 only looks for folders): a small C and a small C++
# program with the engine's headers and libraries, the build's flags and linker, built and started.
selftest() {   # 0 = a C and a C++ program compile, link and run (and, with the sysroot, need no C++ library from here)
    why=$(lh_selftest "$cache/llvm/bin/clang" "$cache/llvm/bin/clang++" "$cache/selftest") || return 1
    if [ $toolchain = sysroot ]; then
        why=$("$PORT_PY" -I "$root/tools/buildenv.py" elf "$cache/selftest/t_cpp" --max-glibc "$BE_GLIBC_MIN" \
              --not-needed libstdc++.so.6,libgcc_s.so.1 | sed -n 's/^why: //p') || return 1
        [ -z "$why" ] || return 1
    fi
    return 0
}
if selftest; then echo "  compiler check: a C and a C++ program compile, link and run ($toolchain)"
elif [ $toolchain = sysroot ]; then
    echo "  compiler check with tools-cache/sysroot: $why (the compiler's own words: $cache/selftest-sysroot.txt)"
    cp -f "$cache/selftest/log.txt" "$cache/selftest-sysroot.txt" 2>/dev/null || true
    echo "  trying this system's own headers and libraries instead"
    old_toolchain || { lh_advice "$root"; fail "this system cannot build C/C++ programs: $BE_WHY"; }
    toolchain=system
    if selftest; then echo "  compiler check: a C and a C++ program compile, link and run ($toolchain)"
    else
        echo "  compiler check: $why (the compiler's own words: $cache/selftest/log.txt)"; lh_advice "$root"
        fail "this system cannot build C/C++ programs: $why"
    fi
else
    echo "  compiler check: $why (the compiler's own words: $cache/selftest/log.txt)"; lh_advice "$root"
    fail "this system cannot build C/C++ programs: $why"
fi
# The compiler set the game is built with: when it changed (the first build with tools-cache/sysroot, or the way back),
# what was compiled with the other one is compiled again (glslang in step 6, the engine in step 7; CMake's compiler
# checks and Ninja's records only know the compiler's path, not its .cfg)
tcid=$(cat "$cache/llvm/bin/clang.cfg" "$cache/llvm/bin/clang++.cfg" "$cache/sysroot/.ready" 2>/dev/null | cksum | cut -d' ' -f1)
export PORT_LLVM="$cache/llvm" PORT_TOOLCHAIN="$toolchain"
# CMake and Ninja: the port's own (always: the same versions on every system, whatever the system has)
if [ ! -f "$cache/cmake/.ready" ]; then
    download https://github.com/Kitware/CMake/releases/download/v3.31.3/cmake-3.31.3-linux-x86_64.tar.gz "$dl/cmake.tar.gz" \
        442b93b3db0f6c6501a74add587acca5ea6b8c1526ccca7bc8d89fc592036971 "CMake 3.31.3"
    rm -rf "$cache/cmake" && mkdir -p "$cache/cmake" && tar -xzf "$dl/cmake.tar.gz" -C "$cache/cmake" --strip-components 1
    touch "$cache/cmake/.ready"
fi
export PORT_CMAKE="$cache/cmake/bin/cmake"
if [ ! -f "$cache/ninja/.ready" ]; then
    download https://github.com/ninja-build/ninja/releases/download/v1.11.1/ninja-linux.zip "$dl/ninja-linux.zip" \
        b901ba96e486dce377f9a070ed4ef3f79deb45f4ffe2938f8e7ddc69cfb3df77 "Ninja 1.11.1"
    rm -rf "$cache/ninja" && mkdir -p "$cache/ninja"
    if command -v unzip >/dev/null; then unzip -q "$dl/ninja-linux.zip" -d "$cache/ninja"
    else "$PORT_PY" -I -m zipfile -e "$dl/ninja-linux.zip" "$cache/ninja"; fi
    chmod +x "$cache/ninja/ninja" && touch "$cache/ninja/.ready"
fi
export PORT_NINJA="$cache/ninja/ninja"
echo "  cmake $PORT_CMAKE, ninja $PORT_NINJA"
# work/venv: the build's Python packages, and pycryptodome for tools/ps3tool.py (steps 3 and 4: much faster with it),
# on the port's own Python (step 1); a venv made by an older setup with the system's python3 is made again, and so is one
# cut short while it was made (setup stopped in step 2: no pip in it, so pycryptodome could never be added)
venv="$root/work/venv"
if ! { [ -x "$venv/bin/python" ] && grep -qxF "home = $cache/python/bin" "$venv/pyvenv.cfg" 2>/dev/null && "$venv/bin/python" -c "import pip" 2>/dev/null; }; then
    rm -rf "$venv"; "$PORT_PY" -m venv "$venv" || fail "making work/venv failed"
fi
# pycryptodome (PyPI's own wheel, the same 4.3.0 as Setup.exe's; pinned by its SHA-256): Sony's update and firmware
# unpack in seconds with it instead of minutes (GitHub #169's log: "this Python has no pycryptodome", 5 minutes for
# the update). Optional: without it (no PyPI here) tools/ps3tool.py uses its own slower AES.
if ! "$venv/bin/python" -I -c "import Crypto.Cipher.AES" 2>/dev/null; then
    whl="pycryptodome-4.3.0-cp39-abi3-manylinux2014_x86_64.manylinux_2_17_x86_64.whl"
    if lh_get "pycryptodome 4.3.0" 96bf142ef25544a221a2b4a8f5d449cb07c1736be71b4ea057749318a2cd402c "$dl/$whl" \
           "https://files.pythonhosted.org/packages/af/1b/b0f5f020bd43351932df9d16857330d3304715c4b1f7f783dc6e58cb7919/$whl" \
       && "$venv/bin/python" -I -m pip install -q --disable-pip-version-check --no-index --no-deps "$dl/$whl" > "$cache/pycryptodome.log" 2>&1 \
       && "$venv/bin/python" -I -c "import Crypto.Cipher.AES" 2>/dev/null; then
        echo "  pycryptodome 4.3.0: in work/venv (Sony's files unpack fast)"
    else
        echo "  note: pycryptodome could not be added to work/venv (unpacking Sony's files takes several minutes without it)"
    fi
fi
echo "  Python tools: work/venv"

# ------------------------------------------------------------------------------------------------
step 3 "your game (used where it is, or copied into game/disc); the game's update and the PS3 firmware files (from RPCS3 when it has them, else from Sony's servers)"
game="$root/game"
mkdir -p "$game/dev_hdd0/game" "$game/gamedata"
# How your game folder is used (work/setup-game remembers it; --link-game / --copy-game change it):
#  copy (the default, v0.6.0): its files are copied INTO the port's folder, so the folder can be moved or copied anywhere
#       and still plays; an older setup's link (game/disc -> your folder) is replaced by the copy.
#  link: game/disc is a link to your folder (as before v0.6.0, GitHub #13): nothing is copied (15 GB less), and the folder
#       has to be there to play. The game only reads it: what it writes (its HDD data, saves) and setup's files (the
#       update, the firmware, the decrypted EBOOT) are in this folder in both ways. tools/play.sh finds a moved folder.
# Your folder is never changed.
[ -z "$gamemode" ] && gamemode="$(cat "$root/work/setup-game" 2>/dev/null || true)"
case "$gamemode" in link|copy) ;; *) gamemode=copy ;; esac
mkdir -p "$root/work"
listing() { (cd "$1" && find . \( -type f -o -type l \) -printf '%P\n' 2>/dev/null | sort); }
mkdir -p "$root/work/logs"
if [ -n "$gsrc" ]; then
    # (GitHub #124) a PSN copy, a .pkg or an .iso: into game/disc with tools/game_source.py, the code Windows' Setup.exe
    # uses (tools/setup_build.ps1). A PSN title folder becomes game/disc/PS3_GAME and is also the game's update folder
    # game/dev_hdd0/game/<ID> (hard links, no second copy); a .pkg is unpacked and an encrypted .iso decrypted by
    # tools/ps3tool.py, which comes first (a zip comes without it: from GitHub).
    "$venv/bin/python" -I "$root/tools/sony_files.py" ps3tool --root "$root" || echo "  note: tools/ps3tool.py could not be had (above)"
    if [ "${title:0:2}" = NP ] && [ ! -f "$root/eboot/EBOOT_upd104.elf" ] && [ -z "$eboot" ] && [ -f "$root/tools/ps3tool.py" ]; then
        # can this ps3tool unlock a PSN copy with a license file ("psn-rap")? An older one can't: then only RPCS3 can
        modes="$("$venv/bin/python" -I "$root/tools/game_source.py" modes --ps3tool "$root/tools/ps3tool.py" --python "$venv/bin/python" 2>/dev/null || true)"
        echo "  this ps3tool offers: ${modes#modes: }"
        case " ${modes#modes: } " in
            *" psn-rap "*) ;;
            *) [ -n "$rpcs3bin" ] || fail "the ps3tool in this folder is an older one that can't unlock the digital (PSN) version with a license (.rap) file, and there is no RPCS3 to unlock it instead. Delete tools/ps3tool.py and run setup again (the newest is downloaded)" ;;
        esac
    fi
    # a copy of a disc's folder an earlier setup made (it has no .port-source.json), or a folder the player put there: it
    # is never overwritten by another game (game_source.py replaces only its own copies, the ones with that file)
    if [ -d "$game/disc" ] && [ ! -L "$game/disc" ] && [ ! -f "$game/disc/.port-source.json" ] && [ -n "$(ls -A "$game/disc" 2>/dev/null)" ] \
       && [ "$(readlink -f "$game/disc/PS3_GAME")" != "$gsrc" ]; then
        had=$(sfo "$game/disc/PS3_GAME/PARAM.SFO" TITLE_ID 2>/dev/null || true)
        if [ -z "$had" ] || [ "$had" != "$title" ]; then
            what="files that are not this game"; [ -n "$had" ] && what="another copy of the game ($had)"
            fail "game/disc holds $what, which setup did not put there from this pick: move game/disc out of the port's folder (or delete it yourself if it is only a copy), then run setup again"
        fi
    fi
    if [ -L "$game/disc" ]; then
        echo "  note: game/disc was a link to $(readlink "$game/disc") (a disc's folder): the link is removed (never that folder) and your game is put into the port's folder"
        rm -f "$game/disc"
    fi
    gsargs=(import "$gsrc" --game "$game" --ps3tool "$root/tools/ps3tool.py" --python "$venv/bin/python")
    [ -n "$rap" ] && gsargs+=(--rap "$rap")
    [ -n "$disckey" ] && gsargs+=(--disc-key "$disckey")
    "$venv/bin/python" -I "$root/tools/game_source.py" "${gsargs[@]}" 2>&1 | tee "$root/work/logs/game_source.last"
    if [ "${PIPESTATUS[0]}" != 0 ]; then
        why="$(sed -n 's/^error: //p' "$root/work/logs/game_source.last" | tail -n 1)"
        case "$why" in *"disc key"*) echo "  needs: disc-key" ;; esac
        fail "your game could not be put into the port's folder: ${why:-see above}"
    fi
    disc="$game/disc"; gamemode=copy
    [ -n "$title" ] || title=$(sfo "$game/disc/PS3_GAME/PARAM.SFO" TITLE_ID 2>/dev/null || true)   # (an encrypted .iso)
    if [ "${title:0:2}" = NP ] && ! upd_ok "$game/dev_hdd0/game/$title"; then
        fail "the PSN copy is not version 01.03 (the port needs the PSN version's last update: install it in RPCS3, File > Install Packages, and give RPCS3's $title folder)"
    fi
    if [ "${title:0:2}" = NP ]; then echo "  the PSN copy's update: game/dev_hdd0/game/$title"; fi
elif [ "$(readlink -f "$disc")" = "$(readlink -f "$game/disc" 2>/dev/null)" ] && [ ! -L "$game/disc" ]; then
    echo "  your game: in game/disc"
elif [ "$gamemode" = link ]; then
    if [ -L "$game/disc" ] && [ "$(readlink -f "$game/disc")" = "$disc" ]; then :
    else
        if [ -d "$game/disc" ] && [ ! -L "$game/disc" ]; then
            # the copy an earlier setup made: deleted only when it is the same game (the same PARAM.SFO) and every file in
            # it is in your folder too (an interrupted copy counts as a copy); anything else in game/disc stays, setup stops
            extra=$(comm -23 <(listing "$game/disc") <(listing "$disc") | head -n 1)
            what=""
            if ! cmp -s "$game/disc/PS3_GAME/PARAM.SFO" "$disc/PS3_GAME/PARAM.SFO"; then what="another game (its PARAM.SFO differs from $disc)"
            elif [ -n "$extra" ]; then what="files your game folder ($disc) does not have (e.g. $extra)"; fi
            if [ -n "$what" ]; then
                fail "game/disc holds $what, so it is not just a copy of your game folder: move game/disc out of the port's folder (or delete it yourself), or keep using it with --copy-game"
            fi
            gone=$(du -sb "$game/disc" 2>/dev/null | cut -f1); gone=${gone:-0}
            rm -rf "$game/disc" || fail "deleting the old copy in game/disc failed"
            echo "  the copy of your game in game/disc is deleted ($(( gone / 1073741824 )) GB freed): it is used from its own folder now"
        fi
        rm -f "$game/disc"
        ln -s "$disc" "$game/disc" || fail "linking your game folder into game/disc failed"
    fi
    echo "  your game: used where it is ($disc; game/disc links to it, nothing is copied)"
    case "$disc" in
        /run/media/*|/media/*|/mnt/*) echo "  note: it is on a removable or separate drive: keep it in (and mounted) whenever you play" ;;
    esac
else
    need=$(du -sb "$disc" 2>/dev/null | cut -f1); need=${need:-0}
    have=$(df -P -B1 "$root" | awk 'NR==2{print $4}')
    [ "$have" -gt $(( need + 3221225472 )) ] || fail "not enough free space to copy your game into the port's folder: it needs $(( need / 1073741824 + 1 )) GB and about 3 GB more (or use it where it is, without a copy: --link-game)"
    [ -L "$game/disc" ] && rm -f "$game/disc"
    echo "  copying your game into the port's folder ($(( need / 1073741824 )) GB): from then on the port needs nothing outside its folder"
    mkdir -p "$game/disc"
    cp -a --no-preserve=ownership "$disc/." "$game/disc/" || fail "copying your game into game/disc failed"
    echo "  your game: game/disc (a copy of $disc)"
fi
echo "$gamemode" > "$root/work/setup-game"
copy_tree() {   # copy_tree <src> <dst> <what>
    echo "  copying $3"; mkdir -p "$2"; cp -a --no-preserve=ownership "$1/." "$2/"
}
sony=""
if upd_ok "$game/dev_hdd0/game/$title"; then echo "  the 1.04 update: already in game/dev_hdd0/game/$title"
elif [ -n "$upd" ] && upd_ok "$upd"; then copy_tree "$upd" "$game/dev_hdd0/game/$title" "the 1.04 update from RPCS3 (0.2 GB)"
else sony="update"; fi
if fw_ok "$game/dev_flash"; then echo "  the PS3 firmware files: already in game/dev_flash"
elif [ -n "$flash" ] && fw_ok "$flash"; then copy_tree "$flash" "$game/dev_flash" "the PS3 firmware files from RPCS3 (0.2 GB)"
else if [ -n "$sony" ]; then sony=all; else sony=firmware; fi; fi
# tools/sony_files.py: Sony's files when needed, and tools/ps3tool.py in any case (a zip comes without it: from
# GitHub); ps3tool also decrypts in step 4
if [ -n "$sony" ]; then [ -n "$rpcs3" ] && echo "  from Sony's servers: $sony (RPCS3 does not have it)" || echo "  from Sony's servers: $sony (RPCS3 is not used)"; fi
if ! "$venv/bin/python" -I "$root/tools/sony_files.py" "${sony:-ps3tool}" --root "$root" --disc "$disc"; then
    [ -n "$sony" ] && fail "getting the game's files from Sony's servers failed (the reason is above). Check your internet connection and run setup again: it goes on where it stopped. (Only if Sony's servers can't be reached from your network at all: an RPCS3 that has the 1.04 update and firmware 4.93 installed works too, give --rpcs3 <its folder>.)"
    echo "  note: no ps3tool: step 4 decrypts with RPCS3 instead"
fi
# DLC: RPCS3's unlock files and the dlc folder's, copied in (wherever the update came from; nothing is ever deleted)
dlcdst="$game/dev_hdd0/game/$title/USRDIR/dlc"; n_rp=0
if [ -n "$rpdlc" ] && [ -d "$rpdlc" ]; then n_rp=$(dlc_copy "$rpdlc" "$dlcdst"); fi
mkdir -p "$root/dlc"
[ -f "$root/dlc/README.txt" ] || cp "$root/tools/dlc_readme.txt" "$root/dlc/README.txt" 2>/dev/null || true
n_drop=$(dlc_copy "$root/dlc" "$dlcdst/ulf" flat)
n_dlc=$(dlc_count "$dlcdst")
if [ "$n_dlc" -gt 0 ]; then
    from=""
    [ "$n_rp" -gt 0 ] && from="$n_rp copied from RPCS3 ($rpdlc)"
    [ "$n_drop" -gt 0 ] && from="${from:+$from, }$n_drop copied from the dlc folder"
    echo "  DLC: $n_dlc unlock file(s) in game/dev_hdd0/game/$title/USRDIR/dlc${from:+ ($from)}"
    n_lic=$(dlc_need_license "$dlcdst")
    # (GitHub #183) the game only checks that an unlock file is there and opens: a license-bound one unlocks too
    [ "$n_lic" -gt 0 ] && echo "  note: $n_lic of the DLC files are bound to a license (.rap): they unlock as they are, no need to decrypt them"
    # the skins' models are in the update's archives: without a readable patch1.psarc_s a picked skin is invisible
    bad=""
    for n in patch1 patch3 patch4; do
        [ "$(head -c 4 "$game/dev_hdd0/game/$title/USRDIR/patch/psarc/$n.psarc_s" 2>/dev/null)" = PSAR ] || bad="${bad:+$bad, }$n.psarc_s"
    done
    [ -n "$bad" ] && echo "  note: game/dev_hdd0/game/$title/USRDIR/patch/psarc lacks a readable $bad: most DLC skins (Kevin Butler, Reaper, the amps) are in patch1.psarc_s, so with it missing Cole is invisible in them. Install the game's last update in RPCS3 and run setup again"
else
    echo "  DLC: none found (optional: install it in RPCS3 and run setup again, or put its unlock files, *.edat, in the port's dlc folder)"
fi
inst="${hdd0:+$hdd0/game/${title}_INSTALL}"
if [ -n "$inst" ] && [ -d "$inst" ] && [ ! -d "$game/dev_hdd0/game/${title}_INSTALL" ]; then copy_tree "$inst" "$game/dev_hdd0/game/${title}_INSTALL" "the game's HDD install from RPCS3 (2.4 GB)"
elif [ ! -d "$game/dev_hdd0/game/${title}_INSTALL" ]; then echo "  the game's HDD install (2.4 GB): the game makes it itself at its first start"; fi

# ------------------------------------------------------------------------------------------------
# RPCS3 decrypts one file per start, without a window (Qt offscreen). An AppImage is unpacked once and its
# AppRun started (no FUSE needed: libfuse2 is missing on many current systems; and APPIMAGE_EXTRACT_AND_RUN
# races with the previous start's clean-up when started again at once).
# First "--headless" (no Qt screen plugin at all). Newer RPCS3 AppImages ship no "offscreen" Qt plugin (only
# wayland, wayland-egl, xcb), so when RPCS3 says it has no such plugin the next way is tried: the desktop's
# Wayland, its X11, then a hidden X server (xvfb-run).
# A missing system library is named with the Ubuntu/Debian package that has it (retrying cannot help there).
rpcs3_libpkg() {
    case "$1" in
        libOpenGL.so.0) echo libopengl0 ;; libEGL.so.1) echo libegl1 ;; libGLX.so.0) echo libglx0 ;;
        libGL.so.1) echo libgl1 ;; libxcb-cursor.so.0) echo libxcb-cursor0 ;; libxkbcommon.so.0) echo libxkbcommon0 ;;
        libxkbcommon-x11.so.0) echo libxkbcommon-x11-0 ;; libfuse.so.2) echo libfuse2 ;; libSDL2-2.0.so.0) echo libsdl2-2.0-0 ;; libSDL3.so.0) echo libsdl3-0 ;;
        libasound.so.2) echo libasound2 ;; libpulse.so.0) echo libpulse0 ;; libfontconfig.so.1) echo libfontconfig1 ;;
        libwayland-client.so.0) echo libwayland-client0 ;; libwayland-egl.so.1) echo libwayland-egl1 ;;
        *) echo "" ;;
    esac
}
rpcs3_decrypt() {
    local f="$1" out="${1%.*}" log="$root/work/logs/rpcs3_decrypt.log" one="$root/work/logs/rpcs3_decrypt.last"
    local plats="headless offscreen" p try lib pkg
    case "$rpcs3bin" in
        *.AppImage|*.appimage)
            if [ ! -x "$cache/rpcs3-appimage/squashfs-root/AppRun" ]; then
                rm -rf "$cache/rpcs3-appimage" && mkdir -p "$cache/rpcs3-appimage"
                (cd "$cache/rpcs3-appimage" && "$rpcs3bin" --appimage-extract >/dev/null 2>&1) || true
            fi
            [ -x "$cache/rpcs3-appimage/squashfs-root/AppRun" ] && rpcs3bin="$cache/rpcs3-appimage/squashfs-root/AppRun" ;;
    esac
    mkdir -p "$root/work/logs"
    [ -n "${WAYLAND_DISPLAY:-}" ] && plats="$plats wayland"
    [ -n "${DISPLAY:-}" ] && plats="$plats xcb"
    command -v xvfb-run >/dev/null 2>&1 && plats="$plats xvfb"
    for p in $plats; do
        for try in 1 2 3; do
            echo "== $(date) $p try $try: $rpcs3bin --decrypt $f" >> "$log"
            case "$p" in
                headless) timeout 300 "$rpcs3bin" --headless --decrypt "$f" > "$one" 2>&1 || true ;;
                xvfb) QT_QPA_PLATFORM=xcb timeout 300 xvfb-run -a "$rpcs3bin" --decrypt "$f" > "$one" 2>&1 || true ;;
                *) QT_QPA_PLATFORM=$p timeout 300 "$rpcs3bin" --decrypt "$f" > "$one" 2>&1 || true ;;
            esac
            cat "$one" >> "$log"
            if [ -f "$out.elf" ] || [ -f "$out.prx" ]; then return 0; fi
            lib=$(sed -n 's/.*error while loading shared libraries: \([^:]*\):.*/\1/p' "$one" | head -1)
            if [ -n "$lib" ]; then
                pkg=$(rpcs3_libpkg "$lib")
                echo "  RPCS3 needs the system library $lib, and this system does not have it."
                [ -n "$pkg" ] && echo "  On Ubuntu/Debian (also inside Distrobox): sudo apt install $pkg   then run setup.sh again."
                return 0
            fi
            [ "$p" = headless ] && break   # (one try: RPCS3 builds without --headless, or it failed: go on)
            grep -qiE "platform plugin|connect to display|open display" "$one" && break   # not this way here: try the next
            sleep 2
        done
    done
    if grep -qi "xcb-cursor" "$one" 2>/dev/null; then
        echo "  RPCS3's X11 mode needs libxcb-cursor0. On Ubuntu/Debian: sudo apt install libxcb-cursor0   then run setup.sh again."
    elif grep -qiE "platform plugin|connect to display|open display" "$one" 2>/dev/null; then
        echo "  RPCS3 could not start without a screen. Run setup.sh from the desktop (not over SSH), or install xvfb (sudo apt install xvfb) and run it again."
    fi
    return 0
}
# ps3tool_decrypt <in> <out> [ps3tool's options]: tools/ps3tool.py as a program (Setup's venv Python: pycryptodome), an ELF out
ps3tool_decrypt() {
    [ -f "$root/tools/ps3tool.py" ] || return 1
    local i="$1" o="$2"; shift 2
    rm -f "$o"
    "$venv/bin/python" -I "$root/tools/ps3tool.py" decrypt "$i" "$o" "$@" > "$root/work/logs/ps3tool_decrypt.last" 2>&1 || { cat "$root/work/logs/ps3tool_decrypt.last" | tail -n 5 | sed 's/^/    ps3tool: /'; return 1; }
    [ "$(head -c 4 "$o" 2>/dev/null | od -An -tx1 | tr -d ' \n')" = "7f454c46" ]
}
step 4 "the game's 1.04 EBOOT and the firmware modules decrypted (tools/ps3tool.py, else RPCS3)"
mkdir -p "$root/eboot" "$root/work/logs"
elf="$root/eboot/EBOOT_upd104.elf"
if [ -n "$eboot" ]; then cp -f "$eboot" "$elf"
elif [ ! -f "$elf" ]; then
    bin="$root/eboot/EBOOT_upd104.BIN"
    cp -f "$game/dev_hdd0/game/$title/USRDIR/EBOOT.BIN" "$bin"
    psn=(); psnwhy=""
    if [ "${title:0:2}" = NP ]; then
        # (GitHub #124; tools/setup_build.ps1's step 4) the PSN EBOOT is unlocked with the player's license: the one given
        # is kept where a PS3 (and RPCS3) keeps it, the port's own exdata, under its own name, and handed to ps3tool
        # first; ps3tool also tries every .rap in the folders PS3_RAP_DIR names (the port's exdata, RPCS3's, the folders
        # beside the game) and keeps the one that unlocks it
        # the content id the license is named after: the EBOOT's own (its NPD header), else PARAM.SFO's (GitHub #173 #175)
        cid="$("$venv/bin/python" -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import game_source; print(game_source.npd_content_id(sys.argv[2]))' "$root/tools" "$bin" 2>/dev/null || true)"
        [ -n "$cid" ] || cid="$gcid"
        [ -n "$cid" ] || cid="$(sfo "$game/dev_hdd0/game/$title/PARAM.SFO" CONTENT_ID 2>/dev/null || true)"
        if [ -n "$rap" ] && [ -f "$rap" ]; then
            mkdir -p "$ownex"
            [ "$(readlink -f "$rap")" = "$(readlink -f "$ownex/$(basename "$rap")")" ] || cp -f "$rap" "$ownex/$(basename "$rap")"
            psnrap="$ownex/$(basename "$rap")"
        elif [ -n "$cid" ] && [ -f "$ownex/$cid.rap" ]; then psnrap="$ownex/$cid.rap"
        else psnrap=""; fi
        "$venv/bin/python" -I "$root/tools/ps3tool.py" decrypt -h 2>/dev/null | grep -q -- "--rap" && [ -n "$psnrap" ] && psn=(--rap "$psnrap")
        rapdirs="$ownex"
        while IFS= read -r d; do rapdirs="$rapdirs:$d"; done < <(rp_exdata; near_dirs)
        export PS3_RAP_DIR="$rapdirs"
        [ -n "$rpcs3" ] && export PS3_RPCS3_DIR="$rpcs3"
        gave=""; [ -n "$rap" ] && gave="The .rap you gave ($(basename "$rap")) does not unlock it, and neither does any other .rap setup found. "
        psnwhy="your PSN copy's EBOOT could not be unlocked: it needs your license for this game, ${cid:+the file }${cid:-its .rap file}${cid:+.rap}. ${gave}RPCS3 keeps its licenses in dev_hdd0/home/00000001/exdata (~/.config/rpcs3, or the Flatpak's ~/.var/app/net.rpcs3.RPCS3/config/rpcs3): if the game starts in RPCS3, the right file is there; run setup again with --rap <that file>"
    fi
    if ! ps3tool_decrypt "$bin" "$elf" ${psn[@]+"${psn[@]}"}; then
        rm -f "$elf"
        if [ -n "$psnwhy" ] && [ -z "$rpcs3bin" ]; then echo "  needs: rap $cid"; fail "$psnwhy"; fi
        [ -n "$rpcs3bin" ] || fail "decrypting the game's EBOOT failed (ps3tool, above) and there is no RPCS3 to try instead (--rpcs3-bin <the rpcs3 AppImage>)"
        echo "  ps3tool could not decrypt it: trying RPCS3"
        rpcs3_decrypt "$bin"
    fi
    if [ ! -f "$elf" ] && [ -n "$psnwhy" ]; then echo "  needs: rap $cid"; fail "$psnwhy (RPCS3 could not unlock it either: work/logs/rpcs3_decrypt.log)"; fi
    if [ ! -f "$elf" ]; then
        echo "  RPCS3's last words (work/logs/rpcs3_decrypt.log):"; tail -n 15 "$root/work/logs/rpcs3_decrypt.log" 2>/dev/null | sed 's/^/    /'
        fail "RPCS3 did not write $elf. Please post work/logs/rpcs3_decrypt.log in a GitHub issue. (Or decrypt it yourself: RPCS3 > Utilities > Decrypt PS3 Binaries on $bin, then run setup.sh again with --eboot <the .elf it wrote>)"
    fi
fi
echo "  $elf"
# the three firmware modules the port translates (rebuild.py's inputs step then finds them in work/fw)
mkdir -p "$root/work/fw"
for m in liblv2 libsysmodule libsre; do
    [ -f "$root/work/fw/$m.prx" ] && continue
    cp -f "$game/dev_flash/sys/external/$m.sprx" "$root/work/fw/$m.sprx"
    if ! ps3tool_decrypt "$root/work/fw/$m.sprx" "$root/work/fw/$m.prx"; then
        rm -f "$root/work/fw/$m.prx"
        [ -n "$rpcs3bin" ] || fail "decrypting $m.sprx failed (ps3tool, above) and there is no RPCS3 to try instead (--rpcs3-bin <the rpcs3 AppImage>)"
        rpcs3_decrypt "$root/work/fw/$m.sprx"
    fi
    [ -f "$root/work/fw/$m.elf" ] && mv -f "$root/work/fw/$m.elf" "$root/work/fw/$m.prx"
    [ -f "$root/work/fw/$m.prx" ] || { tail -n 15 "$root/work/logs/rpcs3_decrypt.log" 2>/dev/null | sed 's/^/    /'; fail "decrypting $m.sprx gave no work/fw/$m.prx (RPCS3's output: work/logs/rpcs3_decrypt.log)"; }
    echo "  work/fw/$m.prx"
done

# ------------------------------------------------------------------------------------------------
step 5 "Python tools (work/venv)"
echo "  ready (made in step 2)"

# ------------------------------------------------------------------------------------------------
step 6 "Vulkan headers, SDL3 and glslang (download, then build SDL3 and glslang: a few minutes)"
repo_tgz() {   # repo_tgz <owner/repo> <tag> <dir>: a GitHub tag's source, without the top folder
    if [ -f "$3/.source" ] && [ "$(cat "$3/.source")" = "$1 $2" ]; then echo "  $(basename "$3"): already there"; return; fi
    download "https://codeload.github.com/$1/tar.gz/refs/tags/$2" "$dl/$(basename "$3")-$2.tar.gz" "" "$1 $2"
    rm -rf "$3" && mkdir -p "$3" && tar -xzf "$dl/$(basename "$3")-$2.tar.gz" -C "$3" --strip-components 1
    echo "$1 $2" > "$3/.source"
}
repo_tgz KhronosGroup/Vulkan-Headers v1.3.296 "$deps/Vulkan-Headers"
repo_tgz KhronosGroup/glslang 15.1.0 "$deps/glslang-src"
# SDL3 (the game's window, sound and controllers; SDL2 until 2026-12-05): SDL's official 3.4.22 source, the same
# release as the Windows build's SDL3.dll. Its headers are what the engine compiles against; the library is built here
# from it (tools/buildenv.sh be_sdl3: every video / sound driver SDL finds headers for, each loaded at run time) and put
# beside the game program (work/port/build/libSDL3.so.0, found through the program's RUNPATH $ORIGIN). The headers of
# PulseAudio, PipeWire, ALSA, X11 and its extensions, Wayland, xkbcommon, EGL, libdecor, D-Bus and udev come with it
# (Ubuntu 22.04's -dev packages, 3.0 MB, pinned: be_sdl3_dev), and with the sysroot toolchain they are the only ones it
# sees (not this PC's /usr/include or pkg-config: SteamOS has .pc files without headers, GitHub #169), so no -dev package
# has to be installed (SteamOS, Bazzite). A PC where SDL3 cannot be built at all uses the system's libSDL3.so.0 instead.
# (Another SDL3 for one session: SDL_DYNAMIC_API=/path/to/libSDL3.so.0 tools/play.sh, the same version or newer)
sdlver=3.4.22
if [ ! -f "$deps/sdl3-src/include/SDL3/SDL.h" ] || [ "$(cat "$deps/sdl3-src/.source" 2>/dev/null)" != "SDL3 $sdlver" ]; then
    download https://github.com/libsdl-org/SDL/releases/download/release-$sdlver/SDL3-$sdlver.tar.gz "$dl/SDL3-$sdlver.tar.gz" \
        60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427 "SDL3 $sdlver (source)"
    rm -rf "$deps/sdl3-src" && mkdir -p "$deps/sdl3-src"
    tar -xzf "$dl/SDL3-$sdlver.tar.gz" -C "$deps/sdl3-src" --strip-components 1
    echo "SDL3 $sdlver" > "$deps/sdl3-src/.source"
fi
# the system's SDL3 and the package that has it (named when neither SDL3 can be had)
sdl3pkg() {
    if command -v apt-get >/dev/null 2>&1; then echo "libsdl3-0 (Debian 13, Ubuntu 25.04 and newer; or, to build it: libx11-dev libxext-dev libwayland-dev libxkbcommon-dev libpulse-dev libasound2-dev libudev-dev)"
    elif command -v dnf >/dev/null 2>&1; then echo "SDL3"
    elif command -v pacman >/dev/null 2>&1; then echo "sdl3"
    elif command -v zypper >/dev/null 2>&1; then echo "libSDL3-0"
    else echo "SDL3 (libSDL3.so.0)"; fi
}
unset PORT_SDL3_RUNTIME
BE_SDL3_HAS=""
syssdl=$(ldlist | awk '/libSDL3\.so\.0 .*x86-64/{print $NF}' | head -1)
tick_start "building SDL3 $sdlver (a minute)"
if be_sdl3 "$cache" "$deps/sdl3-src"; then
    tick_stop
    sdllib="$PORT_SDL3_RUNTIME"
    case " $BE_SDL3_HAS " in
        *" pulseaudio "*|*" pipewire "*|*" alsa "*) ;;
        *) if [ -n "$syssdl" ]; then
               echo "  note: the SDL3 built here has no sound driver (no PulseAudio / PipeWire / ALSA library on this PC, or their development files could not be downloaded): the game uses this system's ($syssdl)"
               unset PORT_SDL3_RUNTIME; sdllib="$syssdl"
           else
               echo "  WARNING: the game will have NO SOUND: SDL3 was built without a sound driver (no PulseAudio, PipeWire or ALSA library on this PC, or their development files could not be downloaded)"
               echo "           and the system has no libSDL3.so.0. Install $(sdl3pkg) and run setup again."
           fi ;;
    esac
else
    tick_stop
    [ -n "$syssdl" ] || fail "SDL3 (the game's window, sound and controllers): $BE_WHY, and this system has no libSDL3.so.0. Install $(sdl3pkg) and run setup again"
    echo "  note: SDL3 could not be built here ($BE_WHY): the game uses this system's ($syssdl)"
    sdllib="$syssdl"
fi
mkdir -p "$deps/sdl3-cmake"
cat > "$deps/sdl3-cmake/sdl3-config.cmake" <<EOF
set(SDL3_FOUND TRUE)
set(SDL3_INCLUDE_DIRS "$deps/sdl3-src/include")
set(SDL3_LIBRARIES "$sdllib")
if(NOT TARGET SDL3::SDL3)
  add_library(SDL3::SDL3 SHARED IMPORTED)
  set_target_properties(SDL3::SDL3 PROPERTIES IMPORTED_LOCATION "$sdllib"
    INTERFACE_INCLUDE_DIRECTORIES "$deps/sdl3-src/include")
endif()
EOF
printf 'set(PACKAGE_VERSION "%s")\nset(PACKAGE_VERSION_COMPATIBLE TRUE)\n' "$sdlver" > "$deps/sdl3-cmake/sdl3-config-version.cmake"
export PORT_SDL3_DIR="$deps/sdl3-cmake"
# (built again when the compiler set changed since: its static libraries were compiled against the other one's headers)
if [ ! -f "$deps/glslang-install-linux/lib/cmake/glslang/glslang-config.cmake" ] || [ "$(cat "$deps/glslang-install-linux/.toolchain" 2>/dev/null)" != "$tcid" ]; then
    rm -rf "$deps/glslang-build-linux" "$deps/glslang-install-linux"   # (a failed try leaves CMake's compiler checks cached)
    tick_start "building glslang (a few minutes)"
    "$PORT_CMAKE" -S "$deps/glslang-src" -B "$deps/glslang-build-linux" -G Ninja -DCMAKE_MAKE_PROGRAM="$PORT_NINJA" \
        -DCMAKE_C_COMPILER="$PORT_LLVM/bin/clang" -DCMAKE_CXX_COMPILER="$PORT_LLVM/bin/clang++" -DCMAKE_BUILD_TYPE=Release \
        -DPython3_EXECUTABLE="$venv/bin/python" -DCMAKE_INSTALL_PREFIX="$deps/glslang-install-linux" -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=OFF \
        -DBUILD_EXTERNAL=OFF -DENABLE_OPT=OFF -DENABLE_GLSLANG_BINARIES=OFF -DGLSLANG_TESTS=OFF -DENABLE_HLSL=ON \
        -DENABLE_SPIRV=ON -DGLSLANG_ENABLE_INSTALL=ON -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld > "$deps/glslang-build.log" 2>&1 \
        && "$PORT_CMAKE" --build "$deps/glslang-build-linux" -j "$jobs" >> "$deps/glslang-build.log" 2>&1 \
        && "$PORT_CMAKE" --install "$deps/glslang-build-linux" >> "$deps/glslang-build.log" 2>&1 \
        || fail "building glslang failed (see $deps/glslang-build.log)"
    tick_stop
    echo "$tcid" > "$deps/glslang-install-linux/.toolchain"
fi
# without glslang the build still succeeds, but the game draws nothing (no guest programs): stop here instead
[ -f "$deps/glslang-install-linux/lib/cmake/glslang/glslang-config.cmake" ] \
    || fail "glslang is not where the build looks for it ($deps/glslang-install-linux/lib/cmake/glslang); see $deps/glslang-build.log"
# (fx2, 2026-12-11) AMD FSR 3.1 for Linux (F2 > Graphics > Upscaler "FSR 3.1"): the engine's build makes libffx_fsr3_vk.so
# beside the game (engine/CMakeLists.txt) from the files of AMD's FSR SDK 2.4.0 it needs (MIT, 72 files / 1.4 MB of the
# release's source at its commit, each checked by its SHA-256: tools/ffx_linux/sdk_files.txt), with Microsoft's DXC, the
# shader compiler AMD builds its passes with (the official Linux release, SHA-256 checked; it needs glibc 2.38: on an older
# system the passes go through glslang if this PC has glslangValidator, else FSR 3.1 is not built). None of this can stop
# setup: without it the game is built as before and its "FSR 3.1" runs FSR 2.2.
# (fx3, 2026-12-11) The same fetch (132 files, 2.4 MB) also gives AMD FSR 3 frame generation's source: the engine's build makes
# libffx_fg_vk.so beside the game too (F2 > Quality > Frame generation; without it the row says it is not available).
dxcver=1.10.2611; dxctgz=linux_dxc_2026_11_25.x86_x64.tar.gz
dxcsha=71ee050836a94a9086dd8dfae37c7aa82e7bec55743f4601c3c38d6fb648f005
if "$venv/bin/python" -I "$root/tools/ffx_linux/fetch_sdk.py" --dest "$deps/fidelityfx-sdk-2.4.0"; then
    if [ ! -x "$deps/dxc-$dxcver/bin/dxc" ]; then
        echo "  downloading DXC $dxcver (Microsoft's shader compiler, for AMD FSR 3.1)"
        if curl -fL -sS --retry 2 --connect-timeout 30 -A "inFAMOUS2-port-setup" -o "$dl/$dxctgz.part" \
               "https://github.com/microsoft/DirectXShaderCompiler/releases/download/v$dxcver/$dxctgz" \
           && [ "$(sha256sum "$dl/$dxctgz.part" | cut -c1-64)" = "$dxcsha" ]; then
            mv -f "$dl/$dxctgz.part" "$dl/$dxctgz"
            rm -rf "$deps/dxc-$dxcver" && mkdir -p "$deps/dxc-$dxcver" && tar -xzf "$dl/$dxctgz" -C "$deps/dxc-$dxcver" \
                || { rm -rf "$deps/dxc-$dxcver"; echo "  note: DXC could not be unpacked: FSR 3.1's passes go through glslang if this PC has it"; }
        else
            rm -f "$dl/$dxctgz.part"
            echo "  note: DXC could not be downloaded (or had the wrong SHA-256): FSR 3.1's passes go through glslang if this PC has it"
        fi
    fi
    [ -x "$deps/dxc-$dxcver/bin/dxc" ] && echo "  DXC $dxcver: $deps/dxc-$dxcver (licences: LICENSE-MS.txt, LICENSE-LLVM.txt)"
else
    echo "  note: AMD FSR 3.1 will not be built (its source could not be had): the Upscaler row's FSR 3.1 runs FSR 2.2"
fi
echo "  deps ready"

# ------------------------------------------------------------------------------------------------
export PORT_JOBS="$jobs" PORT_LIFT_JOBS="$jobs"
echo "  build jobs: $jobs_why"
# A Steam Deck (board vendor Valve): the engine for its CPU (Zen 2), as every Deck build of this branch and its PGO
# profiles were compiled. -ffp-contract=off stays with it: with FMA there, contraction would change float results, and the
# exactness checks assume it off. The lifted code keeps x86-64-v3. PORT_C_EXTRA set (even empty) = yours instead.
# PORT_TEST_BOARD_VENDOR=<text> stands for the board vendor here and in step 7's profile check (tests only: =none runs
# another PC's path on a Deck).
vendor="${PORT_TEST_BOARD_VENDOR-$(cat /sys/devices/virtual/dmi/id/board_vendor 2>/dev/null || true)}"   # (|| true: set -e)
if [ -z "${PORT_C_EXTRA+x}" ] && [ "$vendor" = Valve ]; then
    export PORT_C_EXTRA="-march=znver2 -ffp-contract=off"; echo "  engine flags: the Steam Deck's CPU ($PORT_C_EXTRA)"
fi
exe="$root/work/port/build/Infamous2Recomp"
# The engine is configured and compiled anew when the compiler set changed (step 2; the game module's objects stay:
# it links nothing but itself)
if [ "$(cat "$root/work/setup-toolchain" 2>/dev/null)" != "$tcid" ]; then
    for b in "$root/work/port/build" "$root/work/port/build-train" "$root/work/port/build-train-eng"; do
        [ -f "$b/CMakeCache.txt" ] && rm -rf "$b/CMakeCache.txt" "$b/CMakeFiles" "$b/build.ninja" "$b/.ninja_deps" "$b/.ninja_log" "$b/cmake_install.cmake"
    done
    mkdir -p "$root/work" && echo "$tcid" > "$root/work/setup-toolchain"
fi
buildfailed="the build failed: see work/logs/ (python3 -I tools/build_errors.py work/logs/compile.log)"
if [ $pgo = 0 ]; then
    step 7 "translating and compiling the game (the long part: 15-60 minutes; each part says what it is and how far it is)"
    # The release's module profile (tools/module_profile.py): PGO counts trained ONCE on the port's PC, shipped as a
    # release asset (SHA-256 checked) and given Linux's function names here; nothing runs the game. PORT_MODULE_PROFILE=
    # <.proftext[.gz]> takes a local one (tests), PORT_SHIPPED_PGO=0 none. The same for the engine when the release ships
    # an engine profile too (slim_assets.json "engine_profile"; PORT_ENGINE_PROFILE=<.proftext[.gz]> a local one): it goes
    # to PORT_ENGINE_PGO; without one the engine is compiled the normal way, as before.
    # A profile entry with "only_on": "steam-deck" (the Steam Deck fork's profiles) is downloaded and used on a Steam
    # Deck only (board vendor Valve, as the engine flags above; tools/module_profile.py checks it): on another PC one
    # line says so before the compile, and the game is compiled the normal way. Without the key: every PC, as before.
    # relprof <key>: the release's profile <key> downloaded into tools-cache/dl (SHA-256 checked) -> rptext, else "" + rpwhy
    # (rponly=<kind of PC> when the profile is for another kind of PC: nothing downloaded)
    relprof() {
        local url="" sha="" name="" kind=""; rptext=""; rpwhy="this version has no ${1%_profile} profile"; rponly=""
        read -r url sha name <<<"$("$venv/bin/python" -I "$root/tools/module_profile.py" asset --key "$1" 2>/dev/null)" || true
        [ -n "$name" ] || return 0
        if [ "$url" = only_on ]; then
            kind="$sha"; [ "$sha" != steam-deck ] || kind="the Steam Deck"
            rponly="$sha"; rpwhy="the shipped training files are for $kind only (PORT_TRAIN_PGO=1 ./setup.sh --setup --pgo trains on this PC)"
            return 0
        fi
        rptext="$dl/$name"
        if [ ! -f "$rptext" ] || [ "$(sha256sum "$rptext" | cut -c1-64)" != "$sha" ]; then
            echo "  downloading the release's ${1%_profile} profile ($name)"
            if curl -fsSL --retry 2 --connect-timeout 30 -A "inFAMOUS2-port-setup" -o "$rptext.part" "$url" \
               && [ "$(sha256sum "$rptext.part" | cut -c1-64)" = "$sha" ]; then mv -f "$rptext.part" "$rptext"
            else rm -f "$rptext.part"; rptext=""; rpwhy="its download failed ($url)"; fi
        fi
    }
    mp=""; mpwhy="this version has no module profile"; mptext="${PORT_MODULE_PROFILE:-}"; mpsaid=0
    ep=""; eptext="${PORT_ENGINE_PROFILE:-}"
    if [ "${PORT_SHIPPED_PGO:-1}" = 0 ]; then mpwhy="PORT_SHIPPED_PGO=0"; mptext=""; eptext=""
    else
        if [ -z "$mptext" ]; then
            relprof module_profile; mptext="$rptext"; mpwhy="$rpwhy"
            if [ -n "$rponly" ]; then echo "  pgo: not used: $mpwhy"; mpsaid=1; fi   # said now, before the long compile
        fi
        if [ -z "$eptext" ]; then relprof engine_profile; eptext="$rptext"; fi
    fi
    if [ -n "$mptext" ]; then
        mp="$root/work/pgo-setup/release-$(sha256sum "$mptext" | cut -c1-12).profdata"
        for f in "$root"/work/pgo-setup/release-*.profdata; do [ "$f" = "$mp" ] || rm -f "$f"; done
        "$venv/bin/python" -I "$root/tools/module_profile.py" prepare --text "$mptext" --out "$mp" --abi itanium \
            --llvm-profdata "$cache/llvm/bin/llvm-profdata" || { mp=""; mpwhy="this LLVM could not read it"; }
    fi
    if [ -n "$mp" ] && [ -n "$eptext" ]; then
        ep="$root/work/pgo-setup/shipped-engine-$(sha256sum "$eptext" | cut -c1-12).profdata"
        for f in "$root"/work/pgo-setup/shipped-engine-*.profdata; do [ "$f" = "$ep" ] || rm -f "$f"; done
        "$venv/bin/python" -I "$root/tools/module_profile.py" prepare --text "$eptext" --out "$ep" --abi itanium \
            --llvm-profdata "$cache/llvm/bin/llvm-profdata" || ep=""
    fi
    if [ -n "$mp" ] && PORT_PGO="use:$mp" PORT_ENGINE_PGO="${ep:+use:$ep}" "$venv/bin/python" -I "$root/tools/rebuild.py"; then
        echo "  pgo: used (the release's profile, trained once on the port's PC; nothing ran here)"
        if [ -n "$ep" ]; then echo "  pgo: the engine is optimised too (the release's engine profile)"; fi
        echo "used (the release's profile)" > "$root/work/setup-pgo"
    else
        if [ -n "$mp" ]; then mpwhy="the compile with it failed (work/logs/module.log)"; echo "  $mpwhy: compiling the game the normal way"; fi
        "$venv/bin/python" -I "$root/tools/rebuild.py" || fail "$buildfailed"
        [ $mpsaid = 1 ] || echo "  pgo: not used: $mpwhy"
        rm -f "$root/work/setup-pgo"
    fi
else
    # --pgo: tools/setup_build.ps1 -Pgo's steps 8-10, the same rules. On Linux the ENGINE is trained too (it is compiled
    # here anyway; Windows' comes prebuilt with the release, so Windows trains the game module only). rb <module PGO>
    # <module dir> <engine PGO> <engine dir> <rebuild.py arguments>: tools/rebuild.py with PORT_PGO / PORT_BUILD /
    # PORT_ENGINE_PGO / PORT_ENGINE_BUILD set for this one call ("" = unset); its lines go on and into $rbout
    rbout="$root/work/logs/setup-rebuild.out"
    rb() {
        local mode="$1" dir="$2" emode="$3" edir="$4"; shift 4
        ( if [ -n "$mode" ]; then export PORT_PGO="$mode"; else unset PORT_PGO; fi
          if [ -n "$dir" ]; then export PORT_BUILD="$dir"; else unset PORT_BUILD; fi
          if [ -n "$emode" ]; then export PORT_ENGINE_PGO="$emode"; else unset PORT_ENGINE_PGO; fi
          if [ -n "$edir" ]; then export PORT_ENGINE_BUILD="$edir"; else unset PORT_ENGINE_BUILD; fi
          exec "$venv/bin/python" -I "$root/tools/rebuild.py" "$@" ) 2>&1 | tee "$rbout"
        return "${PIPESTATUS[0]}"
    }
    unset PORT_PGO PORT_BUILD PORT_ENGINE_PGO PORT_ENGINE_BUILD
    llvmprof="$cache/llvm/bin/llvm-profdata"
    profile_ok() { "$llvmprof" show "$1" >/dev/null 2>&1; }   # this LLVM reads it
    train="$root/work/port/build-train"; traine="$root/work/port/build-train-eng"
    pgodir="$root/work/pgo-setup"
    test="${PORT_PGO_TEST:-}"
    # The training runs (tools/pgo_train.py): PORT_PGO_TRAIN, else tools/pgo_scenes/runs.txt's first line (a release that
    # ships training saves there can name its runs, e.g. "opening,street,plaza"), else the new game only: the same
    # training for every player and every region
    pgo_runs="opening"
    if [ -f "$root/tools/pgo_scenes/runs.txt" ]; then
        r="$(head -n 1 "$root/tools/pgo_scenes/runs.txt" | tr -d ' \r')"; [ -n "$r" ] && pgo_runs="$r"
    fi
    eng=1; [ "${PORT_PGO_ENGINE:-1}" = 0 ] && eng=0
    why=""; used=""; pd=""; pde=""; fallback=0; ewhy=""
    [ $eng = 0 ] && ewhy="PORT_PGO_ENGINE=0"
    [ "$test" = fail:llvm ] && llvmprof=""
    [ -n "$llvmprof" ] && [ -x "$llvmprof" ] || { llvmprof=""; why="the port's LLVM has no llvm-profdata"; }
    # the last training's profiles: work/pgo-setup/setup-<time>.profdata (the game module) and engine-<time>.profdata
    kept=""; kepte=""
    if [ -n "$llvmprof" ]; then
        kept="$(ls -1 "$pgodir"/setup-*.profdata 2>/dev/null | sort | tail -n 1)"
        if [ -n "$kept" ] && ! profile_ok "$kept"; then
            echo "  the last training's profile ($(basename "$kept")) cannot be read by this LLVM: training again"
            rm -f "$kept"; kept=""
        fi
        if [ -n "$kept" ] && [ $eng = 1 ]; then
            kepte="$pgodir/engine-${kept##*/setup-}"
            if [ ! -f "$kepte" ] || ! profile_ok "$kepte"; then kepte=""; fi
        fi
    fi
    if [ -n "$kept" ]; then step 7 "translating the game, then compiling it with what the last training on this PC learned (15-60 minutes)"
    elif [ -n "$why" ]; then step 7 "translating and compiling the game (the long part: 15-60 minutes)"
    else step 7 "translating the game, then compiling a training build (the long part: 15-60 minutes)"; fi
    "$venv/bin/python" -I "$root/tools/rebuild.py" --only inputs,port,firmware,ppu,spu,jobs || fail "$buildfailed"
    if [ -n "$kept" ]; then
        if rb "use:$kept" "" "${kepte:+use:$kepte}" "" --only compile && hasmod "$root/work/port/build"; then
            fallback=1
            if grep -qE 'PGO WARNING|-- retrain when these are hot' "$rbout" || [ "$test" = stale ]; then
                echo "  hot code changed since the last training: training again (the game just built stays if that does not work)"
            elif [ $eng = 1 ] && [ -z "$kepte" ]; then
                echo "  the last training has no engine profile: training again, the engine too (the game just built stays if that does not work)"
            else used="the training of $(date -r "$kept" +%F) still fits this version"; fi
        else echo "  compiling with the last training failed: training again"; fi
    fi
    if [ -z "$used" ] && [ -z "$why" ]; then
        rm -f "$train/libInfamous2Game.so" "$train/libInfamous2Game_v2.so" "$train/Infamous2Recomp"   # never train an older one
        echo "  compile log: work/logs/module-build-train.log"
        tbuilt=0
        if [ $eng = 1 ]; then   # the engine (work/port/build-train-eng) and the game module, both instrumented
            if rb gen "$train" gen "$traine" --only compile && hasmod "$train" && [ -x "$train/Infamous2Recomp" ] \
               && [ "$test" != fail:enginetrain ] && [ "$test" != fail:trainbuild ]; then tbuilt=1
            else
                eng=0; ewhy="its training build did not compile (work/logs/compile-build-train-eng.log)"
                echo "  the engine's training build did not compile: training the game module only"
                rm -f "$train/Infamous2Recomp"
            fi
        fi
        if [ $tbuilt = 0 ]; then
            if ! rb gen "$train" "" "" --only compile || ! hasmod "$train" || [ ! -x "$train/Infamous2Recomp" ] || [ "$test" = fail:trainbuild ]; then
                why="the training build did not compile (work/logs/module-build-train.log)"
            fi
        fi
    fi
    if [ -n "$used" ]; then step 8 "training: not needed ($used)"
    elif [ -n "$why" ]; then step 8 "training: skipped"
    else step 8 "training the build on your PC (the game plays by itself in a window: please don't touch it)"; fi
    if [ -z "$used" ] && [ -z "$why" ]; then
        mkdir -p "$pgodir"
        # a new name every time: a profile at the same path whose content changed would not rebuild anything
        stamp="$(date +%Y%m%d-%H%M%S)"; pd="$pgodir/setup-$stamp.profdata"; pde=""
        targs=()
        if [ $eng = 1 ]; then pde="$pgodir/engine-$stamp.profdata"; targs=(--engine-profdata "$pde"); fi
        stopafter=0; case "$test" in stopafter:*) stopafter="${test#stopafter:}" ;; esac
        "$venv/bin/python" -I "$root/tools/pgo_train.py" --exe "$train/Infamous2Recomp" --profdata "$pd" ${targs[@]+"${targs[@]}"} \
            --llvm-profdata "$llvmprof" --runs "${PORT_PGO_TRAIN:-$pgo_runs}" --stop-after "$stopafter" 2>&1 | tee "$root/work/logs/pgo-train.log"
        if [ "${PIPESTATUS[0]}" != 0 ] || [ ! -f "$pd" ]; then
            w="$(sed -n 's/^ *why: *//p' "$root/work/logs/pgo-train.log" | tail -n 1)"
            why="the training run gave nothing usable: ${w:-see the lines above}"
            rm -f "$pd" "$pde"; pd=""; pde=""
        elif [ -n "$pde" ] && [ ! -f "$pde" ]; then
            w="$(sed -n 's/^ *engine: not used: *//p' "$root/work/logs/pgo-train.log" | tail -n 1)"
            ewhy="${w:-its counters were not usable}"; pde=""
        fi
    elif [ -z "$used" ]; then echo "  skipped: $why"; fi
    [ "${PORT_PGO_KEEP_TRAIN:-}" = 1 ] || rm -rf "$train" "$traine"   # the training build is never the game
    if [ -n "$used" ]; then step 9 "compiling the game, optimised for this PC: done in step 7"
    else
        if [ -n "$pd" ]; then step 9 "compiling the game, optimised for this PC"; else step 9 "compiling the game"; fi
        built=0
        if [ -n "$pd" ]; then
            echo "  compile log: work/logs/module.log"
            if rb "use:$pd" "" "${pde:+use:$pde}" "" --only compile && [ "$test" != fail:compile ]; then built=1; used="trained on this PC now"
            else why="the optimised compile failed (work/logs/module.log, work/logs/compile.log)"; fi
        fi
        if [ $built = 0 ]; then
            if [ $fallback = 1 ] && [ -z "$pd" ]; then used="the last training, partly out of date: $why"; pde="$kepte"
            else
                echo "  note: Optimise for this PC did not work this time ($why): compiling the game the normal way"
                echo "  compile log: work/logs/module.log"
                pde=""
                rb "" "" "" "" --only compile || fail "$buildfailed"
            fi
        fi
    fi
    if [ -n "$used" ]; then
        [ -n "$kepte" ] && [ -z "$pde" ] && [ "$used" != "trained on this PC now" ] && pde="$kepte"
        echo "  pgo: used ($used)"
        if [ -n "$pde" ]; then echo "  pgo: the engine is optimised too"
        else echo "  pgo: the engine is compiled the normal way${ewhy:+ (its training: $ewhy)}"; fi
        if [ -n "$pd" ]; then for f in "$pgodir"/setup-*.profdata "$pgodir"/engine-*.profdata; do
            [ "$f" = "$pd" ] || [ "$f" = "$pde" ] || rm -f "$f"; done; fi
        if [ "$used" = "trained on this PC now" ]; then echo "used (trained on this PC on $(date +%F))"; else echo "used ($used)"; fi > "$root/work/setup-pgo"
    else
        echo "  pgo: not used: $why"
        echo "not used: $why" > "$root/work/setup-pgo"
    fi
fi
[ -x "$exe" ] || fail "no $exe after the build"
hasmod "$root/work/port/build" || fail "no game module (work/port/build/libInfamous2Game*.so) after the build"
if [ -n "${PORT_SDL3_RUNTIME:-}" ] && [ ! -f "$root/work/port/build/libSDL3.so.0" ]; then cp -f "$PORT_SDL3_RUNTIME" "$root/work/port/build/"; fi
# (a system SDL3: no copy beside the program, an older build's one would shadow it)
if [ -z "${PORT_SDL3_RUNTIME:-}" ]; then rm -f "$root/work/port/build/libSDL3.so.0"; fi
# what the game program needs at run time (with tools-cache/sysroot: glibc 2.35 or newer, SDL3 beside it, no C++ library)
chk=(); [ "$toolchain" = sysroot ] && chk=(--max-glibc "$BE_GLIBC_MIN" --not-needed libstdc++.so.6,libgcc_s.so.1)
if needs=$("$PORT_PY" -I "$root/tools/buildenv.py" elf "$exe" ${chk[@]+"${chk[@]}"} 2>&1); then
    echo "  the game program needs: $(printf '%s\n' "$needs" | sed -n 's/^needs: //p') (glibc $(printf '%s\n' "$needs" | sed -n 's/^glibc: //p') or newer)"
else
    echo "  note: the game program was built, but $(printf '%s\n' "$needs" | sed -n 's/^why: //p'): it may not start on another PC (it does on this one)"
fi
# Built inside a container (Distrobox: the way for systems without build tools): the program uses the
# container's libraries, so tools/play.sh says where to start it when it is started outside
if [ -f /run/.containerenv ] || [ -f /.dockerenv ] || [ -n "${CONTAINER_ID:-}" ]; then echo "${CONTAINER_ID:-}" > "$root/work/built-in-container"
else rm -f "$root/work/built-in-container"; fi

# ------------------------------------------------------------------------------------------------
step $nsteps "desktop launcher"
if [ $desktop = 1 ]; then
    apps="${XDG_DATA_HOME:-$HOME/.local/share}/applications"; mkdir -p "$apps"
    icon="$root/work/icon/icon0.png"; mkdir -p "$root/work/icon"; cp -f "$disc/PS3_GAME/ICON0.PNG" "$icon" 2>/dev/null || icon=""
    cat > "$apps/infamous2-port.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=inFAMOUS 2 (PC port)
Comment=inFAMOUS 2, natively on Linux (your own copy, recompiled)
Exec="${root//%/%%}/tools/play.sh"
Path=$root
${icon:+Icon=$icon}
Terminal=false
Categories=Game;
EOF
    echo "  $apps/infamous2-port.desktop"
else echo "  skipped (--no-desktop)"; fi
# (GitHub #40) last: the game program and its module still there and not empty a few seconds later (on Windows an
# antivirus removed a freshly built game after Setup said it was ready; the same check here)
gone_files() {
    local g=""
    [ -s "$exe" ] && [ -x "$exe" ] || g="Infamous2Recomp (the game program)"
    [ -s "$root/work/port/build/libInfamous2Game.so" ] || [ -s "$root/work/port/build/libInfamous2Game_v2.so" ] \
        || g="${g:+$g and }libInfamous2Game.so (the game itself)"
    printf '%s' "$g"
}
sleep 3
g="$(gone_files)"
[ -z "$g" ] || fail "the game was built, but $g is missing or empty in work/port/build: something removed it (a security tool, or a disk that is full or failing). Allow the port's folder ($root) in that tool, check the disk, then run ./setup.sh again"
echo "  the game: work/port/build/Infamous2Recomp and its game module are there"
echo "== done in $(( ($(date +%s) - t0) / 60 )) min: play with tools/play.sh (or the desktop launcher). RPCS3 is not needed (the game's update and firmware files are in game/)."
if [ -L "$game/disc" ]; then echo "  your game is used from $(readlink "$game/disc"): it has to be there whenever you play"; fi
