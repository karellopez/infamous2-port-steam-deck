"""The F2 menu's settings as data, and the launcher's settings checked against them (2026-12-05).

    python -I tools/check_settings_parity.py [--out <json>] [--launcher <json>] [--quiet]

One layout for the in-game F2 menu and the launcher (work/setup_design/SETTINGS_LAYOUT.md). This tool
1. EXTRACTS the menu's rows from the engine's source -- engine/libs/video/vk_overlay_menu.inc (the rows:
   id, label, kind, choices, hint), vk_overlay.cpp (kGroups: pages, order, headings; the value arrays),
   vk_overlay_aa.inc / vk_overlay_shadow.inc (their value arrays) -- and joins them with INI below: the
   settings.ini key(s) each row writes, what each choice writes, its default. tools/play.ps1's
   PS3_OVERLAY_DEFAULTS (the launcher's defaults, below settings.ini) wins over INI's defaults.
   Written to work/setup_design/settings_table.json (--out), which the launcher helper builds from.
2. CHECKS that INI still fits the source (a row without an INI entry, a choice count that differs from
   its values, a group naming a row that does not exist): exit 1 with the reasons.
3. COMPARES the launcher's own table (--launcher, default work/setup_design/launcher_table.json; the
   same "rows" shape: key, ini, choices[].writes, default, page) with the menu's: keys, choices, the
   values they write, defaults and pages. No launcher table yet: says so, exit 0. A mismatch: exit 1.

Kinds: choice (choices[i].writes = {KEY: value, ...}), toggle (on/off writes), slider (min, max, step;
`write` = the number shown times `scale` in `format`), action (a button; `writes` when it sets keys),
info (a line to read), list (rows the running game makes: mods, cheats, trophies, supporters).
`dynamic` choices come from the disc or the mods folder at run time (the languages, texture packs).
"""
import argparse
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VIDEO = os.path.join(ROOT, "engine", "libs", "video")


def design_dir():
    """work/setup_design (not in git): this checkout's, else the main checkout's when run from a worktree."""
    own = os.path.join(ROOT, "work", "setup_design")
    if os.path.isdir(own):
        return own
    try:
        with open(os.path.join(ROOT, ".git"), encoding="utf-8") as f:   # a worktree: "gitdir: <main>/.git/worktrees/<name>"
            g = f.read().strip().split(":", 1)[1].strip().replace("\\", "/")
        main = os.path.normpath(g.split("/.git/")[0])
        if os.path.isdir(os.path.join(main, "work", "setup_design")):
            return os.path.join(main, "work", "setup_design")
    except (OSError, IndexError):
        pass
    return own


OUT = os.path.join(design_dir(), "settings_table.json")
LAUNCHER = os.path.join(design_dir(), "launcher_table.json")

