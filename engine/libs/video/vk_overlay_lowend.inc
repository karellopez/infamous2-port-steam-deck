/* ---- (lowend) small graphics cards: the automatic choice and the presets ----
 * Included by vk_overlay.cpp after its page helpers (section, hint, extra_set,
 * apply_setting). The settings are kLowEnd's (top of vk_overlay.cpp).
 *
 * Automatic (vk_overlay_lowend_auto, from the Vulkan backend once it knows the
 * GPU, before anything reads these settings): a card with at most
 * LOWEND_VRAM_MB of its own memory (the 4 GB class: GTX 1650, RTX 3050 laptop,
 * RX 6500) or integrated graphics starts with the low-end values -- only for
 * the settings the player has not chosen (no variable set when the game
 * started, no line in the settings file; the launcher's PS3_OVERLAY_DEFAULTS
 * are not a choice). Nothing is written to the file. Windowed runs only (a
 * headless run is a test). PS3RECOMP_LOWEND=0: never, =1: as if the card were
 * small (tests). What the set saves was measured on an RTX 2070 Super (the
 * kLowEnd comment): ~20% of the GPU frame and ~0.25 GB; a 4 GB card itself
 * was not available.
 * [lod] Integrated graphics only (not a small card, not PS3RECOMP_LOWEND=1
 * alone): Detail distance starts at Low too, by the same rule (the player's
 * own choice, a variable or a line in the file, is kept). It is not part of
 * the presets' buttons.
 *
 * lowend_preset sets all of them at once, as the player's choice (live where
 * the module takes it, saved): the timed script's preset=low|standard. */

#define LOWEND_VRAM_MB 4608u                  /* 4.5 GB: a 4 GB card reports 4096 (some 3840..4095) */

static int s_le_auto = -1;                    /* -1 not decided, 0 standard, 1 low-end */
static unsigned s_le_mb;
static int s_le_integrated, s_le_changed;

static const char* le_std(int i) { return s_le_def[i][0] ? s_le_def[i] : kLowEnd[i].std_; }
/* the value in effect: the variable, else what the module uses without it */
static const char* le_now(int i)
{
    const char* e = getenv(kLowEnd[i].var);
    return (e && *e) ? e : kLowEnd[i].unset;
}
static bool le_same(int i, const char* a, const char* b)   /* "" = unset */
{
    return !strcmp(*a ? a : kLowEnd[i].unset, *b ? b : kLowEnd[i].unset);
}
static bool le_players(int i)
{
    if (overlay_off()) return getenv(kLowEnd[i].var) != NULL;   /* no preload: the environment is all there is */
    return s_le_src[i] == LE_ENV || s_le_src[i] == LE_FILE;
}
/* A [light] value straight into its module too: seeded before this ran, it
 * would not read the environment again. */
static void le_lightfx_store(const char* var, const char* v)
{
    for (int id = 0; id < PS3_LFX_COUNT; id++)
        if (!strcmp(var, ps3_lightfx_name(id))) { ps3_lightfx_seed(); ps3_lightfx_store(id, ps3_lightfx_parse(id, v)); }
}