# ---- what each row writes (the part C source cannot say plainly) --------------------------------------
# values: ("array", name) a C array of the value strings (or ints) in choice order; ("kval",) the
# `kVal[]` declared just before the row; ("list", [...]); ("index",) the choice's index ("%d");
# ("multi", {KEY: values-spec, ...}) several keys per choice; ("toggle", on, off);
# ("slider", scale, fmt); ("dynamic", note); ("action", writes-or-None).
# default: the value written (a choice: one of its values; multi: a dict); None = nothing (unset).
# game_only: works only while the game runs (the launcher greys it with "in game (F2)" or leaves it out).
INI = {
    # Display
    "fps":       dict(ini="PS3RECOMP_FPS_CAP", values=("array", "kCap"), default="60"),
    "present":   dict(ini="PS3RECOMP_VK_PRESENT", values=("array", "kPresent"), default="mailbox"),
    "full":      dict(ini="PS3RECOMP_VK_FULLSCREEN", values=("toggle", "1", "0"), default="0"),
    "capture":   dict(ini="PS3RECOMP_VK_CAPTURE_FRIENDLY", values=("toggle", "1", "0"), default="0"),
    "aspect":    dict(ini="PS3RECOMP_ASPECT", values=("array", "kAspect"), default="16:9"),
    "fov":       dict(ini="PS3_FOV", values=("slider", 1, "%d"), default="100"),
    "theme":     dict(ini="PS3_OVERLAY_THEME", values=("list", ["hero", "infamous"]), default="hero"),
    "hudscale":  dict(ini="PS3RECOMP_HUD_SCALE", values=("slider", 1, "%d"), default="100"),
    # Quality
    "preset":    dict(ini="PS3_QUALITY_PRESET", values=("array", "kQualityVal"), default=None),
    "res":       dict(ini="PS3RECOMP_RENDER_SCALE", values=("array", "kScale"), default="1"),
    "upmode":    dict(ini="PS3RECOMP_UPSCALE_MODE", values=("array", "kUpMode"), default="off"),
    "uptech":    dict(ini="PS3RECOMP_UPSCALER", values=("array", "kUpTech"), default="auto"),
    "framegen":  dict(ini="PS3RECOMP_FRAMEGEN", values=("list", ["0", "1"]), default="0"),   # (fx3) AMD FSR 3 frame generation
    "aa":        dict(ini=["PS3RECOMP_AA", "PS3RECOMP_MSAA"], values=("multi", {"PS3RECOMP_AA": ("array", "post"), "PS3RECOMP_MSAA": ("array", "ms")}),
                      default={"PS3RECOMP_AA": "smaa", "PS3RECOMP_MSAA": "off"}),
    "thin":      dict(ini="PS3RECOMP_ALPHA_AA", values=("toggle", "on", "off"), default="off"),
    "sharpen":   dict(ini="PS3RECOMP_SHARPEN", values=("slider", 0.01, "%.2f"), default="0.30"),
    "aniso":     dict(ini="PS3RECOMP_ANISO", values=("array", "kAniso"), default="16"),
    "up":        dict(ini="PS3RECOMP_UPSCALE", values=("array", "kUp"), default="fsr"),
    "hdtex":     dict(ini="PS3_HDTEX", values=("toggle", "1", "0"), default="0"),
    # World
    "detail":    dict(ini="PS3RECOMP_DETAIL_DISTANCE", values=("slider", 0.01, "%.2f"), default="1.00"),
    "shlod":     dict(ini="PS3RECOMP_SHADOW_LOD", values=("list", ["1", "20"]), default="1"),
    "crowd":     dict(ini="PS3_CROWD_DENSITY", values=("array", "kCrowdPct"), default="100"),
    "trim":      dict(ini=["PS3RECOMP_MESH_TRIM", "PS3RECOMP_EDGE_VP"],
                      values=("multi", {"PS3RECOMP_MESH_TRIM": ("list", ["1", "0", "1"]), "PS3RECOMP_EDGE_VP": ("list", ["1", "1", "0"])}),
                      default={"PS3RECOMP_MESH_TRIM": "0", "PS3RECOMP_EDGE_VP": "1"}),
    # Lighting and effects
    "shadowres": dict(ini="PS3RECOMP_SHADOW_RES", values=("array", "kShadowQualityVal"), default="2"),
    "soft":      dict(ini="PS3RECOMP_SOFT_SHADOWS", values=("index",), default="0"),
    "ao":        dict(ini="PS3RECOMP_SSAO", values=("index",), default="0"),
    "aoS":       dict(ini="PS3RECOMP_SSAO_STRENGTH", values=("slider", 1, "%d"), default="100"),
    "dither":    dict(ini="PS3RECOMP_LIGHT_DITHER", values=("toggle", "1", "0"), default="0"),
    "tsh":       dict(ini="PS3RECOMP_TONE_SHADOWS", values=("slider", 1, "%d"), default="0"),
    "tmid":      dict(ini="PS3RECOMP_TONE_MIDTONES", values=("slider", 1, "%d"), default="0"),
    "thi":       dict(ini="PS3RECOMP_TONE_HIGHLIGHTS", values=("slider", 1, "%d"), default="0"),
    "clar":      dict(ini="PS3RECOMP_CLARITY", values=("slider", 1, "%d"), default="0"),
    "glow":      dict(ini="PS3RECOMP_FX_GLOW", values=("kval",), default="1"),
    "dof":       dict(ini="PS3RECOMP_DOF", values=("array", "kDof"), default="1"),
    "fxres":     dict(ini="PS3RECOMP_FX_RES", values=("kval",), default="1"),
    "dofres":    dict(ini="PS3RECOMP_DOF_RES", values=("kval",), default="0"),
    "edge":      dict(ini="PS3RECOMP_EDGE_BLUR", values=("toggle", "1", "0"), default="1"),
    "ps3look":   dict(ini=None, values=("action", None), default=None, game_only=True),
    "ps3reset":  dict(ini=None, values=("action", {"PS3RECOMP_SOFT_SHADOWS": "0", "PS3RECOMP_SSAO": "0", "PS3RECOMP_SSAO_STRENGTH": "100",
                                                   "PS3RECOMP_LIGHT_DITHER": "0", "PS3RECOMP_TONE_SHADOWS": "0", "PS3RECOMP_TONE_MIDTONES": "0",
                                                   "PS3RECOMP_TONE_HIGHLIGHTS": "0", "PS3RECOMP_CLARITY": "0", "PS3RECOMP_SHADOW_RES": "1"}),
                      default=None),
    # Controls
    "input":     dict(ini="PS3_INPUT_MODE", values=("list", ["both", "controller", "keyboard"]), default="both"),
    "icons":     dict(ini="PS3_BUTTON_ICONS", values=("list", ["auto", "playstation", "xbox", "keyboard"]), default="auto"),
    "rumble":    dict(ini="PS3_RUMBLE", values=("toggle", "1", "0"), default="1"),
    "rumbleS":   dict(ini="PS3_RUMBLE_STRENGTH", values=("slider", 1, "%d"), default="100"),
    "mouse":     dict(ini="PS3_MOUSE_MODE", values=("list", ["stick", "direct"]), default="stick"),
    "sens":      dict(ini="PS3_MOUSE_SENS", values=("slider", 0.01, "%.2f"), default="1.00"),
    "invy":      dict(ini="PS3_MOUSE_INVERT_Y", values=("toggle", "1", "0"), default="0"),
    "aim":       dict(ini="PS3_MOUSE_AIM_SENS", values=("slider", 0.01, "%.2f"), default="1.00"),
    "remap":     dict(ini=None, values=("action", None), default=None, game_only=True,
                      note="Writes input.toml (PS3_INPUT_MAP), not settings.ini."),
    "mapspd":    dict(ini="PS3_MAP_SPEED", values=("slider", 0.01, "%.2f"), default="1.00"),
    "mapkey":    dict(ini="PS3_MAP_KEY_SPEED", values=("slider", 0.01, "%.2f"), default="1.00"),
    "mapalt":    dict(ini="PS3_MAP_ALT_MK", values=("toggle", "1", "0"), default="0"),
    "mapmouse":  dict(ini="PS3_MAP_MOUSE_SPEED", values=("slider", 0.01, "%.2f"), default="1.00"),
    # Audio and language
    "vol":       dict(ini="PS3_AUDIO_VOLUME", values=("slider", 1, "%d"), default="100"),
    "musicvol":  dict(ini="PS3_MUSIC_VOLUME", values=("slider", 1, "%d"), default="100"),
    "lang":      dict(ini="PS3_LANG", values=("dynamic", "auto, then the kLang codes of the languages on this disc"), default="auto"),
    "voice":     dict(ini="PS3_VOICE_LANG", values=("dynamic", "same, then the kLang names of the dubs on this disc"), default="same"),
    "text":      dict(ini="PS3_TEXT_LANG", values=("dynamic", "same, then the kLang names of the text languages on this disc"), default="same"),
    # Interface
    "discord":   dict(ini="PS3_DISCORD", values=("toggle", "1", "0"), default="0"),
    "hud":       dict(ini="PS3_OVERLAY_HUD", values=("toggle", "1", "0"), default="1"),
    "corner":    dict(ini="PS3_OVERLAY_HUD_CORNER", values=("index",), default="0"),
    "hudop":     dict(ini="PS3_OVERLAY_HUD_OPACITY", values=("slider", 0.01, "%.2f"), default="0.55"),
    "graph":     dict(ini="PS3_OVERLAY_HUD_GRAPH", values=("toggle", "1", "0"), default="1"),
    "cpu":       dict(ini="PS3_OVERLAY_HUD_CPU", values=("toggle", "1", "0"), default="1"),
    # Mods (page 7: the static rows; the mods' own rows are a list)
    "mods":      dict(ini="PS3_GAME_MODS", values=("toggle", "1", "0"), default="1"),
    "restart":   dict(ini=None, values=("action", None), default=None, game_only=True),
    "folder":    dict(ini=None, values=("action", None), default=None),
    "scan":      dict(ini=None, values=("action", None), default=None),
    "zip":       dict(ini=None, values=("action", None), default=None),
    "pack":      dict(ini="PS3_MODS", values=("dynamic", "empty = none, then the texture pack folders in the mods folder"), default=""),
    "reload":    dict(ini=None, values=("action", None), default=None, game_only=True),
    "dump":      dict(ini="PS3_MODS_DUMP", values=("toggle", "1", "0"), default="0"),
    # Updates and About
    "check":     dict(ini=None, values=("action", None), default=None),
    "updquit":   dict(ini=None, values=("action", None), default=None, game_only=True),
    "updnow":    dict(ini=None, values=("action", None), default=None, game_only=True),
    "notes":     dict(ini=None, values=("action", None), default=None),
    "auto":      dict(ini="PS3_UPDATE_CHECK", values=("toggle", "1", "0"), default="1"),
    "port":      dict(ini=None, values=("info",), default=None),
    "by":        dict(ini=None, values=("info",), default=None),
    "dlss":      dict(ini=None, values=("info",), default=None),
    "fsr":       dict(ini=None, values=("info",), default=None),
    "page":      dict(ini=None, values=("action", None), default=None),
    "support":   dict(ini=None, values=("action", None), default=None),
    # Cheats (page 10) and Trophies (page 9): game only
    "remember":  dict(ini=None, values=("action", None), default=None, game_only=True),
    "none":      dict(ini=None, values=("info",), default=None, game_only=True),
    "progress":  dict(ini=None, values=("info",), default=None, game_only=True),
    "grades":    dict(ini=None, values=("info",), default=None, game_only=True),
    "show":      dict(ini=None, values=("list", ["all", "unlocked", "locked"]), default="all", game_only=True, note="Not saved."),
    "reveal":    dict(ini=None, values=("toggle", "1", "0"), default="0", game_only=True, note="Not saved."),
    "got:none":  dict(ini=None, values=("info",), default=None, game_only=True),
    "locked:none": dict(ini=None, values=("info",), default=None, game_only=True),
}
# rows the running game makes (ids built at run time) or that only mark a place: not in INI
GAME_LIST_PAGES = {7: "the mods' own rows", 9: "the trophy list", 10: "the title's cheats", 11: "the supporters"}
SETTING_PAGES = range(0, 7)   # Display .. Effects: every row a setting with a fixed id


def read(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def c_str(lits):
    """Adjacent C string literals (their inner text) -> one str (\\xHH bytes as UTF-8)."""
    b = bytearray()
    for s in lits:
        i = 0
        while i < len(s):
            c = s[i]
            if c == "\\" and i + 1 < len(s):
                n = s[i + 1]
                if n == "x":
                    m = re.match(r"[0-9A-Fa-f]{1,2}", s[i + 2:])
                    b.append(int(m.group(0), 16)); i += 2 + len(m.group(0)); continue
                if n == "u":
                    b += chr(int(s[i + 2:i + 6], 16)).encode("utf-8"); i += 6; continue
                b += {"n": b"\n", "t": b"\t"}.get(n, n.encode("utf-8")); i += 2; continue
            b += c.encode("utf-8"); i += 1
    return b.decode("utf-8", errors="replace")


LIT = r'"((?:[^"\\]|\\.)*)"'


def lits(text):
    return [m.group(1) for m in re.finditer(LIT, text)]


def c_arrays(src):
    """static const ... NAME[...] = { ... }; -> {name: [values as str]} (strings or numbers)"""
    out = {}
    for m in re.finditer(r"static\s+const\s+(?:char\s*\*\s*const|int|char\s*\*)\s+(\w+)\s*\[[^\]]*\]\s*=\s*\{(.*?)\};", src, re.S):
        body = m.group(2)
        v = [c_str([s]) for s in lits(body)] if '"' in body else [x.strip() for x in body.split(",") if x.strip()]
        out.setdefault(m.group(1), v)
    return out


def enums(src):
    return {m.group(1): int(m.group(2)) for m in re.finditer(r"\b(k\w+|[A-Z_]+)\s*=\s*(-?\d+)\b", src)}


def num(expr, en):
    e = expr.strip()
    m = re.match(r"^(?:\(float\))?\s*(-?[\d.]+)f?$", e)
    if m:
        v = float(m.group(1)); return int(v) if v == int(v) else v
    m = re.match(r"^(?:\(float\))?\s*(\w+)$", e)
    if m and m.group(1) in en:
        return en[m.group(1)]
    return None


def split_args(s, n):
    """The first n top-level comma-separated arguments of the text after '('."""
    args, depth, cur, i = [], 0, "", 0
    while i < len(s) and len(args) < n:
        c = s[i]
        if c == '"':
            m = re.match(LIT, s[i:]); cur += m.group(0); i += len(m.group(0)); continue
        if c in "([{": depth += 1
        if c in ")]}":
            if depth == 0: args.append(cur.strip()); break
            depth -= 1
        if c == "," and depth == 0:
            args.append(cur.strip()); cur = ""
        else:
            cur += c
        i += 1
    return args


def functions(src):
    """name -> body text of every `static void name(Rows& R)` (and lang_opts)."""
    out = {}
    for m in re.finditer(r"^static void (\w+)\(Rows& R\)\s*\n\{", src, re.M):
        end = src.find("\n}\n", m.end())
        out[m.group(1)] = (m.end(), src[m.end():end])
    return out


def parse_rows(menu, cpp, arrays, en):
    """page index -> [row dict] in the page function's order (fixed ids only)."""
    pagefn = re.search(r"kPageFn\[[^\]]*\]\s*=\s*\{([^}]*)\}", menu).group(1)
    pagefn = [x.strip() for x in pagefn.split(",") if x.strip()]
    fns = functions(menu)
    hints = {m.group(1): c_str([m.group(2)]) for m in re.finditer(r"static const char (\w+)\[\]\s*=\s*" + LIT, menu + cpp + read(os.path.join(VIDEO, "vk_overlay_aa.inc")) + read(os.path.join(VIDEO, "vk_overlay_shadow.inc")))}
    tone = [dict(id=m.group(1), label=m.group(2), hint=m.group(3)) for m in
            re.finditer(r'\{\s*PS3_LFX_\w+,\s*"(\w+)",\s*"([^"]+)",\s*"([^"]+)"\s*\}', menu)]

    def rows_of(name, seen=()):
        if name not in fns or name in seen:
            return []
        base, body = fns[name]
        out = []
        calls = list(re.finditer(r"\b(mrow_(choice|toggle|slider|action|info)|row_\w+|lang_opts)\(", body))
        for k, m in enumerate(calls):
            nxt = calls[k + 1].start() if k + 1 < len(calls) else len(body)
            region = body[m.end():nxt]
            if m.group(1).startswith("row_"):
                out += rows_of(m.group(1), seen + (name,)); continue
            if m.group(1) == "lang_opts":
                a = split_args(region, 7)
                out.append(dict(id=c_str(lits(a[4])), label=c_str(lits(a[5])), kind="choice", hint=c_str(lits(a[6])), choices=None))
                continue
            kind = m.group(2)
            a = split_args(region, 8)
            if len(a) < 3 or not a[1].startswith('"'):
                if a and len(a) > 2 and a[1] == "t.key" and tone:   # the tone sliders (kTone)
                    for t in tone:
                        out.append(dict(id=t["id"], label=t["label"], kind="slider", hint=t["hint"], min=-100, max=100, step=5))
                continue   # an id made at run time (a list's rows)
            r = dict(id=c_str(lits(a[1])), label=c_str(lits(a[2])) if a[2].startswith('"') else None, kind=kind)
            if kind == "choice":
                o = a[3] if len(a) > 3 else ""
                mm = re.match(r"vs\(\{(.*)\}\)$", o, re.S)
                ma = re.match(r"vs\((\w+),\s*([\w +]+)\)$", o)
                r["choices"] = [c_str([s]) for s in lits(mm.group(1))] if mm else (arrays.get(ma.group(1)) if ma else None)
                if ma and r["choices"] is not None:
                    nn = ma.group(2).strip()
                    cnt = en.get(nn) if not nn.isdigit() else int(nn)
                    if nn == "QP_CUSTOM + 1":
                        cnt = len(r["choices"])
                    if cnt is not None:
                        r["choices"] = r["choices"][:cnt]
            if kind == "slider":
                r["min"], r["max"], r["step"] = num(a[4], en), num(a[5], en), num(a[6], en)
            d = re.search(r"\.d\(\s*((?:" + LIT + r"\s*)+|\w+)\s*\)", region)
            if d:
                r["hint"] = c_str(lits(d.group(1))) if d.group(1).startswith('"') else hints.get(d.group(1))
            kv = None
            for km in re.finditer(r"kVal\[\]\s*=\s*\{([^}]*)\}", body[:m.start()]):
                kv = [c_str([s]) for s in lits(km.group(1))]
            r["_kval"] = kv
            out.append(r)
        return out

    return {i: rows_of(fn) for i, fn in enumerate(pagefn)}, pagefn


def groups(cpp):
    body = re.search(r"static const MGroup kGroups\[\]\s*=\s*\{(.*?)\n\};", cpp, re.S).group(1)
    out = []
    for m in re.finditer(r'\{\s*"([^"]+)",\s*"(\w+)",\s*(\w+),\s*((?:"[^"]*"\s*)+)\}', body):
        rows = "".join(lits(m.group(4)))
        out.append(dict(name=m.group(1), key=m.group(2), main=m.group(3), tokens=rows.split(",")))
    return out


def defaults_from_play():
    try:
        t = read(os.path.join(ROOT, "tools", "play.ps1"))
    except OSError:
        return {}
    m = re.search(r"PS3_OVERLAY_DEFAULTS\s*=\s*\((.*?)\)\s*\n", t, re.S)
    if not m:
        return {}
    text = "".join(re.findall(r'"([^"]*)"', m.group(1).split("$(")[0]))   # not the optional texture pack part
    return dict(kv.split("=", 1) for kv in text.split(";") if "=" in kv and "$" not in kv)


def build():
    menu, cpp = read(os.path.join(VIDEO, "vk_overlay_menu.inc")), read(os.path.join(VIDEO, "vk_overlay.cpp"))
    allsrc = cpp + menu + read(os.path.join(VIDEO, "vk_overlay_aa.inc")) + read(os.path.join(VIDEO, "vk_overlay_shadow.inc"))
    arrays, en = c_arrays(allsrc), enums(allsrc)
    pages, pagefn = parse_rows(menu, cpp, arrays, en)
    grp = groups(cpp)
    play = defaults_from_play()
    problems = []

    def values_of(r, spec):
        k = spec[0]
        n = len(r.get("choices") or [])
        if k == "array":
            v = arrays.get(spec[1])
            if v is None:
                problems.append(f"row {r['id']}: no C array {spec[1]}"); return None
            return [str(x) for x in v[:n]] if n else [str(x) for x in v]
        if k == "kval":
            return r.get("_kval")
        if k == "list":
            return spec[1]
        if k == "index":
            return [str(i) for i in range(n)]
        return None

    named = {}   # (page, id) -> True when a group names it
    for g in grp:
        for t in g["tokens"]:
            if ":" in t and not t.startswith("#"):
                p, i = t.split(":", 1)
                if i != "*":
                    named[(int(p), i)] = True
    rows_by_id = {}
    for p, rs in pages.items():
        for r in rs:
            rows_by_id.setdefault((p, r["id"]), r)

    preset = {}
    pm = re.search(r"kPreset\[\]\s*=\s*\{(.*?)\n\};", menu, re.S)
    levels = arrays.get("kQualityVal", [])[:4]
    if pm:
        for m in re.finditer(r'\{\s*(\d+),\s*"(\w+)",\s*\{([^}]*)\}\s*\}', pm.group(1)):
            preset[(int(m.group(1)), m.group(2))] = [num(x, en) for x in m.group(3).split(",")]

    out_rows, out_pages = [], []
    for g in grp:
        sections = [dict(heading=None, rows=[])]
        for t in g["tokens"]:
            if t.startswith("#"):
                sections.append(dict(heading=t[1:], rows=[])); continue
            p, i = t.split(":", 1)
            p = int(p)
            if i == "*":
                for r in pages.get(p, []):
                    if (p, r["id"]) not in named and r["id"] not in sections[-1]["rows"]:   # (a row with two forms: once)
                        sections[-1]["rows"].append(r["id"])
                        out_rows.append((g, sections[-1]["heading"], p, r))
                if p in GAME_LIST_PAGES:
                    sections[-1]["rows"].append("(%s)" % GAME_LIST_PAGES[p])
                continue
            r = rows_by_id.get((p, i))
            if not r:
                problems.append(f"group {g['name']} names {p}:{i}, a row page {pagefn[p] if p < len(pagefn) else p} does not have"); continue
            sections[-1]["rows"].append(i)
            out_rows.append((g, sections[-1]["heading"], p, r))
        sections = [s for s in sections if s["rows"] or s["heading"]]
        game_only = g["main"] in ("TAB_CHEATS", "TAB_TROPHIES")
        out_pages.append(dict(name=g["name"], key=g["key"], game_only=game_only, sections=sections))

    for p in SETTING_PAGES:
        for r in pages.get(p, []):
            if (p, r["id"]) not in named:
                problems.append(f"row {pagefn[p]}/{r['id']} ({r.get('label')}) is in no page's list (kGroups)")

    table, first_page = [], {}
    for g, heading, p, r in out_rows:
        spec = INI.get(r["id"])
        if spec is None:
            problems.append(f"row {pagefn[p]}/{r['id']} ({r.get('label')}) has no entry in INI (tools/check_settings_parity.py)"); continue
        if r["id"] in first_page:   # shown on two pages (HD texture pack: Quality and Mods): the same setting
            table.append(dict(key=r["id"], page=g["name"], section=heading, also_on=first_page[r["id"]]))
            continue
        first_page[r["id"]] = g["name"]
        e = dict(key=r["id"], page=g["name"], section=heading, advanced=heading == "Advanced", label=r.get("label"),
                 kind=r["kind"], hint=r.get("hint"), ini=spec["ini"], game_only=bool(spec.get("game_only")) or g["main"] in ("TAB_CHEATS", "TAB_TROPHIES"),
                 preset=(p, r["id"]) in preset)
        if spec.get("note"):
            e["note"] = spec["note"]
        vs = spec["values"]
        if vs[0] == "dynamic":
            e["kind"] = "choice"; e["dynamic"] = vs[1]
        elif r["kind"] == "choice":
            labels = r.get("choices") or []
            if vs[0] == "multi":
                per = {k: values_of(r, s) for k, s in vs[1].items()}
                bad = [k for k, v in per.items() if v is None or len(v) != len(labels)]
                if bad:
                    problems.append(f"row {r['id']}: {len(labels)} choices but values of {bad} differ")
                e["choices"] = [dict(label=l, writes={k: per[k][i] for k in per if per[k] and i < len(per[k])}) for i, l in enumerate(labels)]
            else:
                v = values_of(r, vs)
                if v is None or len(v) != len(labels):
                    problems.append(f"row {r['id']}: {len(labels)} choices, {0 if v is None else len(v)} values")
                    v = (v or []) + [None] * len(labels)
                e["choices"] = [dict(label=l, writes={spec["ini"]: v[i]} if spec["ini"] else {}) for i, l in enumerate(labels)]   # not saved: writes nothing
        elif r["kind"] == "toggle" and vs[0] == "toggle":
            e["on"], e["off"] = {spec["ini"]: vs[1]} if spec["ini"] else vs[1], {spec["ini"]: vs[2]} if spec["ini"] else vs[2]
        elif r["kind"] == "slider":
            e.update(min=r.get("min"), max=r.get("max"), step=r.get("step"), scale=vs[1], format=vs[2])
        elif r["kind"] == "action" and vs[0] == "action" and vs[1]:
            e["writes"] = vs[1]
        d = spec["default"]
        if isinstance(spec["ini"], str) and spec["ini"] in play:
            d = play[spec["ini"]]
            if e.get("format") == "%.2f":
                d = "%.2f" % float(d)
            if e.get("choices"):   # the launcher's "1.5" is the choice that writes "1.5"
                for c in e["choices"]:
                    w = c["writes"].get(spec["ini"])
                    if w is not None and _same(w, d):
                        d = w
        e["default"] = d
        table.append(e)

    pre = None
    if preset:
        pre = dict(ini="PS3_QUALITY_PRESET", levels=levels, custom="custom",
                   rule="Shows the level saved while every [P] row has that level's value; Custom once one differs or the player "
                        "changes one of them by hand (that saves custom). Nothing saved: the level the rows match, else Custom.",
                   rows={})
        byid = {e["key"]: e for e in table if "also_on" not in e}
        for (p, i), vals in preset.items():
            e = byid.get(i)
            if not e:
                problems.append(f"kPreset names {p}:{i}, not in the table"); continue
            per = {}
            for li, lv in enumerate(levels):
                v = vals[li]
                if e["kind"] == "slider":
                    per[lv] = {e["ini"]: e["format"] % (v * e["scale"])}
                elif e.get("choices") and 0 <= int(v) < len(e["choices"]):
                    per[lv] = dict(e["choices"][int(v)]["writes"], label=e["choices"][int(v)]["label"])
                else:
                    problems.append(f"kPreset {i}: level {lv} value {v} out of range")
            pre["rows"][i] = per
    return dict(generated_by="tools/check_settings_parity.py", source="engine/libs/video/vk_overlay_menu.inc + vk_overlay.cpp (kGroups)",
                defaults_note="default = what the row shows with no line in settings.ini when started by tools/play.ps1 "
                              "(its PS3_OVERLAY_DEFAULTS win over the engine's own); null = nothing written",
                pages=out_pages, rows=table, preset=pre), problems


def _same(a, b):
    try:
        return abs(float(a) - float(b)) < 1e-6
    except ValueError:
        return a == b


def _writes(w):
    """A choice's writes without a key named None / "null" (a JSON round trip of a None key)."""
    return {k: v for k, v in (w or {}).items() if k not in (None, "null")}


def _rel(p):
    """p for printing: relative to the repository when it can be (not across drives)."""
    try:
        return os.path.relpath(p, ROOT)
    except ValueError:
        return p


def compare(menu, launcher):
    diffs = []
    lrows = {}
    for r in launcher.get("rows", []):   # a row shown on two pages: its first entry (the other has also_on)
        if "also_on" not in r:
            lrows.setdefault(r.get("key"), r)
    for r in menu["rows"]:
        if "also_on" in r or r["kind"] == "info":
            continue
        l = lrows.get(r["key"])
        if l is None:
            if not r["game_only"]:
                diffs.append(f"{r['key']}: not in the launcher's table")
            continue
        for f in ("ini", "page", "default", "kind"):
            if f in l and l[f] != r.get(f):
                diffs.append(f"{r['key']}: {f} {l[f]!r} (launcher) vs {r.get(f)!r} (F2)")
        if r.get("choices") is not None:
            lw = [_writes(c.get("writes")) for c in l.get("choices", [])]
            mw = [_writes(c["writes"]) for c in r["choices"]]
            if lw != mw:
                diffs.append(f"{r['key']}: choices write {lw} (launcher) vs {mw} (F2)")
        for f in ("on", "off", "min", "max", "step", "scale", "format"):
            if f in r and f in l and l[f] != r[f]:
                diffs.append(f"{r['key']}: {f} {l[f]!r} vs {r[f]!r}")
    known = {r["key"] for r in menu["rows"]}
    for k in lrows:
        if k not in known:
            diffs.append(f"{k}: in the launcher's table, not in the F2 menu")
    return diffs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=OUT)
    ap.add_argument("--launcher", default=LAUNCHER)
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()
    table, problems = build()
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        json.dump(table, f, indent=1, ensure_ascii=False)
        f.write("\n")
    n = len(table["rows"])
    print(f"F2 menu: {len(table['pages'])} pages, {n} rows -> {_rel(a.out)}")
    if not a.quiet:
        for p in table["pages"]:
            print("  %-22s %s" % (p["name"] + (" (game only)" if p["game_only"] else ""),
                                  " | ".join((s["heading"] + ": " if s["heading"] else "") + ", ".join(s["rows"]) for s in p["sections"])))
    for p in problems:
        print("  PROBLEM:", p)
    rc = 1 if problems else 0
    if os.path.exists(a.launcher):
        with open(a.launcher, encoding="utf-8") as f:
            diffs = compare(table, json.load(f))
        print(f"launcher table {_rel(a.launcher)}: {'same settings' if not diffs else str(len(diffs)) + ' difference(s)'}")
        for d in diffs:
            print("  DIFF:", d)
        rc = rc or (1 if diffs else 0)
    else:
        print(f"no launcher table yet ({_rel(a.launcher)}): nothing to compare")
    sys.exit(rc)


if __name__ == "__main__":
    main()