extern "C" int vk_overlay_lowend_auto(unsigned vram_mb, int integrated, const char* gpu)
{
    const char* f = getenv("PS3RECOMP_LOWEND");
    int low;
    if (f && f[0] == '0' && !f[1]) low = 0;
    else if (f && f[0] == '1' && !f[1]) low = 1;
    else low = integrated || (vram_mb && vram_mb <= LOWEND_VRAM_MB);
    s_le_mb = vram_mb; s_le_integrated = integrated; s_le_auto = low;
    rsx_hdtex_set_vram(vram_mb, integrated);   /* (hdtex) the pack's size limit for this card */
    if (s_deck_auto) {   /* (bx1) the Steam Deck preset took these at start (vk_overlay.cpp kDeck, preload) */
        s_le_auto = 0;
        fprintf(stderr, "[lowend] %s, %u MB of video memory%s: the Steam Deck preset is in effect ([deck] line), no low-end change\n",
                gpu ? gpu : "GPU", vram_mb, integrated ? " (integrated)" : "");
        return 0;
    }
    if (!low) {
        fprintf(stderr, "[lowend] %s, %u MB of video memory: the standard settings%s\n", gpu ? gpu : "GPU", vram_mb,
                f && f[0] == '0' && !f[1] ? " (PS3RECOMP_LOWEND=0)" : "");
        return 0;
    }
    char list[640];
    int k = 0, n = 0;
    list[0] = 0;
    for (int i = 0; i < LOWEND_N; i++) {
        const char* var = kLowEnd[i].var;
        const char* lo = kLowEnd[i].low;
        if (le_players(i)) {
            if (k < (int)sizeof list - 80) k += snprintf(list + k, sizeof list - (size_t)k, " %s=%s (yours, kept)", var, le_now(i));
            continue;
        }
        char was[24];
        snprintf(was, sizeof was, "%s", le_now(i));
        if (le_same(i, was, lo)) continue;
        ps3_setting_apply(var, lo);
        le_lightfx_store(var, lo);
        if (!strcmp(var, "PS3RECOMP_RENDER_SCALE")) vk_postfx_set_render_scale((float)atof(lo));
        const int v = var_index(var);        /* the value in effect at start: no "restart needed" mark */
        if (v >= 0) snprintf(s_start[v], sizeof s_start[v], "%s", lo);
        if (k < (int)sizeof list - 80) k += snprintf(list + k, sizeof list - (size_t)k, " %s=%s (was %s)", var, lo, was);
        n++;
    }
    /* (mg64) not on a Steam Deck: there the detail distance stays the game's unless the player picks one (a picture cut) */
    if (integrated && deck_is_deck() && !(overlay_off() ? getenv(kVar[V_DETAIL]) != NULL : (s_env_set[V_DETAIL] || s_saved[V_DETAIL][0] != 0))) {
        if (k < (int)sizeof list - 80) k += snprintf(list + k, sizeof list - (size_t)k, " %s left to the game (Steam Deck)", kVar[V_DETAIL]);
    } else
    if (integrated) {                        /* [lod] fewer detailed models: the draws an integrated GPU has no time for */
        const int v = V_DETAIL;
        const bool players = overlay_off() ? getenv(kVar[v]) != NULL : (s_env_set[v] || s_saved[v][0] != 0);
        const char* now = getenv(kVar[v]);
        if (players) {
            if (k < (int)sizeof list - 80) k += snprintf(list + k, sizeof list - (size_t)k, " %s=%s (yours, kept)", kVar[v], now ? now : "");
        } else if (!(now && !strcmp(now, "low"))) {
            ps3_setting_apply(kVar[v], "low");
            snprintf(s_start[v], sizeof s_start[v], "low");
            if (k < (int)sizeof list - 80) k += snprintf(list + k, sizeof list - (size_t)k, " %s=low (was %s)", kVar[v], now && *now ? now : "normal");
            n++;
        }
    }
    s_le_changed = n;
    fprintf(stderr, "[lowend] %s, %u MB of video memory%s%s: low-end defaults for %d setting(s):%s\n",
            gpu ? gpu : "GPU", vram_mb, integrated ? " (integrated)" : "",
            f && f[0] == '1' && !f[1] ? " (PS3RECOMP_LOWEND=1)" : "", n, list[0] ? list : " none");
    return n;
}

extern "C" int vk_overlay_lowend_state(void) { return s_le_auto; }   /* (specs) the [specs] line */

/* At attach: say so once. */
static void lowend_attach(void)
{
    if (s_le_auto != 1 || s_le_changed <= 0) return;
    /* what it means for the picture, and where to change it (GitHub #73: "the game uses 1920x1080", the
     * resolution row not found) */
    char b[200], what[40];
    if (vk_postfx_render_scale() <= 1.01f) snprintf(what, sizeof what, "lighter settings, 720p picture");
    else snprintf(what, sizeof what, "lighter settings");
    if (s_le_integrated) snprintf(b, sizeof b, "Integrated graphics: %s (F2 > Quality to change)", what);
    else snprintf(b, sizeof b, "%.1f GB graphics card: %s (F2 > Quality to change)", (double)s_le_mb / 1024.0, what);
    notice_for(b, 10.0);
}

/* The old Low-end PC / Standard buttons' sets (the timed script's preset=low|standard); the menu's
 * Quality preset row (vk_overlay_menu.inc [preset]) took the buttons' place. */
static void lowend_preset(bool low)
{
    for (int i = 0; i < LOWEND_N; i++) {
        const char* var = kLowEnd[i].var;
        const char* v = low ? kLowEnd[i].low : le_std(i);
        const int k = var_index(var);
        if (k >= 0) apply_setting(k, v);     /* the internal resolution: saved, used at the next start */
        else { ps3_setting_apply(var, v); extra_set(var, v); }
    }
    s_ui_stale = true;
    const char* rs = getenv("PS3RECOMP_RENDER_SCALE");
    const bool restart = fabs((rs ? atof(rs) : 1.0) - (double)vk_postfx_render_scale()) > 0.01;
    char b[160];
    snprintf(b, sizeof b, "%s settings on%s", low ? "Low-end PC" : "Standard",
             restart ? " (the internal resolution changes at the next start)" : "");
    notice_for(b, 5.0);
}

/* ---- (bx1) the Steam Deck preset (kDeck, vk_overlay.cpp) -------------------
 * On a Steam Deck (deck_pill) the Quality preset row lists "Steam Deck" and
 * "Steam Deck Quality" ((ui1); the bx1 pill went in the v0.6.4 merge): each
 * sets every kDeck setting (and kDeckUp's) as the player's choice, saved (the
 * picture's shape at the next start, as the menu's own rows). */
static bool deck_pill(void) { return deck_preset_on() && deck_is_deck(); }
/* (ui1) the Quality preset row's two Steam Deck choices: "Steam Deck" = kDeck + no upscaler; "Steam Deck Quality" =
 * kDeck with these in place of / beside its values (NULL = left as it is). Picked by measurement (NOTES.md, ui1; Steam
 * Deck OLED, GPU auto, vs Steam Deck): Internal 720p + Native (100%) + FSR 2.2 street -7.1 % / plaza -7.0 %; Internal
 * 1080p + Quality 67 % + FSR 2.2 -11.7 % / -10.9 %; 1080p + Ultra Quality 77 % -19.5 % / -20.2 %; standing at spot 2 the
 * first two equally sharper than Steam Deck. */
static const struct { const char* var; const char* deck; const char* deckq; } kDeckUp[] = {
    { "PS3RECOMP_RENDER_SCALE", NULL,  "1"      },   /* Internal 720p (1152x720 at 16:10), as Steam Deck */
    { "PS3RECOMP_UPSCALE_MODE", "off", "native" },   /* drawn at 100 % of it; FSR 2.2 anti-aliases and fits it to the screen */
    { "PS3RECOMP_UPSCALER",     NULL,  "fsr3"   },   /* the temporal FSR (FSR 2.2 on Linux) */
};
static int deck_up_pct(const char* v)   /* PS3RECOMP_UPSCALE_MODE as vk_postfx.c reads it */
{
    if (!v || !*v || !strcmp(v, "off") || !strcmp(v, "0")) return 0;
    if (!strcmp(v, "ultra")) return 77;
    if (!strcmp(v, "quality")) return 67;
    if (!strcmp(v, "balanced")) return 59;
    if (!strcmp(v, "performance")) return 50;
    if (!strcmp(v, "native") || !strcmp(v, "dlaa")) return 100;
    const double d = atof(v);
    return d > 0.0 && d <= 1.0 ? (int)(d * 100.0 + 0.5) : (int)(d + 0.5);
}
static int deck_up_tech(const char* v)   /* PS3RECOMP_UPSCALER: 0 FSR 1, 1 FSR 2.2, 2 DLSS, 3 Auto, 5 AMD FSR 3.1, 6 AMD's newest */
{
    if (!v || !*v || !strcmp(v, "auto") || !strcmp(v, "0")) return 3;
    if (!strcmp(v, "fsr1") || !strcmp(v, "fsr") || !strcmp(v, "1")) return 0;
    if (!strcmp(v, "fsr22") || !strcmp(v, "fsr2.2")) return 1;                 /* (fx2) FSR 2.2 by name */
    if (!strcmp(v, "fsr31") || !strcmp(v, "fsr3.1")) return 5;                 /* (fx2) AMD FSR 3.1 */
    if (!strcmp(v, "fsr4")) return 6;                                          /* (fx2) AMD's newest */
    if (!strcmp(v, "fsr3") || !strcmp(v, "fsr2") || !strcmp(v, "2")) {        /* the old value: what it runs here (vk_postfx.c) */
#ifdef _WIN32
        return 6;
#else
        const char* lx = getenv("PS3RECOMP_FFX_LINUX");
        return lx && *lx == '1' ? 5 : 1;                                       /* FSR 2.2, as Steam Deck Quality always had */
#endif
    }
    return 2;
}
static bool deck_same(const char* var, const char* a, const char* b)
{
    if (!strcmp(var, "PS3RECOMP_RENDER_SCALE")) return fabs(atof(a) - atof(b)) < 0.01;
    if (!strcmp(var, "PS3RECOMP_UPSCALE_MODE")) return deck_up_pct(a) == deck_up_pct(b);   /* (ui1) */
    if (!strcmp(var, "PS3RECOMP_UPSCALER")) return deck_up_tech(a) == deck_up_tech(b);
    return !strcmp(a, b);
}
static const char* deck_value(int d, bool q)   /* kDeck[d]'s value in the choice q (Steam Deck Quality) */
{
    for (const auto& u : kDeckUp) if (!strcmp(u.var, kDeck[d].var) && (q ? u.deckq : u.deck)) return q ? u.deckq : u.deck;
    return kDeck[d].deck;
}
static bool deck_state_q(bool q)   /* every setting of the choice has its value now */
{
    for (int d = 0; d < DECK_N; d++) {
        const char* e = getenv(kDeck[d].var);
        const int le = le_index(kDeck[d].var);
        const char* now = (e && *e) ? e : (le >= 0 ? kLowEnd[le].unset : "");
        if (!deck_same(kDeck[d].var, now, deck_value(d, q))) return false;
    }
    for (const auto& u : kDeckUp) {
        const char* want = q ? u.deckq : u.deck;
        if (!want || var_index(u.var) < 0 && le_index(u.var) >= 0) continue;
        bool in_deck = false;
        for (int d = 0; d < DECK_N; d++) in_deck = in_deck || !strcmp(kDeck[d].var, u.var);
        if (in_deck) continue;                 /* checked above */
        const char* e = getenv(u.var);
        if (!deck_same(u.var, e ? e : "", want)) return false;
    }
    return true;
}
static void deck_set_one(const char* var, const char* v)
{
    const int k = var_index(var);
    if (k >= 0) apply_setting(k, v);     /* the shape and the internal resolution: saved, used at the next start */
    else { ps3_setting_apply(var, v); extra_set(var, v); }
}
static void deck_preset_q(bool q)
{
    for (int d = 0; d < DECK_N; d++) deck_set_one(kDeck[d].var, deck_value(d, q));
    for (const auto& u : kDeckUp) {
        const char* v = q ? u.deckq : u.deck;
        bool in_deck = false;
        for (int d = 0; d < DECK_N; d++) in_deck = in_deck || !strcmp(kDeck[d].var, u.var);
        if (v && !in_deck) deck_set_one(u.var, v);
    }
    s_ui_stale = true;
    /* (ui1) the internal resolution waits for the next start only where it cannot change live */
    double want_rs = 1.0;
    for (int d = 0; d < DECK_N; d++) if (!strcmp(kDeck[d].var, "PS3RECOMP_RENDER_SCALE")) want_rs = atof(deck_value(d, q));
    const bool rs = !ps3_setting_applier(kVar[V_RENDER_SCALE]) && fabs(want_rs - (double)vk_postfx_render_scale_wanted()) > 0.01;
    const bool asp = fabs((double)vk_postfx_aspect_k() - 0.9) > 0.01;    /* 16:10 = 0.9 of 16:9's width */
    char b[200];
    snprintf(b, sizeof b, "%s settings on%s", q ? "Steam Deck Quality" : "Steam Deck", rs || asp ? (rs && asp ? " (the internal resolution and the picture's shape change at the next start)"
                                                                     : rs ? " (the internal resolution changes at the next start)"
                                                                          : " (the picture's shape changes at the next start)") : "");
    notice_for(b, 5.0);
}
/* At attach: say so once (as the low-end choice does) */
static void deck_attach(void)
{
    if (!s_deck_auto || s_deck_changed <= 0) return;
    notice_for("Steam Deck: the Steam Deck settings (F2 > Graphics to change)", 10.0);
}

extern "C" int rsx_vk_vram_now(unsigned* use_mb, unsigned* budget_mb, unsigned* card_mb);
