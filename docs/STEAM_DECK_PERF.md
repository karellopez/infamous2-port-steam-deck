# Steam Deck performance work (branch `deck-perf`)

Status and lab notes of the Steam Deck optimisation work: what limits the frame rate, how it is measured,
what was changed, what was tried and rejected, and what is next. The raw chronological log is
`work/bench/NOTES.md` (local, not in git); this file is the curated summary and is kept up to date.
Since 2026-11-19 the work continues on the local branch `deck-v063` = deck-perf + upstream v0.6.3 (section 7: the merge,
what each upstream addition costs, the A/B against the installed hd3; build mg3r = the hd4 candidate).
2026-11-20, roadmap step 6 (agent hd5): today's three pieces combined, defaults decided (play.sh PRIO 1 + R8 3, the store
lift on Linux builds), PGO retrain mg5r; build work/port/hd5c = the hd5 candidate (section 6 "Step 6 result", section 4).
2026-11-22, the upstream PR's video (agent cmp; NOTES.md "PR comparison: upstream v0.6.3 vs deck-perf PGO"): one
real-clock street take per build, recorded (Deck preset, 1280x800 window, 60 fps cap, HUD on, GPU 1100; upstream with its
own launcher env = 2 job threads): route 2-44 s **upstream v0.6.3 29.3 fps vs wide4 (= installed hd7) 47.8 fps
(+63 %)**, p99 44.3 vs 31.1 ms, > 50 ms 6 / 0 a minute, worst 55 / 48 ms; the 15 s of the video (route 2-17 s) 28.0 vs
46.0 (+64.5 %). Single takes: an example, not a statistic. Media: work/pr/compare-v063/ (fork: release v0.6.3-deck4,
branch pr-media). **Caveat found then: the Deck is docked to a 3840x2160 monitor, so the Deck-preset FULLSCREEN benches
(i2-*, inst*, wide-*) ran with a 4K swapchain, not 1280x800**; both sides of every A/B alike, so their percentages
stand. The takes above used `PS3RECOMP_VK_FULLSCREEN=0 PS3RECOMP_VK_WINDOW_SIZE=1280x800`.
2026-11-20, roadmap step 8 (agent sz2): the three big options sized with bench-only measurement modes (section 6 "Step 8
result"): the existing Vulkan recording worker on CPU 7 is +2.1 % on the street today; Edge's math off the CPU is worth
more than thought (contention with the main thread); ThinLTO and the other compiler-level call fixes give nothing.

Hardware: Steam Deck OLED (Galileo, 90 Hz panel), Zen 2 4 cores / 8 threads, 15 W APU limit shared by CPU
and GPU. The player's GPU clock is set manually (1400 MHz at the time of writing); benchmarks run at 1200 MHz
and put the player's clock back afterwards.

## 1. Where the frame goes (umbrella plaza, spot-2 save, player's settings)

Measured with the deterministic benchmark (section 3) on the merged build mgPr (1f22354 + mg1r PGO), 48.9 fps
(ab4), 2026-11-18 (agent rsx1; raw data in work/bench/NOTES.md):

| Part | Busy | Time per frame | Notes |
|---|---|---|---|
| Graphics thread (`ps3-rsx`: GCM FIFO -> Vulkan) | ~95% of a CPU | 19.5 ms | the limit; 2.56 us per draw at ~7,600 draws |
| Main PPU thread (process thread; runs jobs in its waits) | ~91% of a CPU | 18.7 ms | next limit (95% once the RSX thread is faster) |
| Job pool (`ps3-spuj0..3`, 4 threads) + SPU threads | ~350% of a CPU | 71.1 ms | pool 75-84% busy: not limiting |
| GPU (1200 MHz) | 66-79% | 15.1 ms | not limiting (17.4 ms with the player's 17:42 settings: aniso 16, soft shadows 2) |
| APU power | 14.6 W | | at the 15 W cap |

Job time per frame (runner stats, 70.5 ms): 223 Edge 15.6, 218 animation 14.2, 204 render lists 11.6 (504 jobs x
23 us), 220 BSP 8.5, 213 5.0, 216 3.3, 210 2.9, 201 2.6, the rest < 1.4 each.

Graphics thread (perf, 19,703 samples on `ps3-rsx`): engine 74.3%, RADV 17.3%, libc 8.1%. Per draw: FIFO walk +
method dispatch ~0.49 us (rsx_dispatch.c 13.6%, cellGcmSys.c 5.7%), draw engine ~0.97 us (sink_end_body 24.3% with
dc_fetch / index-cache probe / textures / delta engine inlined, vertex fetch 4.75%, delta 5.6%), our Vulkan backend
~0.39 us (vk_eng_draw_ex_body + set memo 10.9%), RADV ~0.44 us (draw-time state flush 2.0% + vkCmdDrawIndexed 1.5% +
vkUpdateDescriptorSets 1.8% (~780 new sets a frame) + vkCmdBindPipeline 0.9% + small helpers), libc ~0.21 us (memcpy
5.2%: VS constant rows into the uniform arena 1.5%, staged vertices / indices 1.4%; memcmp 2.3%: delta and set keys).
Hottest single line: the index-cache probe's key compare (2.0%, a miss: the successor prefetch is right for only 57%
of probes, because several passes draw the same index lists). Vulkan calls per frame: one vkCmdBindDescriptorSets
per draw (two dynamic offsets), ~700 vertex / 150 index buffer binds, ~415 pipeline binds, ~770 descriptor sets made.

Found with this breakdown: under the player's 16:10 picture (PS3_ASPECT_HUD_AFTER set by the port) the short tail
for repeated draws (rsx_draw_fast.inc, ~78% of draws at 16:9) was off for every draw; mgPr and every det bench so far
ran the long tail. Fixed behind `PS3RECOMP_ENG_FASTDRAW_HUD` (section 4 / 6).

(Old build 6b300ea, ~42 fps: graphics thread 21.4 ms, SPU threads ~96 ms, main ~19 ms, GPU 15.3 ms; both the
graphics thread and the SPU side were at the limit then.)

### GPU on the street (2026-11-19, agent gpu2; NOTES.md "GPU cost on the street")

hd2 with the player's 17:42 settings snapshot, GPU 1200 MHz, `PS3_TB_FRAMESTEP_IDLE_US=2000`, measured with the
measurement build gpu2m (`PS3RECOMP_VK_GPU_PROF=2`: every timestamp interval labelled with the pass it belongs to -- an
engine pass by its targets and their guest addresses, a backend pass by its kind -- with its draws; patch
work/bench/gpu2-prof.patch, summed by work/bench/gpu2pass.py) over guest 4-20 s of the street walk (the stretch every run
shares): **17.3 ms of GPU per frame**.

| Pass (what it is) | GPU ms per frame | Share | Notes |
|---|---|---|---|
| Light pass (backend: the game's SPU light job, done on the GPU over the whole screen) | 5.05 | 29 % | every light of the frame (83-129 on the street) for every pixel; **~0.75 ms with the light tiles (section 2)** |
| G-buffer: 3-target passes at 0x00AB8000 (~1,960 draws, 2.24 ms), 4-target decal passes (~455 draws, 0.46), rest | 2.93 | 17 % | |
| Sun shadow maps 2048x2048 (Shadow quality High; 3 cascades, ~4,500 depth-only draws) 1.40 + their R32F copies for the shadow receivers (3 x 0.23) + gaps | 2.15 | 12 % | the copies exist because the zeta is a 1280-wide buffer and the shadow texture its 1024x1024 corner |
| Forward / composite into 0x011C0000 (~800 draws, 6.8 passes) | 1.77 | 10 % | |
| Post buffers 0x003B0000 / 0x00734000 (~50 draws each) | 1.35 | 8 % | the game's post chain (depth of field / edge blur / glow composite) |
| SSAO "Full, high" (full-res depth 0.08, 24-sample AO 0.86, blur h 0.14, blur v 0.14) | 1.22 | 7 % | |
| FXAA + CAS sharpening at present 0.54, window blit 0.07, present gap 0.08 | 0.69 | 4 % | |
| Depth-as-RGBA8 decodes (4.9 a frame) + an R32F depth copy | 0.56 | 3 % | |
| Small passes: half-res depth export 0.23, 0x00B9E000 0.17, 0x00E3C000 0.17, a 1280x180 pass 0.15, water reflection 256x256 0.24, glow / blur chain 320x180 .. 20x11 0.37, gaps | ~1.4 | 8 % | |

Barriers: ~100 full + ~115 image barriers a frame; leaving the redundant image ones out (`PS3_RSX_BARBATCH=1`) saves no GPU
time (section 5). The street's draws per frame (PS3RECOMP_ENG_PASSSTATS): ~7,800, of which ~4,700 depth-only into the sun
shadow zeta 0x0F2F0000 (cascade runs ~4 / 195 / 950 / 3,510), G-buffer 1,340-1,550 + 200-270 (4 targets), forward ~1,050.

### RSX thread on the street (2026-11-20, agent r2; NOTES.md "R2 graphics thread")

hd4's module + HEAD's engine, `PS3_NATIVE_JOBS_PRIO=1`, quick street (steered), guest 4-20 s: ~7,100-8,150 draws a frame,
the RSX thread 18.9-19.3 ms of CPU a frame (86-89 % busy). perf on `ps3-rsx` alone (17,627 samples, inlining resolved by
llvm-symbolizer) and the engine's own counters (`PS3RECOMP_LIMITS=1`, `PS3RECOMP_ENG_DELTA_STATS=2`,
`PS3RECOMP_VK_MERGE_STATS=1`, `PS3RECOMP_VK_CALLSTATS`):

| Part | Share of the thread | ms a frame | Biggest items |
|---|---|---|---|
| Vertex / index work (pair memo, index / vertex caches, fetch) | 20.6 % | 3.9 | vertex fetch 5.7 % (~810 fetches a frame), index-cache probe 2.9 % (its key compare: the hottest line, 1.95 %), pair memo 2.2 %, vertex-cache probe 1.4 %, index decode 1.3 %, remap 1.1 % |
| FIFO walk + method dispatch | 19.5 % | 3.7 | gcm_rsx_process_fifo 5.7 %, rsx_dispatch_burst 5.1 %, constant uploads 1.8 %, dirty bits 1.8 % |
| RADV (the driver) | 17.9 % | 3.4 | vkUpdateDescriptorSets 1.75 % (~610 a frame), the draw-time flush 1.7 %, vkCmdDrawIndexed 1.6 %, vkCmdBindPipeline 1.2 % (~370 a frame) |
| Our Vulkan backend | 9.2 % | 1.7 | descriptor sets 1.9 %, the body 1.65 %, constant windows 1.2 % |
| libc (memcpy 5.7 %, memcmp 2.0 %) | 8.8 % | 1.7 | constant rows and staged vertices into the arenas |
| Delta engine (dirty tracking, dl_scan) | 4.6 % | 0.9 | |
| Textures / programs / pipeline lookup | 9.3 % | 1.8 | texture slots 1.7 %, FP hash / reads / analysis 2.5 %, pipeline 1.6 % |
| Rest (sink_end_body itself, write tracking, short tail) | 5.4 % | 1.0 | |

By draw path (stage marks, ms a frame at 8,088 draws): all state reused 57 % of draws x 1.26 us = 5.8 ms; textures
changed 17 % x 3.88 us = 5.2 ms (a third of them make a new descriptor set); programs changed 2.7 % x 13.9 us = 3.0 ms
(program lookup / layout 3.4 us, vertices 2.7, backend 4.4 of it); all state + vertices reused 22 % x 0.67 us = 1.2 ms;
whole way 0.6 % x 28 us = 1.4 ms. The Vulkan calls inside the backend's draws: 2.3-2.5 ms a frame (one
vkCmdBindDescriptorSets with two new dynamic offsets + one vkCmdDrawIndexed per draw). No item above ~6 %: the cost is
the per-draw interpreter, spread. What fewer Vulkan draws can save, measured: neighbours with identical state and
constants (26-32 % of draws) as one multi-draw saves ~0.15 ms; ALL neighbours with one pipeline and set (76 % of draws,
the "+constants by draw index" form, which needs a shader change) at most ~0.7 ms (measured with a wrong-picture sizing
mode, section 6). Slack: with the priority on, standing in the street, +1 ms of RSX work costs +0.14 ms of frame (SE
0.30), +1.7 ms costs +0.86 ms (SE 0.24): ~1 ms of slack.

### Texture- and program-changed draws, step by step (2026-11-20, agent r8; NOTES.md "R8 texture/program draws")

Quick street, PRIO 1, stage marks (DELTA_STATS=2, ~16 ns a mark included) of three stats runs + r2's perf by line;
us a draw of the path (all-state draws for comparison):

| Stage | Textures changed (15-19 % of draws) | Programs changed (2.6-3.8 %) | All state (57-62 %) | What it is |
|---|---|---|---|---|
| begin (dl_scan) | 0.30-0.36 | 0.52-0.62 | 0.18-0.20 | the dirty texture / program blocks compared with the snapshot |
| program lookup + layout | -- | 2.8-3.5 | -- | FP memo (8 entries by address) misses ~255 a frame (programs uploaded again with other inline constants); content memo hits ~60, the other ~190 ran the whole analysis: structural hash byte by byte 0.85 % of the thread, four unit walks 1.1 %, size walk 0.4 % |
| vertices | 1.12-1.35 | 2.3-2.5 | 0.45 | a new mesh: vertex / index registers unchanged in only 1 % of texture-changed draws; pair memo 44-49 %, probe 36-38 %, fetch 13-21 % |
| texture units | 0.5-0.93 | 1.0-2.0 | 0 | 2.0 memo + 0.8 probe binds a draw; the probe = a texture's first bind in the frame (index + entry cache misses, 1.0 % of the thread), the 16-unit decode 0.8 % |
| pipeline lookup | 0.25 | 0.7 (5.9 while pipelines are made) | 0 | same pipeline 99 % (key memo), the texture-derived masks recomputed for 16 units |
| backend draw | 1.3-1.5 (set 0.65-0.8: 32 % NEW at ~0.75 us) | 3.9-4.4 (set 1.5-1.75: 67-72 % new; records 1.7-1.8) | 0.42 | new descriptor sets: vkAllocateDescriptorSets + vkUpdateDescriptorSets of 34 descriptors |

The two exact cuts with a size: the descriptor sets made again every frame (~520-600 a frame, R5) and the fragment
programs' whole analysis on every re-upload (~190 a frame); both built as `PS3RECOMP_ENG_R8` (section 4).

## 2. Results so far (det bench, player settings, plaza)

| Build | fps | Graphics thread | SPU work |
|---|---|---|---|
| Baseline (installed 4cabf54 + measurement only) | ~40.7-41 | 22.1 ms | 99.1 ms |
| Dev 6b300ea | 41.8 | 21.4 ms | 96.1 ms |
| Dev 6b300ea + Far shadow detail: Reduced | 42.7 | 18.6 ms | 93.8 ms |
| j6 (b653037) vs t13d (job 204 types 1/3), 8 clean runs each | 41.70 -> 41.93 | 21.04 -> 21.34 ms (noise?) | 97.38 -> 96.26 ms |
| Upstream v0.6.2 (f746fc6 + measurement, no PGO), `ab62` 4 rounds | **30.10** | 32.2 ms | 60.6 ms |
| ... same batch: t13g (= 89ca87a) / fs3 (installed + measurement) | 41.83 / 41.02 | 21.0 / 21.9 ms | 96.0 / 98.2 ms |
| Merge deck-merge (deck-perf + v0.6.2, no PGO), `ab3` 4 rounds | **42.12** | 22.7 ms | 77.2 ms |
| ... same batch: dpNP (deck-perf, no PGO) / t13g | 38.33 / 42.13 | 23.3 / 21.0 ms | 103.9 / 95.8 ms |
| **Merged + new PGO (mgPr, 1f22354)**, `ab4` 8 rounds | **48.90** | 19.5 ms | 71.1 ms |
| ... same batch: mgP (training-only profile) / mg (no PGO) / t13g | 49.14 / 42.52 / 41.76 | 19.3 / 22.4 / 21.1 ms | 72.4 / 75.0 / 96.9 ms |
| mgPr + short tail at 16:10 (`PS3RECOMP_ENG_FASTDRAW_HUD`, 04ddd13, rsx1fdf), `rb4`+`rb5` (player's settings of 17:42: aniso 16, soft shadows 2; GPU 17.4 ms) | **49.75** | 18.87 ms | 74 ms |
| ... same batches: mgPr | 48.03 | 19.61 ms | 73 ms |
| hd1 = HEAD e0c7e3d (04ddd13 + 8833293 SDL fix, mg1r), new tooling `ZONE=plaza detstreet.sh` (guest 16-100 s), `zp`+`zp2` 3 clean of 7 | **50.12** | 18.69 ms | 73.1 ms |
| ... same batches: mgPr, 3 clean of 7 | 48.08 | 19.78 ms | 72.5 ms |
| **hd2** = 08b19a7 (code of 3d974be: hd1 + 365fd60 help peek + 626ab72 bench clock switch) + **mg2r** profiles (R1 / M6, short tail trained), `p2z`+`p2z2` 8 rounds, label order rotated, 6 clean of 8 | **50.65** (sd 0.61) | 18.42 ms (2.40 us/draw) | 72.4 ms |
| ... same batches: hd1 8 clean of 8 / mgPr 4 clean of 8 | 49.73 (0.84) / 48.16 (0.16) | 18.81 (2.47 us) / 19.71 (2.56 us) ms | 74.2 / 73.4 ms |

**Street (zone 2, the player's autosave of 17:54: busy street by the pharmacy, toward the cathedral; 2026-11-18,
agent zone2; section 3).** Guest 10-85 s of the walk, player's settings, GPU 1200, ~8,300 draws:

| Build (batches `zs`+`zs2`) | fps (sd) | main / RSX / jobs+SPU ms per frame | busy main / RSX | GPU ms | W | p99 |
|---|---|---|---|---|---|---|
| mgPr, 5 clean of 9 | 45.90 (0.42) | 20.46 / 19.03 / 77.6 | 94 / 87 % | 17.49 | 14.7 | 30.3 |
| hd1, 3 clean of 9 | **46.34** (0.45) | 20.40 / 17.86 / 77.7 | 95 / 83 % | 17.48 | 14.7 | 29.6 |

PGO retrain (2026-11-19, agent pgo2): hd2 = HEAD with the mg2r profiles (section 3), batches `p2s`+`p2s2`, 12 rounds,
label order rotated, same tooling and settings snapshot:

| Build (batches `p2s`+`p2s2`) | fps (sd) | main / RSX / jobs+SPU ms per frame | busy main / RSX | GPU ms | W | p99 |
|---|---|---|---|---|---|---|
| mgPr, 5 clean of 12 | 45.84 (0.73) | 20.58 / 19.08 / 78.3 | 94 / 88 % | 17.43 | 14.7 | 29.2 |
| hd1, 8 clean of 12 | 46.34 (0.68) | 20.43 / 17.71 / 76.5 | 95 / 82 % | 17.43 | 14.7 | 29.3 |
| hd2, 5 clean of 12 | 46.08 (0.51) | 20.56 / 17.50 / 78.9 | 95 / 81 % | 17.52 | 14.7 | 29.0 |

Guest 4-20 s, the stretch EVERY run walks (before the junction split; `main1-shared.sh`, n = 10 per build of `p2s`):
mgPr 39.18 fps (sd 0.27), hd1 39.63 (0.94; 39.90 without one outlier), hd2 **40.07** (0.24); RSX 20.05 / 19.09 /
18.63 ms, main 20.52 / 20.50 / 20.51 ms. So on the street hd2 = hd1 within noise (main-bound: the RSX saving of
0.2-0.5 ms does not reach fps), better than mgPr; off the route at the tram junction: mgPr 7, hd1 4, hd2 7 of 12 (this
time hd1 stayed on it most: the split is chaotic, not a property of a build).

The street is **main-thread-bound**: a 2 ms busy wait per frame on the main thread costs 2.2 ms of frame time, on the
RSX thread 0.7 ms (causal test over guest 4-20 s), so 04ddd13's RSX saving (-1.2 ms, 2.16 us per draw) gives only +1 %
here. The GPU needs 17.5 ms per frame (81 % of the frame): also over a 60 fps budget. Jobs 75.6 ms/frame (223 Edge
17.9, 218 17.4, 204 10.4, 220 8.5; pool 85 % busy). Main thread profile: guest PPU code 69 % (flat), jobs run in its
waits ~14 % + the runner's wait spin 4 % (~3.6 ms/frame of job waiting), guest stores 2.7 %, pthread rwlocks 3.4 %
(caller not yet found). The street bench has fixed clusters of ~120 ms frames while walking (an artifact of the
frame-stepped clock, absent on the real clock): its p99 / > 50 ms counts are not real-play numbers.

**The street frame, sized (2026-11-20, agent sz1; NOTES.md "sizing (agent sz1)"). This replaces the "capacity-bound
bursts" model below.** hd4's module, guest 4-20 s of the steered quick street, 46.5 fps, 21.5 ms frames; a timeline of
every job run, wait, kick (claim) and pool sleep (diag engine sz1d, `-DSZ1_DIAG`, 479 frames) and calibrated in-run
slow-downs (PS3_LIVEAB, 12-24 pairs each).

* **The main thread produces the jobs.** The anim manager (218 220 213 201 200 225: 34 ms of CPU a frame) gets ~325 jobs
  a frame, one flush each, from the main thread's game code between 1.3 and 18.6 ms after the flip; the render manager
  (204 216 210 212 208 209: 19 ms) 61 from the main thread at 11-21 ms plus 610 released by barrier cells; Edge (223: 16 ms)
  25 from the Edge kicker thread at the frame start. Every manager's last job is a main-thread kick ~1 ms before it ends
  (no long barrier chain). There are no bursts to make "capacity-bound": the pool is 76 % busy, ~1 of its 4 threads is
  asleep on average all frame after 5 ms (19 % of thread time asleep, 4.5 % spinning).
* **The main thread's 21.5 ms**: own guest code ~15.6 ms, jobs it runs in the world tick 1.7, runner waits 4.2 (1.4 of
  them running the awaited jobs itself, 2.8 pure waiting). The waits: (a) 1.46 ms right after Edge -- Edge's ~15 jobs are
  queued at 0.2 ms and hold all four pool threads to 4.3 ms; the ~60-80 anim jobs the main thread kicks at 1-4 ms queue
  behind them (the ready ring is FIFO across managers; the sticky pick is not the cause) and it waits for them at 4-8 ms;
  (b) ~1.0 ms for the tails of 213s it kicked ~0.3 ms before (36 waits a frame, 28 us each); (c) ~1.4 ms of frame-end render
  drain. The pool is 89 % busy during the waits.
* **Sensitivities** (ms of frame per ms inserted; SE): main thread at the flip 0.88 (0.35) for 1 ms, 0.45 (0.10) for 2 ms;
  main thread after each of its anim kicks 0 for 1.2 ms (all absorbed by its waits), 0.27 (0.08) for 2.1 ms -- the main
  thread has ~1.2-1.5 ms of slack a frame, and a FASTER main thread waits longer for the same jobs (the asymmetry: its code
  savings pay only where no wait follows, or with shorter job latency); Edge +2.4 / +5.4 ms of pool time 0.23 (0.16) / 0.13
  (0.045) (the frame follows Edge's end, CPU / 4, not its CPU); RSX thread +1.05 ms 0.04 (0.40) (~1 ms of slack), +5.2 ms
  0.79; SPU runtime per MFC command (55,000 a frame) +3.0 ms of CPU 0.18 (0.08); GPU 1200 -> 1000 MHz: frame -0.65 ms
  (0.22), fps +3.2 % (1.1) -- GFX -0.35 W, CPU +0.33 W, clock +43 MHz, main -0.59 ms: ~1.9 ms of frame per W moved from the
  GPU. Speed-up check of the Edge mechanism: Edge yielding to the other managers (`PS3_JOBS_PRIO=221`, bench): frame
  -0.49 ms (SE 0.15), fps +2.41 % (SE 0.73), 24 pairs; the post-Edge wait 1.46 -> 0.38 ms, about half of it comes back as
  other waits. **Not confirmed by the s1 round (2026-11-20, section 4 / 6 S1):** the proper priority and the prototype's
  own switches re-run on the s1 binaries give +0.3 % (SE 0.6) in-run (main -0.07 ms, SE 0.12), +1.25 % (SE 0.88) on the
  quick street and +2.06 % (SE 0.63) on the plaza; the traces show why the street gains little: the main thread's waits
  fall 0.5-1.0 ms a frame but its time outside them grows about as much -- it then waits for the RSX thread at the frame
  end (+0.25 ms of usleep polls) and polls more; its own code does not miss more (counters) and it is not kept off the
  CPU (run-queue delay equal).
* **The main thread's code** (perf stat on the main thread, 26 Zen 2 counters): IPC 1.10, only 31 % of uops from the op
  cache, uop queue empty 25 % of the cycles (frontend), ROB-full 5.2 % + store-queue-full 4.9 % + register file 2.7 %
  (backend), L1D refills 7.9 / 1000 instructions of which L3 0.88 and DRAM 0.71 (memory <= ~25 % of the cycles even if
  every one stalled fully), mispredicts 0.96 MPKI. Not mainly memory-bound: instruction count and code footprint are the
  code generator's levers.
* So the frame's critical path alternates the main thread's code and the latency (queue position + run time) of the jobs
  it waits for; job CPU that nobody waits for (most of 218 / 216 / 204) does not count, which is why the 216 and 218 natives
  moved nothing; Edge counts through its hold of the pool at the frame start; power counts everywhere (1 W ~ 2 ms).

**The main thread's code by instruction kind (2026-11-20, agent cg1; NOTES.md "main-thread code generator (agent
cg1)").** perf record of the main thread alone (cycles:u + instructions:u, s1c = HEAD's engine + hd4's module, quick
street, PRIO 1), the 1,050 hottest lifted functions disassembled and every sampled instruction classified
(work/bench/cg1/cgclass.py, stseq.py, ctxpos.py; sequences, not single instructions, because of skid). Whole thread
(instructions / cycles): lifted PPU code 61.5 / 67.5 %, jobs it runs 20.4 / 13.9, the out-of-line store path 7.4 / 5.1
(ppu_lean_st32 3.7 / 2.8, the coherency notify 2.5 / 1.5), other runtime 5.9 / 5.6, waits 4.0 / 7.0. The lifted code's
instructions:

| Pattern (lifter / runtime overhead) | Share of the lifted code's instructions | Share of the thread's | Notes |
|---|---|---|---|
| Store page-map test + re-check (shr, 2 x load / cmp $1 / jne per store) | 11.0 % | ~6.8 % | 40.6 % of it on stores that follow another store off the same register in straight-line code (prologue saves, structure fills), 12.5 % the first of such a run, 46.9 % alone; the store itself 1.0-1.3 % |
| Host stack spills / reloads | 10.0 % | ~6 % | 7.2 in the bodies (15 host registers for ~25 live guest ones), vector spills 2.6; statically 23 % of the code |
| Register-file (ctx) traffic | 9.9 % | ~6 % | GPR loads 3.1 (2.1 at function entry), GPR stores 3.0 (0.6 before returns, 0.5 before calls), VR 2.3, FPR 0.5, CR / LR / CTR 1.0 |
| Host frame of each lifted function (6 push / pop, rsp, call, ret) | 5.4 % | ~3.3 % | entry 2.8, returns 1.2, call sites 1.3 |
| 32-bit address / clrldi zero-extensions (mov r32,r32) + lea | 6.6 + 7.2 % | ~8.5 % | a guest address is a 32-bit sum: 35 % of the loads take their index from a 32-bit lea, 26 % from an add |
| rip-relative globals (vm_base, page map, TOC-ok bytes, icall table) | 3.0 % | ~1.8 % | |
| CR / XER bookkeeping, byte swaps, indirect calls | 0.4 / 0.2 / rare | -- | compares are fused compare + branch; MOVBE does the swap in the access |
| The guest's own work (alu, vector / fp, branches, compares, loads, copies) | ~45 % | | |

The overhead is spread over five patterns of 5-11 % each; the store test is the only one a small, exactness-safe lifter
change can take (section 4: `PPU_ST_CMPB` + `PPU_ST_RUNS`); spills, register-file traffic and the frames come from the
calling convention (every guest register through ctx at each call, ~25 guest registers in 15 host ones) and need a
different ABI between lifted functions.

**Main thread on the street (2026-11-18, agent main1; NOTES.md "main thread on the street").** hd1, guest 10-85 s,
21.6 ms frames, main 20.4 ms busy (94.5 %). From the main-thread profile (zb-pmain, 56,743 samples) and a timeline run
with the job runner's new ftrace kinds (m1d-1: every job run, every wait of the main thread, 2,250 frames):

| Item | ms/frame | Notes |
|---|---|---|
| Guest PPU code (lifted EBOOT) | 14.0 | 69 %, flat (top 30 functions = 27 % of it); mostly data-cache-miss bound (the hot samples sit on the instruction after a guest load); no single codegen pattern stands out (below) |
| Jobs the main thread runs itself | 2.7 | 218 anim 1.8 (6/frame x 300 us, from the world tick's re-polls), 204 0.5 (30/frame, array-wait help), 220 0.2, rest 0.2 |
| Waiting for jobs (spin, lock, yields) | 2.5 | waits total 3.6 ms incl. the help above; by the job a wait ends on: 213 1.2, 204 0.8, 216 0.8, 220 / 218 polls 0.45, rest 0.2; inside: wait_until's spin 0.8, its pthread_rwlock calls 0.7, token tests 0.2 |
| Guest store slow path | ~1.0 | ppu_lean_st* 0.6 (stores to pages where any line was ever reserved: out-of-line call through the GOT), SPU coherency notify from PPU stores 0.3, reservations / stwcx 0.1 |
| Other runtime | ~0.5 | world-tick native 0.2, HLE / indirect calls 0.1, gcm pump 0.1 |
| Idle | 1.2 | |

Waiting for jobs (union of waits, jobs run and the world tick's re-polls): 5.2-5.7 ms/frame, a quarter of the frame. The
timeline shows two bursts per frame in which the pool (4 threads, 78 % busy on average) is saturated: the anim manager
(213 x 142 + 218 x 62 + 200; ~22.5 ms of CPU) kicked at ~7 ms and consumed by the world tick from ~10.5 ms, and the
render manager (204 x 513 + 210 + 216 x 6 at 800 us + 208 + 201; ~20 ms) kicked at ~15.5 ms and drained at ~20.4 ms;
between them (~14-15 ms) the pool is idle. Neither job order (each burst is one manager's jobs in the guest's kick
order, nothing else competes) nor the runner's pick (the main thread takes only jobs it needs) is the cause: it is
capacity in the bursts -- and more threads do not buy it at 15 W (a 5th pool thread, or waiters running any queued job,
section 5), so the lever is shorter jobs on that path (213, 218, 204, 216; section 6). The 3.4 % of pthread_rwlock calls are the spin of these waits: help_one took the manager's lock
on every spin turn (33,000 rwlock calls a frame), i.e. wait time, plus lock traffic against the pool.

The frame-stepped bench's ~120 ms frames (guest 8 / 10 / 16-17 s) are the main thread in the game's timed wait
func_000B1388 (deadline = mftb + f/30 s, usleep(3) polls): on the stepped clock its deadline only comes from the 100 ms
stall rule. `PS3_TB_FRAMESTEP_IDLE_US=2000` (new, bench only) lets the flipping thread's clock-polling sleeps see real
time after 2 ms, as on the real clock (section 3).

**Main-thread jobs on the street (2026-11-19, agent m13; NOTES.md "main-thread jobs (agent m13)").** gpu2l2 (= hd3),
`PS3_TB_FRAMESTEP_IDLE_US=2000`; perf of the whole game (m13-pall), job recordings of 400 street jobs each of 213 and 216
(D/native/recordings/m13rec-213, -216) and the main1 timeline (m1d-1) re-read by kick index (work/bench/m13-burst.py):

| Job | Live per job (runner stats) | Where its time goes | How the main thread waits for it |
|---|---|---|---|
| 213 (anim, ~140/frame) | 37-42 us | its lifted code only ~10 us (replay, REPEAT=40: 10.7-11.6 us); the rest ~85 small synchronous GET-and-wait DMAs per job (pointer chasing through 0x123F8, the copies miss the cache) and the runner's staging | group 2 (71 jobs, kicked by the main thread after the world tick, 13.1-14.1 ms) token by token, but it runs on the whole pool |
| 216 (render, 6/frame) | 716-744 us | BSP clipper native 0x68D8 ~51 %, the lifted selection pass 0x4D80 ~15 %, other lifted fragments ~30 % (replay perf) | each long 216 job gates the 210/208 entries behind it (a barrier); the token wait ends when it ends (0.15-1.56 ms per wait) |
| 218 (anim, ~67/frame) | 260-282 us | upstream's blend / pose / palette + our FK / clip natives, a flat lifted rest (1.7 % of all samples, top fragment 0.18 %) | the main thread runs ~6 itself (world tick) and waits for the burst's end |
| 204 (render, ~520/frame) | 17-20 us | our native | the drain at the frame's end |

Pool threads (57 % of all samples): the SPU runtime is the largest block -- spu_wrch_cmd_fast 4.1 %, spu_wrch 3.1 % (the
out-of-line path: by its 32-byte copy loop mostly the runner's staging DMAs through wws_native.c WR(), plus atomics; no call graph), spu_indirect_branch 2.0 %, wws_native_run 1.8 %, ready_pop's spin 1.7 % of ALL samples (~12
ms of pool CPU a frame); about a third of the two DMA functions is the data copy's loads (cache misses).

Result of the round: two exact 216 changes (section 4) make 216 10-16 % shorter live (-24 % in the replay) and the main
thread does NOT get faster beyond noise (street, 12 rotated rounds: full window 49.80 vs 50.19 fps (4 / 6 clean), guest 4-20 s
46.80 vs 47.14 (n = 12, 1.5 SE), main 19.41 / 19.22 and 19.53 / 19.32 ms; plaza 51.53 vs 51.26, main 18.71 / 18.72 ms). Reason: both bursts are capacity-bound -- a shorter 216
opens its barrier sooner, but the main thread then waits for the rest of the burst, whose end is set by its total CPU over
~4.5 threads (-0.55 ms of pool CPU a frame = ~0.12 ms, below the 0.25-0.4 ms noise). **Rule of thumb (superseded 2026-11-20 by the sizing above: what counts is the latency of the jobs the main thread waits for, not burst CPU): 1 ms of CPU removed
from a burst's jobs buys ~0.2 ms of main thread; work on the main thread itself (its own 218 runs, the store slow path,
guest code) counts one to one.**

**Main thread round 2 on the street (2026-11-19, agent mt2; NOTES.md "main thread round 2 (agent mt2)").** Three
things, all `PS3_TB_FRAMESTEP_IDLE_US=2000`, rotated rounds:

* **The store slow path (M2) is not a lever.** Counted (`PS3_STSTAT`, section 3): the main thread makes 1.92 M out-of-line
  stores a second (~38,000 a frame), 96 % to a line no reservation ever marked, on the ~55 pages that hold a marked line
  (0x00A6E000 alone half of them: its one marked line is a live job-queue line, ~26,000 reservations a second); 4 %
  (~1,650 a frame) to a marked line, 8 a second on a line another agent held. Taking the 96 % inline (`PPU_ST_LINE`,
  section 5) removes them all and changes nothing: guest 4-20 s, 6 runs each, no-PGO modules: HEAD lift 44.96 fps (sd
  0.87), main 20.37 ms; inline 44.92 (0.66), 20.48; the same binary with `PS3_ST_LINE=0` 45.09 (0.44), 20.48; full window
  and plaza equal too (section 5). So the ~1 ms main1 put on the slow path was sample skid; the store calls cost < ~8 ns.
* **`PS3_CPU_PLACE_MAIN=cpu` (M7) is slower**: same exe (hd3's module + the mt2e engine), 8 rotated rounds: full window
  x0 50.01 fps (n = 7, sd 0.77) vs cpu 48.94 (n = 5, sd 0.74), guest 4-20 s 46.96 (0.48) vs 46.49 (0.62) (n = 8); main's
  own time falls 0.2-0.6 ms (pinned, no migrations) but it waits longer: the pool and SPU threads lose a CPU (6 -> 5).
* **Power: one clock for all four cores, set by the 15 W budget.** The SMU's metrics (gpu_metrics, section 3; street,
  hd3 module, GPU 1200, every run of these batches): socket 14.9-15.0 W (at the cap), CPU 9.1-9.4 W, GFX 2.3-2.7 W, SoC
  0.77 W, the rest ~2.4 W; the four cores always report the SAME clock, 2,930-3,060 MHz (max 3,500), core 3 (the RSX
  core) 1.6-1.8 W, the others 2.3-2.45 W each. perf stat per thread (mt2pw-x0, guest ~17-57 s): main 0.98 CPUs busy at
  2.74 GHz effective (user cycles / task-clock; its kernel time pulls it below the core clock), IPC 1.04; pool 3.28 CPUs at
  2.85 GHz, IPC 1.55; RSX 0.83 CPUs at 2.76 GHz, IPC 2.02; SPU threads 0.41 CPUs. Nothing per core is settable without
  root (cpufreq / amd-pstate files are root's), and per-core settings would not help: the SMU runs the cores at one
  clock; the system-wide governor `performance` (EPP performance, settable through steamosctl) gives no clock at the cap
  either (2,930 vs 2,950 MHz; section 5, with a warning). What moves the main thread's clock is the TOTAL power the
  rest of the APU draws: runs on a lighter path (GFX 2.7 W, CPU 8.9 W) ran at ~3,050 MHz vs ~2,965 on the route, and GPU 1400 vs 1200 MHz costs the main thread 1.1 ms
  (section 2 above). At P ~ f^2.5, 1 W less anywhere is ~+4 % clock, ~0.8 ms of main thread. So the power lever is less
  CPU burnt per frame by the other threads and less GPU draw, on top of the capacity rule (1 ms of burst CPU = ~0.2 ms of
  main). The pool's idle spin is not where the watts are: cutting ready_pop's 3,000 PAUSEs to 300 or 0 left the clock
  where it was (2,941 / 2,955 / 2,962 MHz on the route; section 6, P1). The watts go into real work: pool 3.3 CPUs, main 1,
  RSX 0.8 -- so a faster job (M1 / M3 / M8) helps twice, by capacity and by power.

**Job 218 round (2026-11-19, agent j218; NOTES.md "job 218 round (agent j218)").** hd4, runner stats of the walk
(`PS3_NATIVE_JOBS_STATS=5`): 218 is the biggest job on the street -- 261 us a job, 68 a frame, 17.8 ms/frame = 25.5 % of
all job time (plaza 245 us, 60 a frame, 14.7 ms, 21.4 %; there 223 is bigger). Where a live 218 job's time goes (perf of
the whole game, pool threads): its own code ~78 % (natives 51 %: upstream's blend k16320_ 16 %, our FK 11 %, the clip
sampler ~16 %, copy / root loop ~5 %; the lifted rest 27 %, 176 functions, flat), the SPU runtime ~22 %. The natives are
overhead-bound: in fk_core the FP ops themselves are ~5 % of its samples, the rest per-op flushes and magnitude checks,
spills, the estimate emulation. A replayed job is ~2.5x faster than a live one (SMT sibling, clock, caches).

| Change (parked as work/bench/j218-natives.patch, not in the tree; switch) | What | Replay us/job, street / plaza (best) |
|---|---|---|
| (hd4) | | 103.9 / 124.3 |
| blend zero-weight shortcut (`PS3_NATIVE_ANIM_ZSKIP`) | a block of eight bones where every bone has a zero weight in A or B copies records (B's where A's weight is zero, else A's stay) and computes only the new weights, with the blend's own statements; 33 % of the street's blocks, 48 % of the plaza's | 99.8 / 118.5 |
| FK first pass raw (`J218_FKRAW`) | 0x179C0's first pass without the per-op flush (raw ops + gathered magnitudes, flush at the stores and the frsqest input), as upstream's blend does | 97.8 / 115.0 |
| native 0x17280 (`PS3_NATIVE_ANIM_OFF=17280`) | the float-channel blend after every 0x16320 (the Switch fork's model, MIT; the blend's arithmetic) | 96.9 / 113.9 |

Live (counters batch, quick street, 4 + 4 runs): 218 per job 269.9 -> 246.6 us (**-8.6 %**), i.e. ~1.5 ms/frame less
job CPU. Exact: replays FULLPUT 400 + 400 new recordings and the whole valP2 set (table identical to hd4's), check modes in
the replays (0 of 132,864 + 26,000 calls differ) and one live check run on the street (0 of 7.08 M native_218.c calls
and 1.3 M FK calls differ). fps: **no change beyond noise** -- quick street (abseq, 8 pairs) -0.01 % (SE 0.61), plaza +0.38 % (SE 0.53, 8 clean pairs), in-run street-still (the three switches flipped together) main +0.06 ms (SE 0.22): the freed pool time becomes ready_pop spin. By rule 2 not a commit on its own (kept uncommitted behind its switches); not an hd5 candidate by itself.

**Installed 2026-11-30 17:19: hd14t, a quick TEST install** (local tag `hd14t` = edge-gpu 22422d3, code 9a64e3d + docs, NOT pushed; exe dir work/port/au4a: engine b0e66d94..., module aae62aa6... (hd13's, unchanged); PGO mg18r REUSED, no retrain: the player chose the quick test ("do the quick please") so they can listen from Game Mode; the final version gets the retrain) = hd13 + au4's PS3_AUDIO_HOLD_PAD=1 (at the buffer's floor the read index is kept and the device fed silence: no 85 ms holes; AUDIO_TIMING.md section 8). Why: the player heard hd13's buffer as "the same or worst"; au4 showed every wait to the floor was a whole-ring hole (85.3 ms). Start check: the same two files ran in the player's own launcher (`--exe`, 1440p, their saves and settings, session play/20261130-170252): window, controller, "PS3_AUDIO_HOLD_PAD=1 ... (limit 200 ms)", closed cleanly. Backups: `<player>/work/port/installed-hd13-20261130/` (engine 8fc0d2a0, module aae62aa6), input.toml / settings.ini / tools/play.sh `.installed-hd13-20261130`, the saves (86 files, sha256-checked) in `<player>/saves-backup/before-hd14t-20261130-171916/` and `<player>/../infamous2-saves-backup-before-hd14t-20261130-171916/`. Rollback = `git -C <player> switch -C installed hd13` + the two files back from installed-hd13-20261130.
**Installed 2026-11-30 12:48: hd13** (local tag `hd13` = edge-gpu 12eedb3, code 5a245cd + docs, NOT pushed; exe dir work/port/au3z: engine 8fc0d2a0..., module aae62aa6..., PGO mg18r in D/work/pgo-edge12, retrained on the final code) = hd12 + au3's sound buffer: PS3_AUDIO_HOLD=4 on by default (+21.3 ms, a fixed delay; the mixer waits for the title's late block instead of playing it unwritten) and the Audio page's live row "Sound buffer: Off / Small (21 ms, default) / Large (43 ms)" (Off = `=0` = hd12). PS3_AUDIO_CHAIN_RT is built in, default off: it failed the player's stability condition (the SIGXCPU fallback fired in 4 of 6 runs). The player approved the buffer and asked for the install once every check passed ("Yes, when it passed everything. You can install it"). au3's checks: the player's save explosion scene at render scale 2.0, GPU auto: hd12 484 / 399 / 285 title gaps per run, au3z 0 / 0 / 0 (plus the HOLD=4 test build 0 / 0 / 0 and s12 0 / 0 / 0), pw-record 0 dropouts, the row Off 352; at 1.5 and 1.0: 0. Sitting (quick street, Deck preset 800p, GPU auto, async, 6 rounds): hd12 56.49, au3z 56.69 fps, +0.38 % (SE 1.00), p99 +0.55 ms (SE 0.88), frames > 33 ms +1.00 a run (SE 0.45: to watch). Backups: `<player>/work/port/installed-hd12-20261130/` (both files), input.toml / settings.ini / tools/play.sh `.installed-hd12-20261130`, the saves (86 files, sha256-checked) in `<player>/saves-backup/before-hd13-20261130-124811/` and `<player>/../infamous2-saves-backup-before-hd13-20261130-124811/`. Rollback = `git -C <player> switch -C installed hd12` + the two files back from installed-hd12-20261130. Start test with the real launcher (window, ~60 s, session play/20261130-124815): [deck] 0 settings changed, frames in flight 3, "PS3_AUDIO_HOLD=4: the sound buffer is on", PRIO=2 SCHED_RR on ps3-audio and SDLAudioP19, the chain at nice -10 on AK::EventManager and ps3-spu2, the PUT hook kept in, late audio at exit 0 gaps (lead min 4), 0 error lines; the player's settings.ini has no PS3_AUDIO_HOLD line, so the default 4 applies. Save slot 0's STATE was rewritten by the test and put back (all 86 files byte-identical to before).
**Installed 2026-11-30 07:45: hd12** (local tag `hd12` = edge-gpu 323419f, code 0b830d2 + docs + the launcher default, NOT pushed; exe dir work/port/au2z: engine 191ea58f..., module f1752706..., PGO mg16r in D/work/pgo-edge11, retrained on the final code) = hd11 + au2's fix for the title's late audio blocks: PS3_AUDIO_CHAIN_PRIO=1 (the guest audio chain, AK::EventManager and the SPU thread that writes the port's ring, at nice -10 through RealtimeKit; `=0` = before) and the launcher's default PS3_AUDIO_PRIO=2 (the mixer and the SDL device thread at SCHED_RR; the env and settings.ini still win). The player asked for it after crackle in heavy fights (explosions, electricity, 10 W TDP, 1080p). au2's numbers (stress fight at the 1080p copy with a CPU load generator, 5 runs): title gaps 0 in every run (fix off: 56-418); player copy without load 0 gaps at 60.0 fps; no added latency; fps vs hd11z -0.56 % (SE 0.92, noise). Not tested: the TDP at 10 W (the permission system refused the change). Backups: `<player>/work/port/installed-hd11-20261130/` (both files), input.toml / settings.ini / tools/play.sh `.installed-hd11-20261130`, the saves (86 files, sha256-checked) in `<player>/saves-backup/before-hd12-20261130-074452/` and `<player>/../infamous2-saves-backup-before-hd12-20261130-074452/`. Rollback = `git -C <player> switch -C installed hd11` + the two files back from installed-hd11-20261130. Start test with the real launcher (window, ~60 s, session play/20261130-074502): [deck] 0 settings changed, frames in flight 3, PS3_AUDIO_PRIO=2 SCHED_RR 20 on ps3-audio and SDLAudioP19, PS3_AUDIO_CHAIN_PRIO=1 nice -10 on AK::EventManager and ps3-spu2 (the port-0 writer found by the SPU PUT hook, the hook back after 10 s), late audio at exit all 0 with lead min 4 blocks, 0 error lines. Save slot 0's STATE and PARAM.SFO were rewritten by the test and put back (all 86 files byte-identical to before).
**Installed 2026-11-29 14:15: hd11** (local tag `hd11` = edge-gpu ae9a288, code e2a335b + docs, NOT pushed; exe dir work/port/hd11z: engine a03e897a..., module b026744a..., PGO mg15r in D/work/pgo-edge10, retrained on the final code; only the engine's `main` without profile) = hd10 + bx1's fixes (PS3_RSX_FBF1X_RADV: 16:9 at 720p as fast as 16:10; PS3_AUDIO_PRIO: the crackle; the late-audio counters; the Steam Deck preset PS3RECOMP_DECK_PRESET) + the Graphics row "Decal rendering" (Auto / Faster / Safe = PS3RECOMP_ENG_FBFETCH unset / 1 / 0, the player's request) + cp1's group entry (PS3_SPU_GROUP_ENTRY) + rx1's third frame in flight (PS3RECOMP_VK_FRAMES=3) and R4 (PS3RECOMP_ENG_DELTA_SIMD; R3 PS3RECOMP_ENG_PREDICT2 built in, default 0: a cost). Every piece has its own switch. One sitting (rx1, quick street, Deck preset 800p, GPU auto, async present, 6 rounds): hd10 55.10, hd11z 56.66, hd11z with rx1's switches off 55.26 fps; hd11z vs hd10 +2.83 % (SE 0.87), p99 -2.8 ms (SE 1.0), frames > 33 ms -1.8 a run. Player copy, real clock, 60 cap: standing 60.0 fps p99 17.0 ms, plaza 59.8 fps p99 17.5 ms, 0 late-audio lines. The third frame: +290 MB system / +57 MB GPU memory; added latency 0.6-0.7 ms at the Deck preset and the player's settings, ~12 ms at the 1080p copy (`PS3RECOMP_VK_FRAMES=2` = before). Backups: `<player>/work/port/installed-hd10-20261129/` (both files), input.toml / settings.ini / tools/play.sh `.installed-hd10-20261129`, the saves (86 files, sha256-checked) in `<player>/saves-backup/before-hd11-20261129-141421/` and `<player>/../infamous2-saves-backup-before-hd11-20261129-141421/`. Rollback = `git -C <player> switch -C installed hd10` + the two files back from installed-hd10-20261129. Start test with the real launcher (window, ~60 s, session play/20261129-141430): [deck] 0 settings changed (all the player's kept), frames in flight 3, framebuffer fetch at 1.0 on (RADV), PS3_AUDIO_PRIO nice -10 on both threads, every setting has a row, 0 error lines. Save slot 0's STATE was rewritten by the test and put back (all 86 files byte-identical to before).
**Installed 2026-11-25 21:08: hd10** (local tag `hd10` = edge-gpu 936309b, NOT pushed; exe dir work/port/dm1z: engine 7ee0ab6b..., module 5454984d..., PGO mg13r in D/work/pgo-edge8; only the engine's `main` without profile) = hd9 + job 220 natively (cq1: PS3RECOMP_NATIVE_J220, J220_LEANGET, J220_FILTER, PS3_SPU_OVL_LEAN) + step 6's DMA path so far (dm1: PS3_COH_WALK_LEAN, PS3_SPU_CMD_LEAN, PS3_WWS_DMA_LEAN, PS3_SPU_GETPC_BI) + the job runner's torn-entry fix (PS3_NATIVE_JOBS_ENTRY_ATOMIC; hd9 read the type first, safe by the compiler's choice); every piece has its own switch, on by default. Exactness before the install: FULLPUT replays (GETPC_BI 1 and 0), valP2 = cq1z's table, live checks on the full street x2, plaza x2 and the opening (1.16 G walks, 1.46 G plain commands, 0 differ), no FATAL. One sitting (dm1, quick street, Deck preset 800p, 8 rounds Williams): hd9 55.48, cq1z 56.17, dm1z 56.72 fps; dm1z vs hd9 +2.24 % (SE 0.47, all 8 rounds positive), main -0.47 ms, pool -3.55 ms. The player asked to play it as a checkpoint before more bundling; dm1's leave-one-out, plaza and 1080p copy wait until the player is done. Backups: `<player>/work/port/installed-hd9-20261125/` (both files), input.toml / settings.ini / tools/play.sh `.installed-hd9-20261125`, the saves (86 files, sha256-checked) in `<player>/saves-backup/before-hd10-20261125-210832/` and outside the folder in `<player>/../infamous2-saves-backup-before-hd10-20261125-210832/`. Rollback = `git -C <player> switch -C installed hd9` + the two files back from installed-hd9-20261125. Start test with the real launcher (window, ~60 s, session play/20261125-210843): Edge mode 1, NATIVE_FAST and FMT2 on, in-game draws, no FATAL / WARN / error lines. Save slot 0's STATE was rewritten by the test and put back (all 86 files byte-identical to before; the test's version in `saves-backup/smoke-test-hd10-20261125-210832/`).
**Installed 2026-11-25 10:36: hd9** (local tag `hd9` = edge-gpu cb9f41a, NOT pushed; exe dir work/port/an1z: engine 7dbd2ffe..., module dea2374c..., PGO mg11r in D/work/pgo-edge6) = hd8 + the odd draws' parity on (sz3, `PS3RECOMP_EDGE_GPU_ODD=1`), the batch-arena fix (st1), Edge finished (fe1: part D native loop, lock-free hits, native fast path, format 2 on the GPU) and job 218 natively (an1, ten pieces); every piece has its own switch, on by default (tools/play.sh lists them). One sitting at the Deck preset 800p, quick street: 54.86 vs hd8 52.27 fps, +4.96 % (SE 0.56). The player asked for the install. Full install: the player's folder on branch `installed` = hd9 (only tools/play.sh of the player's files is tracked; settings.ini / input.toml untouched). Backups: `<player>/work/port/installed-hd8-20261125/` (both files), input.toml / settings.ini / tools/play.sh `.installed-hd8-20261125`, the saves (game/gamedata, 86 files, sha256-checked) in `<player>/saves-backup/before-hd9-20261125-103550/` and outside the folder in `<player>/../infamous2-saves-backup-before-hd9-20261125-103550/`. Rollback = `git -C <player> switch -C installed hd8` + the two files back from installed-hd8-20261125. Start test with the real launcher (window, ~60 s at the title, session play/20261125-103641): compute pass ready (fp32 RTZ + FTZ + SZINP), mode 1, parts B + C, LOCKFREE, NATIVE_FAST and FMT2 on, J218_PICK as before; the warning lines are the same kinds as hd8's last session. Save slot 0's STATE was rewritten by the test and put back from the backup (all 86 files byte-identical to before; the test's version in `saves-backup/smoke-test-hd9-20261125-103550/`).
**Installed 2026-11-24 07:35: hd8** (local tag `hd8` = edge-gpu ac46291, NOT pushed; exe dir work/port/edge3c: engine 87ea31db..., module 4003c484..., PGO mg7r in D/work/pgo-edge3) = hd7 + Edge geometry on the GPU (parts A-C, docs/EDGE_GPU.md sections 8-9; the Linux launcher sets `PS3RECOMP_EDGE_GPU=1` unless the env sets it). The player asked to install it before the cutscene picture check (EDGE_GPU.md 9: odd degenerate draws, ~100 k in the opening). Full install: the player's folder on branch `installed` = hd8. Backups: `<player>/work/port/installed-hd7-20261124/` (both files), input.toml / settings.ini / tools/play.sh `.installed-hd7-20261124`, the saves (game/gamedata, 86 files, sha256-checked) in `<player>/saves-backup/before-hd8-20261124-073503/` and outside the folder in `<player>/../infamous2-saves-backup-before-hd8-20261124-073503/`. Rollback = `git -C <player> switch -C installed hd7` + the two files back. Start test with the real launcher (window 1280x800): `[edge-gpu] compute pass ready (fp32 RTZ + FTZ + SZINP)`, mode 1, parts B + C on, EDGE_GPU=1 / VK_THREADED=1 / VKW=1 / PRIO=1 / R8=3 / 4 job threads / pad 4 ms in the game's environment; error lines the same as the previous session's. The game rewrites save slot 0 (STATE: 20 bytes, ICON0.PNG, PARAM.SFO) ~30 s after every start; the test's write was put back from the backup (the saves are byte-identical to before the install; the test's version is in `saves-backup/smoke-test-hd8-20261124-073503/`). Lesson: `pgrep -f '[I]nfamous2Recomp'` matches any shell whose command line names the binary's path (e.g. a `cp .../Infamous2Recomp`); use `pgrep -x Infamous2Recomp`.

**Installed 2026-11-20 21:20: hd6** (tag `hd6` = deck-perf 9abaf38, pushed; exe dir work/port/hd6c: engine 2a400630..., module af1bbc72...), full install: the player's folder on branch `installed` = hd6 (launcher with the recording worker on). Backups: `<player>/work/port/installed-hd5-20261120/` (both files), input.toml / settings.ini `.installed-hd5-20261120`; rollback = `git -C <player> switch -C installed hd5` + the two files back. Start test with the real launcher: PGO module, threaded recording on, the worker on the RSX core's other CPU, PRIO=1 / R8=3 / VK_THREADED=1 / VKW=1 in the game's environment, no errors.

**hd6 candidate (2026-11-20 20:30, orchestrator):** work/port/hd6c = hd5c's module + an engine retrained with the recording worker on (PGO mg6r engine, mg5r module; build 38 s), launcher default `PS3RECOMP_VK_THREADED=1 PS3_CPU_PLACE_VKW=1` (commit above). vs hd5c, same batch: street guest 4-20 s +0.65 % (SE 0.42, 8 pairs, inconclusive), RSX 16.7 -> 14.3 ms; plaza +0.44 % (SE 0.67, 8 pairs), RSX 18.0 -> 16.2 ms; standing 5 min each 59.87 vs 59.81 fps, none > 50 ms. The main thread is the limit now. Lesson: an abseq ACCEPT after 3 pairs (sz2's +2.12 %) overestimates; re-measure early stops before relying on their size. Outputs: work/bench/hd6-check.out.

**Installed 2026-11-20 16:45: hd5** (tag `hd5` = deck-perf e9e05ea, pushed; exe dir work/port/hd5c: engine 0ad34587..., module 04bd9e54..., PGO mg5r) = hd4 + job priority + cheaper store checks + R8, full install: the player's folder on branch `installed` = tag hd5, so its tools/play.sh sets PS3_NATIVE_JOBS_PRIO=1 and PS3RECOMP_ENG_R8=3. Backups: `<player>/work/port/installed-hd4-20261120/` (both files), input.toml / settings.ini `.installed-hd4-20261120`; rollback = `git -C <player> switch -C installed hd4` + the two files back. Start test with the real launcher: PGO module, window, controller thread, placement, PRIO=1 / R8=3 / pad 4 ms / 4 job threads in the game's environment, no errors.

**Installed 2026-11-19 18:50: hd4** (deck-perf 7c3c1e8 = hd3 + upstream v0.6.3, PGO mg3r; exe dir work/port/mg3r: engine 5fecd563..., module 508d9e5c...) replaces hd3 in the player's folder. 19:10 full install: the player's folder (the main checkout, was v0.5.7 source + hand-edited launcher) now has branch `installed` = tag `hd4` (22a90db) checked out, so its launcher is the branch's tools/play.sh (v0.6.3's + the Deck settings) and the whole folder is one version; the old launcher is on branch `backup/v057-launcher-20261119`. The new launcher copied settings.ini into the folder once (the original stays in ~/.config/infamous2-port). Next installs: `git -C <player> switch -C installed hdN` + the two binaries into work/port/build. Backups: `<player>/work/port/installed-hd3-20261119/` (both files), `tools/play.sh.installed-hd3-20261119`, `input.toml.installed-hd3-20261119` (v0.6.3 rewrites input.toml once: START = Esc instead of Enter, `layout = 2`). Smoke test of the installed files (street route, real controller, a copy of the player's input.toml): exited cleanly by itself, no errors, controller thread on.

**Installed 2026-11-19 05:30: hd2** (code 3d974be, PGO mg2r) replaces mgPr in the player's folder. Backups: `<player>/work/port/installed-mgPr-20261119/` (both files) and `tools/play.sh.installed-mgPr-20261119`; older: `work/port/Infamous2Recomp.installed-4cabf54`. Smoke test of the installed files (sandbox, street route): ran and exited cleanly, no errors.

Real clock, standing at spot 2 (player's settings with the 60 fps cap, GPU 1400): mgPr 57.84 fps over 30 min (5-min
buckets 57.5-58.3, p99 19.4-19.8 ms, 17 frames > 33 ms, none > 50 ms, worst 38 ms); t13g 48.16 fps over 15 min (p99
24.1 ms, worst 70 ms). Memory grows ~0.8 MB/min in both (pre-existing, not from the merge).
hd2 (2026-11-19, `work/bench/stand2.sh`, the player's CURRENT settings of 17:42 -- aniso 16, soft shadows 2, SSAO 2,
immediate present -- heavier than mgPr's run above, which had aniso 8, soft shadows 0, mailbox): 58.86 fps over 30 min
(5-min buckets 58.3-59.1, p99 18.6-19.4 ms, 11 frames > 33 ms, none > 50 ms, worst 44 ms), exit 0, no crash / hang /
error, RSS 680 -> 762 MB (+0.75 MB/min after 5 min), threads 55 -> 56. Control on the same settings, mgPr 15 min (standmgPr2): 57.06 fps, p99 19.9 ms, 8 frames > 33 ms
(0.54 per minute vs hd2's 0.36), none > 50 ms, worst 39 ms. So hd2 is not less stable than mgPr (rule 3) and +3 % at the cap.

Far shadow detail in normal play (2026-11-18, j6 build, real clock, 60 fps cap, player's settings and GPU clock
1400 MHz, HUD on, one 50 s run each of the plaza walk, `sh60full` / `sh60reduced` recordings): Full 34.9 fps,
8,151 draws per frame; Reduced 37.4 fps, 5,299 draws (+7%; one run each, so noisier than the det bench). The
visual difference is hard to spot at night in this save (side-by-side video sent to the player).

Installed (2026-11-18, the player asked): **mgPr** = deck-perf 1f22354 with the mg1r profiles (engine exe + game
module `libInfamous2Game.so` in `<player>/work/port/build/`). The player's `tools/play.sh` (v0.5.7 + the Deck tuning)
got four lines: GLIBC_TUNABLES static TLS, `PS3_STATIC_TLS_RETRY=1`, `PS3_NATIVE_JOBS_THREADS=4`,
`PS3RECOMP_VK_SHADER_CACHE=<player>/work/shader_cache` (seeded from the merge sandbox's cache; the old build's
`~/.cache/ps3recomp` stays untouched). Settings and saves stay where they were (`~/.config/infamous2-port/settings.ini`,
`game/gamedata`). Smoke test through play.sh: module loaded (PGO), runner 4 threads, wtrack on, rsxcore placement,
the process is `Infamous2Recomp`. Backups / rollback: `work/port/Infamous2Recomp.installed-4cabf54` (old exe; copy it
over `work/port/build/Infamous2Recomp`, the .so is then unused), `tools/play.sh.installed-4cabf54`,
`~/.config/infamous2-port/settings.ini.before-merge-20261118`, `saves-backup/before-merge-20261118/`.

Real play with mgPr installed (2026-11-18, Game Mode, ~30 min over 5 sessions, `<player>/play/20261118-17*`): the
player reports 50s-60 in many places and short dips into the 40s in busy areas. playlog.tsv, seconds in game:
>= 58 fps 11%, >= 55 18%, >= 50 36%, >= 45 57%, >= 40 80%; 48 frames > 33 ms and 2 > 50 ms per minute. fps falls with
the draw count: 1,500-3,000 draws 57.9 fps (p10 53), 3,000-4,500 54.3 (46), 4,500-6,000 50.8 (41), 6,000-7,500 46.9
(37), 7,500-9,000 42.3 (30), 9,000+ 36.7 (30). One crash at the first Game Mode start (17:21:32): SIGABRT "malloc():
unaligned tcache chunk detected" in SDL's malloc during the joystick scan (pad_sdl_scan <- pad_init_backend <- the
game's cellPad init; system libSDL2 = sdl2-compat over libSDL3). Cause found (2026-11-18, NOTES.md "startup crash in
the SDL joystick scan"): sdl2-compat's joystick list has no lock, and SDL_NumJoysticks frees and rebuilds it -- also
inside every joystick ADDED/REMOVED event it converts. cellPadInit's SDL_InitSubSystem on the game thread queues those
events while the RSX thread's window pump (SDL_PollEvent every 4 ms) converts them: two threads free the same list (a
double free), the next small malloc aborts. Rare (1 in 33 sessions), at start or a controller hot-plug; old builds and
upstream v0.6.2 have it too; the benches never reach it (PS3_PAD_SDL=0). Reproduced outside the game (20/20 runs abort,
ASan: double free, pump thread vs SDL_InitSubSystem) and traced in the game. Fix in commit 8833293:
the pump and the menu's controller list take cellPad's lock (try-lock; a busy pass is skipped).

**What each graphics setting costs on the street (2026-11-19, agent gpu2).** hd2, GPU 1200 MHz,
`PS3_TB_FRAMESTEP_IDLE_US=2000`, one setting changed at a time from the player's 17:42 snapshot (aniso 16, shadow softness
2 "Softer", SSAO 2 "Full, high", shadow quality High (2048), effects resolution Full, 720p, FXAA + CAS 0.10, DOF and edge
blur on). About half the street runs leave the route at the tram junction (onto other, fixed paths), so every setting is
measured over guest 4-20 s, the stretch every run walks (all runs), and over the full window (guest 10-85 s) on the runs
that stayed on the route. Batches g2a / g2b / g2c / g2f, 3-7 runs per setting (work/bench/gpu2/settings-table.txt).

| Setting (from the player's) | GPU ms/frame, guest 4-20 s (runs) | GPU saved | fps, guest 4-20 s | main / RSX ms | full window, on-route runs: n, fps, GPU ms |
|---|---|---|---|---|---|
| none (the player's settings) | 17.32 (7, sd 0.32) | -- | 45.43 | 20.14 / 18.53 | 4: 48.64, 17.27 |
| Texture filtering 16x -> 8x | 17.33 (3) | 0 | 45.61 | 20.03 / 18.67 | 1: 47.44, 17.31 |
| Texture filtering -> Off | 16.90 (3) | 0.4 | 45.30 | 20.15 / 18.74 | 1: 47.24, 17.09 |
| Shadow softness Softer (2) -> Soft (1) | 17.10 (4) | 0.2 | 45.92 | 20.00 / 18.39 | 0 |
| Shadow softness -> PS3 (0) | 17.10 (3) | 0.2 | 45.86 | 19.94 / 18.53 | 3: 47.89, 17.15 |
| Ambient occlusion Full, high (2) -> Full (1) | 17.15 (3) | 0.2 | 45.23 | 20.19 / 18.55 | 3: 47.72, 17.03 |
| Ambient occlusion -> PS3 (0) | 16.80 (2) | 0.5 | 45.61 | 19.88 / 18.50 | 0 |
| Shadow quality High (2048) -> PS3 (1024) | 16.18 (3) | **1.1** | 46.15 | 19.79 / 18.52 | 1: 47.51, 16.21 |
| Effects resolution Full -> As game | 16.86 (3) | 0.5 | 45.73 | 19.97 / 18.72 | 0 |

* No setting moves fps on the street: the main thread limits (~20 ms of a ~22 ms frame in the shared stretch; fps sd
  0.3-0.8 between runs) and the GPU is ~75-80 % busy at 1200 MHz. A GPU saving here only buys headroom (busier views, a
  lower GPU clock), not fps. Power is at the 15 W cap in every run (15.0-15.1 W).
* The only setting with a sizeable GPU cost is **Shadow quality** (High -> PS3 saves ~1.1 ms: the maps and their copies
  are 4x smaller). Everything else is worth 0.5 ms or less each; texture filtering 16x vs 8x costs nothing measurable,
  shadow softness and SSAO "Full, high" vs "Full" ~0.2 each. Differences under ~0.3 ms are within the base's run-to-run
  spread.
* Not run separately (small in the breakdown above): anti-aliasing (FXAA) + sharpening (CAS) 0.54 ms together, the glow /
  blur chain ~0.4 ms, depth of field and edge blur (terms of the game's post pass, 1.35 ms for the whole pass). Internal
  resolution is already the lowest (720p). Upscaling (FSR) does not run: the window is the game image's size (the
  player's swapchain is 1152x720 in Game Mode, the bench's window 1152x718).
* End shots (cathedral balustrade, real 100 s after the start; people walk, compare the lighting and the stone):
  work/bench/gpu2/shots/street-end-base-player-settings.png, -aniso-8, -aniso-off, -soft-shadows-0-PS3, -ssao-1-full,
  -ssao-0-PS3 (that run had the HUD on: the menu was opened during it, numbers discarded), -shadow-quality-PS3-1024.
* Side note: the player's sessions load the lsfg-vk layer (Lossless Scaling frame generation; decky plugin, its config has
  multiplier 1); the bench runs without it, so whatever it costs is not in these numbers.

**GPU clock on the street (2026-11-19, gpu2; hd2, player's settings, same batches; detstreet.sh sets the clock per run and
puts the player's back).**

| GPU clock | fps, on-route runs (n) | fps, guest 4-20 s (n) | GPU ms/frame (busy) | main ms, 4-20 s | frames > 33 ms per run | W |
|---|---|---|---|---|---|---|
| 1000 MHz | 47.96 (2) | 45.93 (4) | 20.27 (94 %) | 19.48 | 5.0 | 15.1 |
| 1100 MHz | 49.47 (1) | 45.78 (3) | 18.57 (84 %) | 19.91 | 4.0 | 15.1 |
| 1200 MHz | 48.64 (4) | 45.43 (7) | 17.27 (78 %) | 20.14 | 4.2 | 15.0 |
| 1400 MHz (the player's) | 45.15 (2) | 43.17 (4) | 15.39 (61 %) | 21.19 | 6.5 | 15.0 |
| 1600 MHz | 44.03 (1) | 41.42 (3) | 14.09 (62 %) | 22.17 | 5.0 | 15.1 |

At 1400 and 1600 MHz the GPU takes power the CPU needs (main thread +1.1 / +2.0 ms per frame): -7 % / -10 % fps vs 1200.
At 1000 MHz the GPU becomes the limit on the full walk (94 % busy, 20.3 ms). With the light tiles below (exe
work/port/gpu2l, batch g2g + g2f, same settings) the GPU needs ~4 ms less and the optimum moves down:

| GPU clock, light tiles | fps, on-route runs (n) | fps, guest 4-20 s (n) | GPU ms/frame (busy) | main ms, on route |
|---|---|---|---|---|
| 1000 MHz | 50.39 (2) | 46.71 (2) | 13.90 (66 %) | 19.22 |
| 1100 MHz | 50.51 (1) | 47.16 (2) | 12.93 (58 %) | 19.18 |
| 1200 MHz | 49.74 (1) | 46.73 (4) | 12.15 (54 %) | 19.45 |
| 1400 MHz | 47.33 (1) | 44.79 (2) | 10.96 (49 %) | 20.49 |

**Recommendation: manual GPU clock 1100 MHz** (hd2: 1100-1200 are equal and best; with the light tiles 1000-1200 are
equal, 1100 keeps headroom for busier views). The player's 1400 MHz costs 5-7 % on the street now.
*Update 2026-11-26 (gc1, hd10; section 6, "GPU clock: manual vs auto on hd10"): 1100 is still the fastest at the Deck
preset 800p (auto -3.55 %, SE 0.38; 1400 -5.06 %); with GPU-heavy settings (the 1080p copy, the player's own) manual 1400
is best (+7 / +10 % over 1100) and auto equals it on the mean with more slow frames. **New bench standard from
2026-11-26: the GPU on auto** (the player's decision); the numbers above and all older ones are at manual clocks.*

**Light pass per 16x16 tile (2026-11-19, gpu2; uncommitted, work/bench/gpu2-lightcull.patch, exe work/port/gpu2l).**
The light pass (the game's SPU light job, done on the GPU) walked every light of the frame (83-129 on the street) for every
pixel: 5.05 ms. Now a pass over 4x4-pixel position boxes (288x180, 0.21 ms) and a tile pass (four fragments per 16x16
tile, 0.1 ms) keep, per tile, the lights whose sphere can reach the tile's (slightly widened) box, and the light shader
walks only those, in ascending order, with the original loop body; a light left out has outer radius < its distance to
every pixel of the tile, so the original's own `if (w <= 0) continue` skipped it there too. Same lights, same order, same
arithmetic: the same bytes. Light work per frame 5.05 -> ~0.75 ms (guest 4-20 s, backend passes at 1152x720 6.75 -> 2.13
ms). Check (`PS3RECOMP_VK_LIGHT_CULL=2`: every 60th light pass also rendered with the original shader, both read back and
compared byte for byte): street 81 checks, up to 129 lights, 67 M pixels, 0 bytes differ (the first, single-stage version:
96 checks, 80 M pixels, 0); plaza (exe work/port/gpu2l2 = gpu2l + target cleanup at shutdown) 55 checks, up to 102 lights,
46 M pixels, 0. End shots at noise level (street, on the route: light tiles vs hd2 3.5 / 4.3 / 9.3 % of pixels differ by >
24, hd2 vs hd2 8.5 / 8.8 % -- people walk; plaza, same spot: 0.7 / 1.4 % vs hd2 vs hd2 0.7 / 2.9 %; g2p-lt-4 stood a step
away from the others at the end, 28 % against every run, lighting the same).

| A/B, rotated rounds, `PS3_TB_FRAMESTEP_IDLE_US=2000`, 1200 MHz | hd2 | light tiles | change |
|---|---|---|---|
| Street, guest 4-20 s, 4 runs each (g2f): fps | 45.28 (sd 0.35) | 46.73 (sd 0.40) | +3.2 % |
| ... GPU ms/frame | 17.43 | 13.17 | -4.3 ms (-24 %) |
| ... main / RSX ms/frame | 20.27 / 18.52 | 19.54 / 18.27 | -0.7 / -0.3 |
| Street, full window, on-route runs: fps (n) | 47.97 (2) | 49.74 (1) | +3.7 % |
| ... GPU ms (busy), p99, frames > 33 ms per run | 17.27 (77 %), 28.2, 4.5 | 12.15 (54 %), 27.0, 3.0 | -5.1 ms |
| Plaza, on-route runs, 3 of 4 rounds (g2p): fps | 50.21 (sd 0.68) | 51.83 (sd 0.36) | +3.2 % |
| ... GPU ms (busy), main / RSX ms, p99, frames > 33 ms per run | 17.58 (80 %), 19.01 / 18.69, 24.1, 0.7 | 13.51 (60 %), 18.36 / 18.20, 23.1, 0 | -4.1 ms |
| Plaza, round 2 (both left the route onto the same path, 6,582 draws) | 56.65 fps, GPU 16.43 (89 %) | 60.82 fps, GPU 12.42 | +7.4 % |

Where the main thread limits, fps rises ~3 % (the CPU gets the power the GPU no longer draws: main -0.65..-0.7 ms); where
the GPU limited (plaza round 2) +7 %. The street's GPU frame at 1200 MHz is now ~12-13 ms, inside the 16.7 ms budget.
Off-route runs on matching paths agree (street path B 11.4 vs ~13.3 ms, path C 11.6 vs 13.8). Rule 1 (exact) by
construction and check; rule 2 GPU -24 % and fps up; rule 3 p99 and slow frames not worse (street 27.0 vs 28.2, plaza 23.1
vs 24.1); rule 4 `PS3RECOMP_VK_LIGHT_CULL=0` restores the original shader. Not committed (orchestrator); PGO: only
vk_eng_light_pass (cold) and vk_eng_shutdown changed.

**Goal set by the player (2026-11-18): stable 60 fps, including busy areas.** Budget at 60 fps: 16.7 ms per frame
for each single thread (the RSX thread is ~2.56 us per draw now, so 9,000 draws need ~1.6 us per draw, -35%), and
all CPU work per frame (now ~110 ms: main 18.7, RSX 19.5, SPU 71) has to fit the 4 cores / 8 threads under 15 W
(roughly -30%). GPU: 15.1 ms/frame at 1200 MHz on the plaza, also close to the 16.7 ms limit. New benchmark zone
wanted by the player: the busy street of their current save, walking to the cathedral (save snapshot
`<player>/work/pgo/bench-saves/gamedata3`, 17:54) -- built 2026-11-18 (`work/bench/detstreet.sh`, section 3; results
above: main-thread-bound at ~46 fps / 8,300 draws).

## 3. How to measure

* **The GPU profiler changes the present path (rx1, 2026-11-29).** Every bench script up to and including cp1's round
  (detstreet.sh, prm/prm-det.sh and so edge1/edge2-run.sh -> the dm1 / cq1 / an1 / fe1 / st1 sittings, gc1/run.sh,
  bx1/run.sh, cp1/run.sh) passes `PS3RECOMP_VK_GPU_PROF=1` for the GPU-busy numbers, and with the profiler on the
  Vulkan present takes the **synchronous** path: the RSX thread records postfx + the blit + the HUD and calls
  vkQueueSubmit / vkQueuePresentKHR itself (vk_present_async_ok). The player's game (no profiler) presents on the
  recording worker. Measured on cp1z under auto, quick street, 4 rounds (NOTES.md step 8): fps the same (async vs sync
  -0.14 %, SE 1.08), but the RSX thread's CPU -0.68 ms (SE 0.15) and its slot-swap fence wait 1.7-2.1 vs 1.2-1.4 ms a
  frame with the async present. So fps comparisons up to cp1 hold; RSX-thread CPU and fence-wait numbers are the sync
  path's. From rx1 on: headline runs without the profiler (rx1/run.sh `GPUPROF=0`), the profiler only in labelled
  GPU-busy rows. Before rx1's fix the variable turned the profiler on by its presence (`=0` was on too); now `=0` is off.

* `work/bench/detbench.sh <tag> [ENV=V ...]` -- the deterministic plaza run: `route-plazafs.pad` replayed on
  the frame-stepped guest clock (`PS3_TB_FRAMESTEP_US=33333`: the guest timebase moves exactly 1/30 s per
  flip once the route's anchor is reached; real time takes over after 100 ms without a flip so mftb
  deadlines cannot hang). Uses a copy of the player's `settings.ini` (`USERSET=0` = engine defaults), GPU
  1200 MHz during the run. Prints fps, per-thread CPU % (`budget.py`), GPU ms/frame
  (`PS3RECOMP_VK_GPU_PROF`), APU power. `EXE=<copy>` picks the binary.
* `work/bench/detab.sh <prefix> <runs> "label|ENV=V" ...` -- interleaved A/B; `EXE_<label>` per config.
  Prints ms/frame of the RSX and SPU sides (CPU% x 10 / fps) -- more precise than fps (+-1% within a
  batch). Flags `SUSPECT(cpu)` (SPU < 380%: something else used the CPU -- discard) and `SUSPECT(route)`
  (draws outside 7,300-8,100: the walk diverged, ~1 run in 7 -- discard; expected when a change cuts draws).
* `work/bench/detprof.sh <tag>` -- the same with `perf record` of the whole game (thread names in samples).
  Profile only fixed exe copies (`work/port/Infamous2Recomp.<tag>`): perf resolves symbols from the file.
* Job replays (exactness of SPU natives): `tools/jobreplay.sh <jobrec dir> <exe> 1 [K=V]`, recordings in
  `<player>/native/recordings/rec-210-218`, `rec-220-211-208`, `rec-223`. `PS3_JOBREPLAY_REPEAT=N` for
  timing (replay times are dominated by the harness: compare natives on/off, not absolute).
* Live checks: `J218_CHECK=1` (blend vs lifted), `J218CLIP_CHECK`, `J210_CHECK`, `J220_CHECK`.
* Job 204 switches: `PS3RECOMP_NATIVE_J204=0` (all off), `J204_TYPES=<mask>` (types the native takes, default
  0xF; 0x5 = only 0 and 2 as before), `PS3RECOMP_J204_BREAK=1/2` (checker self-test), `PS3_JOBREPLAY_FULLPUT=1`
  (replay compares whole 4096-byte command blocks).
* Statistics switches: `PS3_JOBSTAT=1` (per-job time), `PS3_SPU_DMASTAT=<s>` (DMA per job overlay) with
  `PS3_SPU_DMASTAT_OVL=<id>` (that job's DMA sites), `J204_STATS=<n>` (declines by reason + native cycles),
  `J218_STATS`, `J210_STATS`, `PS3RECOMP_ENG_PASSSTATS`, `PS3RECOMP_VK_CALLSTATS`.
* Causal test: `PS3_DBG_FLIP_DELAY_US` / `PS3_DBG_PRESENT_DELAY_US` add a busy wait per frame to the main /
  graphics thread; fps unchanged = that thread has slack.
* Build (dev tree D, player tree E for the toolchain; ~4-5 min; `--only compile` for engine changes,
  `--only spu,jobs,compile` after natives / natives.txt; errors: `python3 -I tools/build_errors.py
  work/logs/compile-build-engavx2.log`):

      distrobox enter infamous2-build -- env PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
        PORT_LLVM="$E/tools-cache/llvm" PORT_CMAKE="$E/tools-cache/cmake/bin/cmake" \
        PORT_NINJA="$E/tools-cache/ninja/ninja" PORT_SDL2_DIR="$E/deps/sdl2-cmake" \
        PORT_PGO="use:$E/work/pgo/mg2r-module.profdata" PORT_ENGINE_PGO="use:$E/work/pgo/mg2r-engine.profdata" \
        PORT_JOBS=3 PORT_LIFT_JOBS=2 \
        PORT_BUILD="$D/work/port/build-<name>" PORT_ENGINE_BUILD="$D/work/port/build-<name>-eng" \
        PORT_C_EXTRA="-march=znver2 -ffp-contract=off" \
        bash -c "cd '$D' && '$D/work/venv/bin/python' -I tools/rebuild.py --from port --only compile"

  (PORT_ENGINE_BUILD: the compile step builds the engine there, default work/port/build -- never leave it unset.
  The current profiles are mg2r (2026-11-19, below); mg1r = the installed mgPr's.)

  Then copy the engine exe AND `libInfamous2Game.so` (side by side) to `work/port/<tag>/` before benchmarking or
  profiling. Since the merge (1f22354): `PORT_PGO` = the game module, `PORT_ENGINE_PGO` = the engine (deck3.profdata
  is for the old single exe; before 1f22354 the build dir was build-engavx2 with `PORT_PGO=use:deck3.profdata`).
  `--from port` skips the inputs step, which would copy onto `work/EBOOT.elf` (a symlink into the player's tree).
  Profile warnings: engine `work/logs/compile-<builddir>.log`, module `<build>/module-obj/compile.log`
  ("PGO: N function(s) changed since the profile"; `work/bench/pgowarn.py <log>` lists them with their discarded
  counts).
* PGO profiles (`E/work/pgo`; module + engine file per name; never overwrite one, a retrain gets a new name):
  * **mg23r** (2026-12-10, agent cz5; the hd17 build hd17c on deck-v064 b64c3b9) = mg23 training x5 + `deck.profdata` x2 (read
    only), in **D/work/pgo-edge17** (a new real dir). mg22's recipe and runs (work/bench/cz5/chain-train.sh, pgotrain-mg23.sh,
    pgomerge-mg23.sh; instrumented build build-pgogen23 seeded from build-hd16c; sandbox D/work/sandbox/cz5, no network).
    mg23w (engine only, plaza / street x3): tried, not taken.
  * **mg22r** (2026-12-09, agent cz4; the hd16 candidate hd16c on deck-v064 = v0.6.4 merged with edge-gpu) = mg22
    training x5 + `deck.profdata` x2 (read only), in **D/work/pgo-edge16** (a new real dir; E/work/pgo untouched). mg21's six
    runs (work/bench/cz4/chain-train.sh, pgotrain-mg22.sh, pgomerge-mg22.sh) on the instrumented build build-pgogen22, made
    with work/bench/mg64/build.sh (SDL3 from D/deps). New for a v0.6.4-based build: every training run also gets
    `PS3_DISCORD=0 PS3_UPDATE_CHECK=0` and its own sandbox (XDG_CONFIG_HOME / XDG_CACHE_HOME / PS3RECOMP_VK_SHADER_CACHE
    in D/work/sandbox/cz4). mg22w (engine only) = mg22r with the plaza and street runs x3 more: tried, not taken.
  * **mg5r** (2026-11-20, agent hd5; the hd5 candidate hd5c) = mg5 training x5 + `deck.profdata` x2, as mg3r. mg5 = mg3's
    six runs (work/bench/pgotrain-mg5.sh: RUNENV = `PS3_NATIVE_JOBS_PRIO=1 PS3RECOMP_ENG_R8=3` in every run) on the
    instrumented build pgogen5 with the store lift (HEAD 1ffe5c6 + rebuild_win.py's Linux default); raws train-mg5. With
    the store lift every lifted function with a store has a new CFG hash: deck.profdata's records for them match nothing
    (the training alone trains them). mg3r = hd4's (2026-11-19, agent mg3: the same recipe on 2335d44).
  * **mg2r** (2026-11-19, agent pgo2; hd2) = mg2 training x5 + `deck.profdata` (old real play) x2. Training mix (6 runs,
    one each, instrumented HEAD 3d974be, the player's 17:42 settings snapshot `zone2/settings-player-20261118.ini` =
    16:10 so the short tail runs, sandbox env + 4 pool threads + play.sh's Deck env): spot 2 spin (bench-move.steps,
    gamedata2), spot 1 standing (bench.steps, gamedata), video A and video B routes (video.steps, gamedata2, HUD on,
    60 fps cap as vidrun.sh), the plaza walk (bench-plaza.steps, gamedata2; these 5 on the real clock = mg1's routes)
    and **the street** (zone2/bench-street.steps + route-street.pad, zone2/gamedata3, frame-stepped clock as
    detstreet.sh). The 5:2 weights keep the training's share of mg1r's merged counts (module 9.8 %, engine 17.9 %)
    with the 24 % larger training (llvm-profdata weights are integers). mg2 = the training alone (weight 1).
  * mg1r (2026-11-18; mgPr, hd1) = mg1 training (the first 5 routes, short tail off) x3 + deck.profdata x1.
  * Retrain: instrumented build (`PORT_PGO=gen PORT_ENGINE_PGO=gen`, its own PORT_BUILD / PORT_ENGINE_BUILD, e.g.
    work/port/build-pgogen2{,-eng}), then `work/bench/pgotrain-mg2.sh` (runs through zrun.sh = the dev tree's
    linux_run.py: recordings in D/native/recordings, only the raws go to `E/work/pgo/train-<name>`;
    `LLVM_PROFILE_FILE=<dir>/<run>-%p-%m.profraw` = one raw per binary per run, written at the clean exit of the
    steps' close; ONLY=<runs> for a subset), merge with `REAL=5 REALW=2 work/bench/pgomerge-mg2.sh <name> <train dir>`
    (training weight / real-play weight; without REAL = training only). Checks: `work/bench/pgoana.py counts
    <profdata> <name substr>...` (a function's records and counts), `pgoana.py gain <train> <merged>` (what real play
    adds), `pgoana.py cold <old> <new>` (what the new profile warms up); after the use build pgowarn.py on both logs
    (expected: module 0, engine 1 = `main`, the gen build's dump code).
* Running a merged build (engine + module): `GLIBC_TUNABLES=glibc.rtld.optional_static_tls=1048576
  PS3_STATIC_TLS_RETRY=1` (else it re-execs and shows up as "exe", invisible to `pgrep -x Infamous2Recomp`, budget.py
  and the lock checks), `PS3_NATIVE_JOBS_THREADS=4` (play.sh sets both; the exe default is 2), and for benchmarks the
  sandbox env (`<merge tree>/work/bench/mgenv.txt`: `PS3RECOMP_VK_SHADER_CACHE`, `XDG_CONFIG_HOME`, `XDG_CACHE_HOME`)
  so dev builds never write the player's config or the shared shader cache. Bench copies that do all this:
  `<merge tree>/work/bench/detab-m.sh`, `ab4.sh`, `stand.sh` (real-clock standing run), `valP.sh` (all replays).
  Dev-tree copies that write nothing into the player's tree (2026-11-19, pgo2): `work/bench/stand2.sh <tag> <s>`
  (`EXE=<exe dir>`; the standing run on the real clock, the player's settings snapshot with its 60 fps cap, spot 2,
  recording in D/native/recordings, 5-minute buckets by standbuckets.py) and `work/bench/valP2.sh <exe> <tag>` (the
  replay set on D/native/recordings/rp-* = symlinks to the player's .jrec files, so replay_report / stderr logs stay in
  D; PS3_GAMEDATA_ROOT pointed at the sandbox).
  Fast builds leave the det route more often (5 of 14 PGO runs at the house wall near Hank's at anchor+5-7 s; the
  > 50 ms frames of those runs come after the divergence): run more rounds and discard by draws.
* Frame-stepped clock, timed waits (2026-11-18, main1): `PS3_TB_FRAMESTEP_IDLE_US=<us>` (default 0 = off; only with
  `PS3_TB_FRAMESTEP_US`) -- the flipping thread's clock-polling sleeps (usleep calls < 1 ms apart in one frame, with
  mftb reads right after them: 8+ polls) see real time once they last longer than <us>, from the start of the polls. It
  removes the street bench's fixed ~120 ms frames (the game's timed wait 0xB1388 could only end by the 100 ms stall
  rule). A wait on another thread (0x13ACE8's wait for the RSX sleeps without reading the clock) and every other thread
  keep the stepped clock. Not used by detstreet.sh yet (results would not compare with older batches): pass it as an
  env (`... PS3_TB_FRAMESTEP_IDLE_US=2000`) to both sides of an A/B, on builds that have it (m1p and later).
* Main-thread job timeline (2026-11-18, main1; patch work/bench/main1-diag.patch + main1-diag-dlogic.patch, not in the
  tree): PS3_FTRACE kinds 20 (every wait of a waiter: hook, slot, the needed jobs queued / running / unclaimed at its
  start, the manager's module, the target), 21 (every job run: pool thread or helping waiter, module, source), 22 (the
  world tick's re-poll passes), 23 (the 100 ms stall rule fired: thread, guest lr). Run with
  `PS3_FTRACE=28:85:<rec>/ftrace.txt PS3_FTRACE_KINDS=1,2,5,7,8,9,10,12,16,17,20,21,22,23 PS3_FTRACE_CAP=16000000`
  (overrides linux_run.py's), then `work/bench/main1-ftana.py <rec> <t_lo_ms> <t_hi_ms>` (per-frame waits, runs, pool),
  `main1-ftmatch.py` (each wait -> the module of the job it ended on), `main1-ftframe.py <rec> <frame>` (one frame).
* rwlock callers: `LD_PRELOAD=work/bench/main1-rwshim.so RWSHIM_OUT=<rec>/rwshim` (build main1-rwshim.c in the
  distrobox: `gcc -O2 -fPIC -shared -o main1-rwshim.so main1-rwshim.c -ldl -lpthread`), then `main1-rwana.py <rec>
  <k_lo> <k_hi> <frames>` (dump k = 5 s steps since start).
* Codegen: `main1-cgana.py <perf.data> <module .so> [n]` (hot instructions of the top n lifted functions by class),
  `main1-cghot.py <perf.data> <so> <guest addr>` (one function's hottest instructions in context).
* Shell pitfall: never `pkill -f` / `pgrep -f` a pattern that also appears in the waiting command itself
  (it matches its own shell). Wait on a file's line count instead.
* Merged builds in the dev tree (2026-11-18, rsx1): `work/bench/abx.sh <rounds> "<label>=<exe dir>[|ENV=V ...]" ...`
  (sandbox env work/bench/mgenv.txt -> D/work/sandbox, 4 pool threads, per-label env; recordings `$PREFIX-<label>-<n>`;
  waits while the orchestrator's game.lock exists), `detprof-mg.sh` (PMODE=all whole game, PMODE=rsxcg the RSX thread
  with DWARF stacks; perf 7.1.4's libdw unwinder fails on most samples here: use inline chains via llvm-symbolizer),
  `abtable.py` with `DROPCPU=""`. Always pass EXE / an exe dir: detbench / abrun default to the player's install.
  `--only engine` builds into PORT_ENGINE_BUILD (default work/port/build, not PORT_BUILD): set it per build dir.
  The det bench copies the player's current settings.ini: when the player changes settings, compare only within a batch.
* Street det bench (zone 2, 2026-11-18; merged builds only): `work/bench/detstreet.sh <tag> [ENV=V ...]` with
  `EXE=<exe dir>` (required). Save `work/bench/zone2/gamedata3` (copy of `<player>/work/pgo/bench-saves/gamedata3`):
  at boot the game's ListAutoLoad takes the slot with the newest PARAM.SFO (cellSaveData.c save_mtime), here `_0`
  "(Autosave) 8. Bomb Scare" = the player's street; to load another slot, `touch` its PARAM.SFO in a copy. Route
  `zone2/route-street.pad` (the player picked it from test z2t2): stand 4 s, left stick half forward to guest 84 s.
  At normal speed Cole jogs down the tram tracks, crosses the junction to the cathedral grounds and ends against the
  stone balustrade by the cathedral steps (~8,300 draws; z2t2's turn to the pub only happened under build load).
  Measured over GUEST 10..85 s (`zstat.py`: frames = the ftrace PRESENT spans after the route start, so every build is
  measured over the same frames of the walk; a real-time window would cover a different stretch per build), CPU per
  thread from `zsample.py` (0.5 s samples), GPU from `PS3RECOMP_VK_GPU_PROF`, power from sysfs. Recordings in
  `D/native/recordings` (`zrun.sh` runs the dev tree's linux_run.py: nothing is written in the player's tree).
  Route check (SUSPECT(route)): 10 guest-s draw segments vs `zone2/ref-segments-street.txt` (5 %), end shot vs
  `zone2/ref-end-street.png` (30 % of pixels), median 7,600-9,400. All runs agree to guest ~20 s; at the tram junction
  hd1 left the route in 5 of 9 runs, mgPr in 2 of 9: plan ~2x the rounds and discard. SUSPECT(input) = someone opened
  the in-game menu during the run (the HUD gets turned on): discard. The ~120 ms frames at guest 8 / 10 / 16-17 s are a
  frame-stepped-clock artifact (a guest wait for time inside a frame ends only by the 100 ms stall rule; the real
  clock shows none). Interleaved A/B: `PREFIX=<p> work/bench/abstreet.sh <rounds> "a=<exe dir>[|ENV=V ...]" "b=..."`,
  table `python3 work/bench/ztable.py <output>` (`work/bench/abrot.sh` = the same with the label order rotated every
  round); `ZONE=plaza` = the old det plaza on the same tooling (guest 16..100 s),
  `ZONE=street2` = a steadier variant (walk to guest 16 s, then stand + camera pans; ~41.7 fps, 1 of 6 off-route; not
  the player's pick). `work/bench/zprof.sh` = the same + perf of one thread (`PTHREAD=main|rsx|all`). Never build,
  profile-analyse or run anything heavy while a game run is going: it skews the run.
* PGO-safe edits: a change to a function's control flow (a branch, a loop, a select) drops its profile; small static
  functions are inlined into their callers before instrumentation, so e.g. any edit of dl_scan / eng_ic_probe changes
  sink_end_body's hash (the build prints "PGO: N function(s) changed"). New work in a `noinline` function called from
  the hot code keeps the caller's hash (a direct call adds no edge).

* GPU per pass (2026-11-19, gpu2): `PS3RECOMP_VK_GPU_PROF=2` in a build with work/bench/gpu2-prof.patch (measurement only:
  it touches sink_end_body, so its PGO profile goes stale) labels every timestamp interval: an engine pass by colour target
  0 / target count / depth (backend handles, formats and the guest addresses the engine bound them at), a backend pass by
  its kind (light, lfx_* = SSAO, zr32 / zrgba_d = depth copies / decodes, the light tiles), the postfx (`post`) apart from
  the window blit, with draws per frame. `work/bench/gpu2pass.py <rec> <g1> <g2>` sums the summaries over a guest window
  (also works on `=1` runs, by size only). `PS3RECOMP_VK_GPU_PROF_DUMP=1` dumps one batch's raw intervals with the commands
  in each (copies, clears, barriers, draws). `PS3_RSX_STATS=10` prints the barrier counts.
* Settings / clock batches (gpu2): `work/bench/gpu2rot.sh` = abrot.sh + `GPUCLK=<MHz>` per label (to detstreet.sh, which
  sets and restores the manual clock) + `COMMON="ENV=V ..."` for every label; `gpu2rot2.sh` also waits between runs while
  `<scratchpad>/gpu2.pause` exists (pause for builds / analysis without stopping the batch). `work/bench/gpu2table.py
  <batch .out> ... -s [-l labels]`: per label, the full window on the clean runs and (with -s) guest 4-20 s on every run
  (SUSPECT(input) runs dropped from both) -- the street's shared stretch, usable when half the runs leave the route.
  Killing a batch script mid-run kills its run (bash runs the TERM trap at once): use the pause file instead.
* Job internals (2026-11-19, m13): `PS3_NATIVE_JOBS_STATS=5` (cheap, runner lines every 5 s: per-module jobs/s and us/job
  live) and `work/bench/m13-jobstats.py <prefix> <labels>` (their means per A/B label over the walk); recordings of 400
  street jobs each of 213 / 216 in D/native/recordings/m13rec-213, m13rec-216 (`work/bench/m13-rec.sh`: PS3_JOBREC_MOD=213,216
  MAX=400 EVERY=11 GAP_MS=20 AFTER=40); `work/bench/m13-repprof.sh <jrec dir> <exe> <out.data>` = perf of a 1-thread replay
  with REPEAT (the job's functions without the live noise; jr_* = the harness, ~45 % of the samples);
  `work/bench/m13-burst.py <rec> <frame> <n>` = one frame's jobs by manager slot and kick index with the main thread's
  waits and their targets (from main1-ftana.py's ftana.pkl); `work/bench/m13-symmod.py` sums a `perf report --sort comm,sym`
  by thread group and job module. Replay timing: interleave the configs and take the second pass (the first run after a
  build is cold: 362 vs 317 us on the same binary).
* Light pass check (gpu2): `PS3RECOMP_VK_LIGHT_CULL=2` renders the original light shader too every 60th light pass, reads
  both outputs back and compares them byte for byte (`[light-cull] check` lines; the run is slow, only for exactness).

* Slow guest stores (2026-11-19, mt2): `PS3_STSTAT=<s>` in an engine built with work/bench/m2-diag.patch (diagnostic, not in
  the tree; exe work/port/mt2d = HEAD + it) counts every out-of-line lifted store (ppu_lean_st<N>) of the main thread by page
  and line (marked or not, held by another agent at that moment or not), other threads in total, and every reservation per
  line by kind (PPU lwarx / SPU getllar); a dump every <s> s in stderr.log (`[ststat]` lines: totals, top 30 pages with
  their page byte and marked lines, top 30 marked lines with their reservation rates).
* Power and clocks without root (2026-11-19, mt2): the SMU's metrics table `/sys/class/drm/card0/device/gpu_metrics` (v2.4,
  168 bytes, world-readable) has socket / CPU / SoC / GFX power (u16 mW at 0x28), the four cores' power (0x30) and current
  clocks (0x58, MHz), GFX clock (0x4C). `work/bench/mt2-power.py <rec> [delay] [dur]` samples it at 20 Hz from anchor+delay
  for dur s into <rec>/power.tsv and (unless PERF=0) runs `perf stat --per-thread -e cycles:u,instructions:u,task-clock`
  on the game for the same window (perf_event_paranoid 2 allows it for our own process); `mt2-powwatch.sh <prefix>` starts
  it (PERF=0) for every new recording of a batch; `mt2-powsum.py <rec>...` prints the means and, per thread group, the
  effective clock (user cycles / task-clock) and IPC. Settable without root: nothing per core (cpufreq / amd-pstate files
  are root-only); system-wide through steamosctl (D-Bus): CPU governor (powersave / performance = EPP balance_performance /
  performance), boost, TDP limit (3-15 W, 15 = max), CPU scheduler (none / lavd), GPU clock / performance level.
* v0.6.3 merge round (2026-11-19, mg3; section 7): `work/bench/mg3batches.sh F|A|P|S` (the round's batches; mg3rot.sh =
  gpu2rot2.sh with the EPP logged per run, pause file `<scratchpad>/mg3.pause`), `mg3-watch.sh <prefix>` (per run:
  mt2-power.py PERF=0 + `mg3-padcpu.py` = CPU ms/s and context switches per thread name, anchor+12..52 s),
  `mg3-labelsum.py <prefix> <labels>` (their means per label), `mg3table.py` (gpu2table.py + SE, and p99 / > 33 ms for
  guest 4-20 s), `mg3build.sh <name> <module pgo> <engine pgo> <rebuild args>` (the build command above, waits for the
  game lock), `pgotrain-mg3.sh`. SDL pads in a bench: `PS3_PAD_SDL=1` (linux_run.py sets 0); on this Deck SDL then opens
  the physical controller through HIDAPI ("Steam Deck Controller", 28de:1205) and the game's rumble really vibrates it.
  The sdl2-compat race outside the game: `mg3-sdlrace.c` (LOCK=0/1/2, HOTPLUG=n) with `mg3-sdlrace.sh <out> <bin> <runs>`.
  Upstream's own tests that run here: `tests/jobrunner/test_jobrunner.py` (distrobox, PATH with E's LLVM; `--runner
  <file> --expect-broken` for an old runner), engine/libs/input/tests/test_pad_thread.c / test_pad_hotplug.c (need stubs
  for SDL_GetVersion and our frame-step clock hooks on Linux).

### How to measure (fast) (2026-11-19, agent ft1; NOTES.md "faster testing (agent ft1)")

Triage only: a change that passes these still gets the full gate (street + plaza A/B with >= 4 clean rounds, the standing
run, the job replays) before an install. All tools in work/bench; the engine side is bench only and off by default.
What to use: a switch-only question -> one in-run run (`liveab.sh`, 3-4 min) for its mechanism (clock, power, GPU, thread
ms: precise) and big fps effects (>= 2-3 %), or `abseq.sh` on quick street runs (3 pairs = 7 min for >= 2.5-3 %, up to 8
pairs = 18 min); a code change -> `ft1build.sh` (seconds when no lift input changed), the counters' reject-only filter
(4 + 4 quick counter runs, 9 min), then `abseq.sh`; the full A/B -> street runs with the steering (every run on the route:
no discarded rounds) in rotated pairs with the early-stopping rules. Small effects (0.5-1 % fps) stay expensive: the
content noise (the crowd) is ~1 % per run whichever way it is measured.

**The HUD is on in every test run since 2026-11-19 19:30** (the player's request: linux_run.py's default, zrun.sh /
stand2.sh; HUD=0 turns it off). Both sides of an A/B always share the HUD state; never compare a batch of before with one
of after. Measured: HUD off vs on, in-run (street-still, 12 pairs): fps +0.5 % (SE 1.2), RSX thread -0.25 ms (SE 0.16),
GPU 0.0 ms, power equal: below the noise. Its CPU line has no sampler on Linux (nothing to switch off).

* **The A/B inside one game run** (`PS3_LIVEAB`, runtime/diag/ps3_liveab.c): `EXE=<exe dir> work/bench/liveab.sh <tag>
  <scene> "<switch>=<a>|<b>;block=300f;settle=60f;blocks=24" [ENV=V ...]` -- one run (~3-4 min) flips the switch in blocks
  (order abba) and prints per block fps, CPU ms per frame per thread group, GPU ms, the SMU's power and clock; then
  `work/bench/liveab.py <rec>... [--cross]` = paired differences with SE. Scenes: `spot2-still` (plaza save, standing,
  ~64 fps; use start=1050f), `street-still` (street save, walk 16 s, stand), `street-pan`, `street-walk` / `street-walk2`
  (the det route / route v2; content changes along the walk, so pair two runs of opposite phase: `first=b` + `--cross`).
  Switches: PS3RECOMP_VK_LIGHT_CULL, PS3_PAD_THREAD_US, PS3_CPU_PLACE_MAIN (re-pins at the flip), PS3_DBG_FLIP_DELAY_US,
  PS3_DBG_PRESENT_DELAY_US, PS3_JOBDELAY_US, PS3_OVERLAY_HUD, `null` (A/A). New switches: read through g_ps3_lab[] (a site
  that caches its env value keeps the cache and takes the override when it is >= 0). Settle: power split < 0.5 s, clock
  < 1 s, fps ~1.5 s after a flip (trace=1, liveabtrace.py): settle=60f is enough.
  * Validation: light tiles on vs off +4.7..+6.0 % on the still street (GPU -5.2 ms, clock +120-130 MHz, main -1.0..-1.3 ms;
    SE 1.1-1.2 % per run), +5.7 % at spot 2 (SE 0.65, one 2.9 min run); reference +3.2 % on the street WALK (GPU -4.3 ms):
    same sign and mechanism, larger in the standing views (their light pass costs more). PS3_CPU_PLACE_MAIN=cpu: NOT
    reproduced (spot 2 -0.02 % SE 0.41, still street +0.48 % SE 0.60, two runs each; reference -1.0 % walk guest 4-20 s at
    1.7 SE, -2.1 % full window). Controller thread 4 ms vs 1 ms (PS3_PAD_SDL=1): +2.2 % (SE 1.0), ps3-pad's group -0.47
    ms/frame; reference +1.4 % (1.9 SE): agrees. Each of these: one run of 3-4.4 min (the reference A/Bs: 20-40 min). On
    the WALK (street-walk, 4 runs crossover, blocks of 8 guest s): light tiles +1.25 % (SE ~1) over guest 4-20 s (the
    unsteered route split after that), reference +3.2 %: same sign, ~2 SE low.
  * Noise (A/A): pair sd 3.1 % fps at spot 2, 4.9 % on the still street (300-frame blocks): the content (the crowd) differs
    from block to block, so the fps SE per run is ~0.9 % (spot 2) / ~1.4 % (street) -- no better per minute than between
    runs. The mechanism metrics are precise in one run: clock SE 5-8 MHz, power 0.03-0.05 W, GPU 0.05-0.1 ms, thread ms
    0.1-0.27 ms. Use it for (a) big effects (>= 2-3 %: one run), (b) power / clock / GPU / thread-time questions (one run),
    (c) causal delays (below). It cannot settle 0.5-1 % fps questions in 10 minutes; nothing here can (see the counters).
  * Limits: the effect is the scene's (standing views differ from the walk); a switch must be safe to flip at any frame;
    effects that need seconds to build up (caches, pools) need longer blocks and settles.
* **Causal delay per job** (`PS3_JOBDELAY=<module>:<us>[:all|main|pool][:mwait|spin]`, wws_runner.c; default off): every job
  of that module takes <us> longer before its completion is published; `mwait` = MONITORX/MWAITX with a TSC timeout (user
  mode on Zen 2: the thread waits in C0 without drawing power), `spin` = PAUSE. Flip it in-run with
  `PS3_LIVEAB="PS3_JOBDELAY_US=0|<us>;..."`; the block lines carry `ev` = delays per frame. Validation on job 218: pool
  only, 100 us (spot 2, ~16 delays a frame = +1.6 ms of burst time): frame +0.30 ms (fps -1.9 %, SE 0.7) = 0.19 ms per ms,
  the rule of thumb's 0.2 (here without the power part). Main only, 200 us x 3.9 a frame (= 0.78 ms of the main thread's
  own 218 time, street-still): frame +0.12 ms (SE 0.18, mwait) / -0.08 ms (SE 0.27, spin): NOT one to one -- the main
  thread's 218 runs sit inside its waits for the anim burst (it helps while it waits), so they cost like burst work.
* **More causal delays and the job timeline** (2026-11-20, agent sz1; uncommitted, patch work/bench/sz1-hooks.patch; NOTES.md
  "sizing (agent sz1)"): `PS3_DBG_FLIP_DELAY_KIND=mwait` (the flip delay as MWAITX; it runs on the main thread),
  `PS3_DBG_DRAW_DELAY_NS` (per guest draw, RSX thread), `PS3_DBG_DMA_DELAY_NS` (per SPU MFC command, every thread),
  `PS3_KICKDELAY=<mgr>:<us>:after` (the main thread after each flush of one manager), `PS3_LAB_GPUCLK` (the GPU clock flipped
  in-run through work/bench/sz1-gpuclk.sh), `PS3_NATIVE_JOBS_STICKY` / `PS3_JOBS_PRIO=221` live (since s1: `PS3_NATIVE_JOBS_PRIO=0|1|2`, the runner's priority classes; the prototype is gone); work/bench/sz1-fms.py = the
  paired frame-ms difference and the sensitivity. MWAITX wakes ~0.4 us late (a 25-100 ns request takes ~420 ns; use
  `_KIND=spin` below ~1 us) and leaves the core to the SMT sibling without drawing power, so MWAITX slow-downs look cheaper
  than real work. The diag engine (`CEXTRA=-DSZ1_DIAG work/bench/sz1build.sh`) adds ftrace kinds 21 (every job run with its
  queue latency), 20 (waits), 24 (every claim: who kicked which jobs), 25 (pool sleeps); work/bench/sz1-tl.py / sz1-tl2.py /
  sz1-chain.py read them (the typical frame in 1 ms bins, the waits by the job that ended them, chains).
* **Quick street run** (`ZONE=streetq detstreet.sh`, bench-street-quick.steps): the street route only to real 30 s after
  the mark, measured over guest 4-20 s (the stretch every run walks: no run leaves the route): ~68 s a run instead of
  ~142 s. Per-run sd ~0.9 % fps.
* **The street route's split (item 5)**: at guest ~17-19 s Cole passes the cathedral gate's round stone pillar with a
  margin of a few degrees of heading; he moves relative to the follow camera, whose heading differs a little from run to
  run (the guest's own run-to-run variation; no long frames before the gate), so he either passes it (on to the cathedral
  balustrade, ~8,200 draws) or runs into it / onto other walls. Open-loop nudges (route v2, v3) did not reproduce the path
  (v2: 9 of 10 runs on ONE path, but into a wall by the steps: 5,600-6,250 draws). **Fix: closed-loop steering**
  (`PS3_PAD_STEER=00A93440:<absolute path of work/bench/zone2/steer-ref2.txt>:160:6000:19500`, cellPad.c, bench only; the
  game opens the file from its recording folder, so the path must be absolute): the street's copy of
  the player position (guest 0x00A93440 = (x, y, height, 1) in cm on this save; live until guest ~20 s, when Cole leaves
  the street) is steered toward the recorded path of an on-route run (steer-ref2.txt, made with `PS3_PAD_STEER_REC=
  00A93440:<file>`) 600 ms ahead: **11 of 11 runs on the old route's path** (ft1-st1..11: draws per segment guest 20-30 /
  30-40 s 8,114-8,287 / 8,071-8,282 vs the route's reference 8,241 / 8,218; shots at real 30 s vs the reference end shot
  7.6-8.6 % of pixels differ, on-route runs of the old route 9.9-15.2 %; the unsteered route: 3 of 4 here, ~50 % over the
  earlier batches). Timing A/B with it over the full window (light tiles off vs on, 8 rotated pairs, 16 of 16 runs on the
  route, 38 min): -3.79 % (SE 1.27; INCONCLUSIVE by 0.02 SE), reference +3.7 % for tiles; the full window's pair sd 3.6 %
  (the crowd at the balustrade) vs 1.4-2.5 % over guest 4-20 s. Pass it to every street run (`detstreet.sh <tag> PS3_PAD_STEER=...`;
  both sides of an A/B). Another save, another route or a game build that moves the heap needs the address found again
  (PS3RECOMP_ENG_MEMSNAP dumps + work/bench/ft1-posfind.py, NOTES) and a new reference run.
* **Early stopping** (`work/bench/abseq.sh "a=<exe>[|ENV..]" "b=<exe>[|ENV..]"`, rules in abseq.py, fixed): rotated pairs
  of quick street runs (AB, BA, ...), d = fps B/A - 1 over guest 4-20 s; from pair 3: ACCEPT at >= +3 SE, REJECT at <= -3
  SE, NO EFFECT when the 95 % interval sits inside +-0.5 %, at 8 pairs INCONCLUSIVE; SE = max(sd, 1.2 %)/sqrt(n) (the
  floor: two lucky pairs cannot fake a small SE). Live: light tiles off vs on REJECT at pair 3 (-2.09 %, SE 0.69) in 6.8
  min (reference +3.2 %). Replayed on old batches (`abseq.py replay <batch .out> <a> <b>`): light tiles street (g2f) ACCEPT at
  pair 3, plaza (g2p) at pair 4; PLACE_MAIN (m7s, -1.0 %), mg3r vs hd3 (mg3s), the controller period (mg3f, +1.4 %), M2
  (m2s), 216 (m13s): all INCONCLUSIVE at 8 pairs (or their 4-6), as their verdicts were "within noise". With between-run
  noise (pair sd 1.4-2.5 %) NO EFFECT within +-0.5 % is out of reach (it needs SE <= 0.2 %: ~40-150 pairs).
* **Work counters** (`work/bench/ctrstreet.sh <tag>` = quick street run + ctr.py: perf stat per thread, cycles:u /
  instructions:u / task-clock in 0.5 s intervals, and the SMU's power; `ctrsum.py <rec>... [-g g1:g2] [--noise]` per frame
  and thread group over the guest window). Noise (4 runs of one binary, guest 4-20 s; sd per run): cycles per frame main
  1.0 %, RSX 0.6 %, pool 1.3 %, SPU threads 0.6 %, other 1.0 %; instructions 0.8-1.4 %; socket power 0.12 W (0.8 %), CPU
  0.04 W, GFX 0.08 W, clock 27 MHz; fps 0.9 %. **Rule (reject-only):** with n runs a side, a group "moves" when its
  cycles per frame (or a power figure) differ by more than 2 x sd x sqrt(2/n) (n = 4: 1.4 x sd); reject a code change only
  when NO group's cycles and no power figure move. Changes to scheduling, placement or waiting skip the filter (they
  change fps without changing work). perf costs ~1-2 % fps while attached: compare counter runs only with counter runs. **Limit found by j218 (2026-11-19):** a job-side saving does not show in the pool's cycles: below saturation the pool threads spin (ready_pop) when out of work and cycles:u counts the spin (218 -8.6 % per job = ~1.5 ms/frame less job CPU, pool cycles -0.2 %); for job natives read the runner's us per job (`PS3_NATIVE_JOBS_STATS=5`) instead.
* **Builds**: `work/bench/ft1build.sh <name> <module pgo> <engine pgo> --from port` = mg3build.sh + PORT_LIFT_REUSE=1 (a lift
  step whose inputs did not change is skipped; byte-identical lift outputs keep their old times), `SEED=<build dir>` starts
  a new module dir as a copy (only what changed compiles). Two fixes in tools/rebuild_win.py: on Linux the lifted files'
  old times were given back only AFTER the module compile (so every re-lift compiled all 132 module TUs, twice); the five
  patched port files were rewritten on every build (now only when their bytes change). Measured (PGO use, 4 jobs): nothing
  changed 1 s; one native changed 2 s (1 TU); an engine file changed 2 s; a fresh engine dir 32 s; a re-lift (lifter /
  natives.txt / rebuild_win.py change) ppu 381 s + SPU/jobs 40 s, then only the changed files compile; the whole module
  from scratch 411 s. Byte checks: a reverted incremental build == a full compile of the same tree (module .so identical;
  engine identical); a fresh engine dir differs from an incremental one only in .debug_* (the build dir's path). No
  compiler cache in the build container (none installed; not added).

* **RSX thread tools** (2026-11-20, agent r2; NOTES.md "R2 graphics thread"): `work/bench/r2-stats.sh <tag> <exe dir>
  [ENV=V ...]` = one quick street run (steered, PRIO 1) with the RSX counters on ([delta] / [delta-cost] per draw path,
  [merge], [vk calls], [track-c]; add `PS3RECOMP_ENG_DELTA_STATS=2` for the per-stage split, ~0.3 us a draw of its own);
  `PTHREAD=rsx PSTART=3 PSECS=10 ZONE=streetq work/bench/zprof.sh` + `work/bench/r2-inl.py <perf.data> <exe> [n]` (samples
  symbolised with their inline chains by E's llvm-symbolizer: by file, innermost function, outer -> first inlined, line)
  + `work/bench/r2-cat.py` (categories); RADV / libc by FDE range: work/bench/r2-fde/fdegroup.py with rsx1's FDE maps (radv-fde.txt, libc-fde.txt, vkep.txt = entry points)
  (same RADV .so since Oct 15). `PS3RECOMP_VK_MULTIDRAW=3` = the multi-draw replay check (section 4); `=9` = sizing of
  "constants by draw index" (wrong picture).

* **R8 tools** (2026-11-20, agent r8; NOTES.md "R8 texture/program draws"): `PS3RECOMP_ENG_R8=<mask>` (section 4; flips
  live: `PS3_LIVEAB="PS3RECOMP_ENG_R8=0|3;..."`), `PS3RECOMP_LIMITS=1` adds [r8-dset] (kept sets: table hits, new sets,
  tables given up, pool resets, destroyed views / buffers per frame) and [r8-fp] (structural memo hits / misses, branch
  programs, verify) lines; `PS3RECOMP_ENG_R8_VERIFY=1` = every structural-memo hit analysed the whole way and compared;
  the check build (`CEXTRA=-DR8_CHECK work/bench/sz1build.sh <name> ... --only engine`) + `PS3RECOMP_ENG_R8_CHECK=<n>`
  = every n-th frame a draw bound with a kept set from an earlier frame is repeated with it and with a twin set written
  now, into scratch targets, compared byte for byte ([r8-check]); work/bench/r8-check.sh (street + plaza check runs),
  r8-stats1.sh (stats runs), r8-chain1.sh (the A/B chain), r8-sema.py (RSX semaphore waits per run from ftrace.txt), r8-stats3.sh + r8-cost.py (the per-path stage split of stats runs, street proper),
  r8-diag-delta.patch (the part:textures counters: offsets-only share, vertex registers clean), r8-stage.py `<perf.data>
  <exe> <function regex>` = r2-inl.py by inline chain (every sample whose chain names a function, by chain and by line).

* **Main-thread code tools** (2026-11-20, agent cg1; NOTES.md "main-thread code generator (agent cg1)"):
  `EXE=<exe dir> ZONE=streetq PSTART=3 PSECS=12 work/bench/cg1-prof.sh <tag> [ENV=V ...]` = perf record of the main thread
  with cycles:u AND instructions:u (one perf.data); `perf script -F period,event,ip,sym,symoff,dso` + work/bench/cg1/cat.py
  (by kind of code), cgclass.py <objdump of the hot functions> <script> (the lifted code's machine instructions by kind,
  weighted by samples; objfilter.py keeps the hot functions of one `objdump -d` pass, ~25 s), stseq.py (the store
  page-map test sequences and their straight-line runs), ctxpos.py (register-file / spill / frame traffic by position:
  entry, around calls, before returns). work/bench/cg1build.sh = ft1build.sh + `LIFTENV="PPU_...=1 ..."` (lift switches
  into the build container); cg1-ctr.sh = rotated counter pairs; cg1/abpair.py = paired b - a with SEs of an abseq
  output section (fps, main, RSX, GPU, p99, max, > 33 / > 50, draws); cg1/runcheck.py = the independent check of a
  `PPU_ST_RUNS` lift's text. Note: PORT_LIFT_JOBS is in the lift fingerprint (cg1build.sh uses 4, ft1build.sh 2): changing
  it re-lifts once (byte-identical).

* **Sizing modes** (2026-11-20, agent sz2; uncommitted, work/bench/sz2-hooks.patch; NOTES.md "sizing the big options (agent
  sz2)"; all default off, flip live with PS3_LIVEAB, a WRONG or frozen picture in their on state): `PS3_DBG_EDGE_SKIP=1`
  (natives/spu/edge223_native.c: Edge's skinning and vertex decompression copy each segment's outputs from a memo of the
  first time it was met -- the same geometry, frozen poses; the `[edge] (sz2) ... memo` exit line counts hits),
  `PS3_DBG_VK_SKIP=1` (rsx_vulkan_backend.c: the draw engine's four draw entries swapped for stubs once a frame: no Vulkan
  draw recorded; only when the variable is named does the engine get the mutable table), `PS3_DBG_SMT_SPIN=<duty %>`
  (ps3_liveab.c: a busy thread on CPU 7). Tools: work/bench/sz2-chain.sh / sz2-chain2.sh (the round's runs),
  sz2-jobs223.py (job 223 from a PS3_NATIVE_JOBS_STATS=5 run), sz2-jrec223.py (Edge's segments / vertices / output from
  job recordings). `PS3RECOMP_EDGE_TSC=1` (existing) = cycles per Edge kernel. ThinLTO for the module: `PORT_LIFT_LTO=thin`
  (work/bench/sz2-thinlto.patch, tools/build_module.py; measured: nothing).

* **Combination / gate tools** (2026-11-20, agent hd5; NOTES.md "combined check and hd5 (agent hd5)"):
  `work/bench/hd5rot.sh <rounds> "<label>=<exe dir>[|ENV=V ...]" ...` = mg3rot.sh's rotated rounds for any number of labels
  with abseq.sh's output line (`ZONE`, `G`, `COMMON`, `PREFIX`, `FIRST`; `REV=1`: even rounds backwards, so with 3+ labels
  each pair runs in both orders; pause file `<scratchpad>/hd5.pause`); `work/bench/hd5pair.py <out>... --base <label>
  [--win g1:g2] [--keep-suspect]` = per label means and every label against the base paired by round (fps %, main / RSX
  / GPU / W / p99 / max / > 33 / > 50 / draws, SE over the rounds; `--win` recomputes with zstat.py over another guest
  window, e.g. the street's 4:20 next to its full window); `work/bench/hd5-longf.py <rec>... [-g g1:g2] [-t ms]` = the
  long frames with their guest time (the street's guest-16.4 s frame is in every run: the frame-stepped clock's
  artifact). Gate driver `work/bench/hd5-gate.sh "<steps>"` (st / pl / sd / rp / jr; HD5ENV = the candidate's switches).
  NOTE: hd4's engine (mg3r) predates PS3_PAD_STEER, so in a gate against hd4 its street runs are unsteered (about half
  leave the route after the junction): plan ~2x the rounds for its full window, or use guest 4-20 s.

### Acceptance rules (every change, agreed with the player 2026-11-18)

1. Exact: SPU natives match the lifted job bit for bit (job replay exit 0, live checks 0 differences); graphics
   changes give the same image (det-bench screenshots).
2. Faster: interleaved det A/B (>= 3 clean runs per side) shows the targeted side (SPU or RSX ms/frame) lower
   and fps not lower. Within noise and no other benefit = not committed.
3. Not less stable: frame-time p99 and the number of frames over 33 ms (each run's playlog.tsv) not worse, no
   crash or hang in the runs; anything that touches threads or timing also gets a long standing run.
4. Behind a switch: each change can be turned off by an environment variable / menu setting (rollback without
   a rebuild), and the commit can be reverted alone.
5. A change that fails 1-3 is reverted and listed in section 5 with its numbers, so it is not retried blindly.
6. The installed build only changes when the player asks; the previous exe is kept as a backup.

## 4. Changes on deck-perf (newest first)

| Commit | Change | Measured |
|---|---|---|
| (uncommitted in D: tools/play.sh, tools/rebuild_win.py; exe dir **work/port/hd5c** = HEAD 1ffe5c6 + the store lift + mg5r profiles; hd5, 2026-11-20; section 6 "Step 6 result") | **hd5 candidate, the step-6 defaults**: tools/play.sh sets `PS3_NATIVE_JOBS_PRIO=1` and `PS3RECOMP_ENG_R8=3` (Linux launcher; `:=` defaults, =0 from outside = the old paths); tools/rebuild_win.py lifts Linux builds with `PPU_ST_CMPB=1 PPU_ST_RUNS=1` (step_ppu, `sys.platform` linux; Windows builds keep the old lift; =0 in the environment = the old lift; the change is in the lift fingerprint: one re-lift); PGO retrain mg5r (mg3's training with the two runtime switches, x5 + deck.profdata x2) | in combination (no-PGO modules, 6 rotated rounds of 5 configs): all on vs none street +2.6 % (SE 0.51), plaza +2.1 % (SE 1.07); all on minus PRIO / store lift / R8: street -0.76 (0.48) / -2.39 (0.73) / -1.69 % (0.45), plaza -0.56 (1.01) / -0.22 (0.84) / -1.42 % (0.92); gate vs hd4: street full window +2.63 % (SE 1.11, 6 pairs), guest 4-20 s +1.65 % (SE 0.46, 13 pairs, main -0.40 ms, RSX -0.43, p99 -1.4), plaza +1.70 % (SE 0.47, 4 pairs), standing 2 x 10 min 59.80 vs 59.75 fps (p99 17.8 / 17.8, > 33 ms 3 / 2, > 50 0 / 0); replays identical, jobrunner 15/15, stale profiles: module 0, engine `main` only |
| (uncommitted in D; work/bench/r8-cuts.patch, exe dirs work/port/r8 = this engine + hd4's PGO module (measured), r8f = the final tree (r8 + two cold lines), r8c / r8cf = their check builds (`CEXTRA=-DR8_CHECK`); r8, 2026-11-20) | the texture- and program-changed draws (R8) + R5 (section 1 "Texture- and program-changed draws"), `PS3RECOMP_ENG_R8` = bit mask (**default 0** = HEAD's code paths; flips live with PS3_LIVEAB): **bit 1 = R5, descriptor sets kept across frames** (rsx_vulkan_backend.c: a table per frame-in-flight slot of sets from that slot's pool, the pool reset only past 8,192 sets; key = the old key + each unit's image serial, so a dead view's handle value never meets an old set; the uniform arena's destruction gives the tables up) -- new sets ~520-600 -> 40-69 a frame on the street, 67 on the plaza; **bit 2 = the fragment program's structural memo** (rsx_draw_engine.c: after a content-memo miss, a program whose instruction blocks were analysed before -- the same program uploaded again with other inline constants -- takes the structural hash and the four unit masks from a 1,024-entry table; the constants are still collected from its bytes; programs with a branch the whole way) -- 95-96 % of the ~190 whole analyses a frame; `PS3RECOMP_ENG_R8_VERIFY=1` (memo hits analysed and compared), `PS3RECOMP_ENG_R8_CHECK=<n>` (check build: every n-th frame a draw with a kept set from an earlier frame repeated with it and with a twin written now, compared) | in-run (PRIO 1): street-still **RSX -0.51 ms (SE 0.13)**, fps +0.21 % (0.93), main -0.03 (0.17); spot 2 standing **fps +1.96 % (SE 0.62)**, RSX -0.46 (0.10), main -0.24 (0.09); walking crossover RSX -0.33 (0.19), fps +0.13 % (0.81); counters (4 + 4 quick street) **RSX cycles -1.52 % (SE 0.39)**, instructions -1.31 % (0.36), per draw -2.5 % / -2.3 %, other groups and power equal; quick street abseq (8 pairs) INCONCLUSIVE **+0.89 %** (SE 0.42; pairs 0.34), **RSX -0.41 ms (SE 0.05)**, main -0.03 (0.08), GPU -0.06 (0.05), p99 +0.2 (1.8), > 33 ms 6.1 -> 5.4, > 50 ms 1.1 -> 1.0 a run; plaza abseq (8 pairs, 7 on route) INCONCLUSIVE -0.21 % (SE 0.85), on-route -0.73 % (0.77) with +0.9 % draws, RSX -0.08 (0.10; per draw -1.3 %, 0.5), main +0.43 (0.18), p99 -0.14 (0.24), max 40.8 -> 36.7 ms, > 33 ms 1.0 / 1.0; by the stage marks R5 ~-0.17 ms (set work -0.14 / -0.36 us a texture- / program-changed draw, the set bind +0.07-0.09: RADV reads a cold kept set), the memo ~-0.15 ms (layout -0.65 us a program-changed draw); exact: R5 check 2,870 draws (street, plaza, final tree) repeated both ways, 23.7 GB compared, 0 bytes differ; memo verify 865,841 hits, 0 differ; RSX semaphore waits equal (street 17 / 14, plaza 35 / 21 in 8 runs, the same labels), no Vulkan error; PGO: vk_eng_batch_set, eng_guest_programs, vk_batch_completed (+ cold ones) lose their profile, sink_end_body and vk_eng_draw_ex_body keep theirs |
| (uncommitted in D; work/bench/cg1-store.patch, exe dirs work/port/cg1a = HEAD's lift / cg1b = both switches, no-PGO modules, s1c's engine (= HEAD's) in both; cg1, 2026-11-20) | the store page-map test in fewer instructions, two lift-time switches in engine/tools/ppu_fastpath.py (**default off**: HEAD's lift is unchanged; set them in the lift's environment): `PPU_ST_CMPB=1` the test and its re-check as one `cmpb $1, (map, page)` each (asm goto: the same byte read at the same point); `PPU_ST_RUNS=1` three or more stores off one guest register in straight-line code (prologue saves, structure fills) take one test of the run's two end pages, plain byte-swapped stores and one re-check (if a page went slow meanwhile, ppu_store_pm_recheck for every store of the run); the stretch is emitted twice, the careful copy (the original lines) for a run whose pages are not fast; `PPU_ST_RUN_MIN`, `PPU_ST_RUNS_VERIFY=1` = the check lift. 210,309 of 417,714 store sites grouped (35,039 runs), module .text +4.5 % (the cold copies) | counters (4 + 4 quick street, PRIO 1): **main instructions -6.2 % (SE 1.1), cycles -2.4 % (SE 0.85)**, CPU ms -1.4 %, IPC 0.99 -> 0.95, other groups and power equal; quick street abseq (PRIO 1, 8 pairs) INCONCLUSIVE **+0.96 %** (SE 0.42; pairs 0.28), **main -0.42 ms (SE 0.07)**, RSX +0.18 (0.06), p99 -0.25 (0.27), > 33 ms 6.1 / 6.0, > 50 ms 1.25 / 1.0 a run; plaza abseq (PRIO 1, 8 pairs) -0.22 % (SE 0.55), main -0.14 (0.14), RSX +0.29 (0.12), max 45 -> 37 ms, > 33 ms 1.6 -> 0.5; street PRIO 0 (8 pairs) -0.05 % (SE 0.42), main -0.14 (0.05), RSX +0.28 (0.07), p99 +1.1 (0.4); plaza counters (on-path runs, A 2 / B 4): main instructions -8.0 %, cycles -3.3 %; exact: an independent check of the lift text (all 35,039 run blocks: same statements, same stores, offsets = the original addresses) 0 differences, the verify lift (every grouped store checks its own address: 0 reports on the quick street and the plaza), the steered full street route on the path with the end shot at 6.3 % (A 7.2 %), 69 game runs without a crash, hang or error, draws equal; PGO: every lifted function with a store changes its CFG (a retrain with the lift; both sides here no PGO) |
| (parked, not in the tree: work/bench/r2-multidraw.patch, exe work/port/r2 = hd4's module + this engine; r2, 2026-11-20) | Vulkan entry-point wrappers, `PS3RECOMP_VK_MULTIDRAW` (**default: unset** = HEAD's code path, nothing installed; flips live with PS3_LIVEAB): 1 = a vkCmdBindDescriptorSets equal to the bound one (set and dynamic offsets) with only draws / buffer binds / dynamic state since is left out; 2 = 1 + neighbouring indexed draws with nothing recorded between them recorded as one vkCmdDrawMultiIndexedEXT (VK_EXT_multi_draw, enabled at device creation only with the switch); 3 = 2 + a replay check (captured runs drawn both ways into scratch targets, read back, compared); 9 = sizing only (wrong picture: offsets ignored, the "+constants by draw index" tier); `PS3RECOMP_VK_MULTIDRAW_STATS=1` = [multidraw] lines. No recording function changes (PGO: only rsx_vulkan_backend_init loses its profile) | mode 2 joins 24-32 % of draws (street 2,000-2,650 a frame, plaza 2,300-2,500), leaves out as many binds; Vulkan-call time in the backend's draws -0.13..-0.17 ms a frame; in-run street-still PRIO 1 (2 runs) RSX -0.07 ms (SE 0.14), frame -0.02 (0.15), fps +0.18 % (0.74); PRIO 0 RSX -0.44 (0.19), fps +1.31 % (1.04); walking crossover (unsteered, off-route) RSX -0.78 (0.63); quick street abseq (PRIO 1 both, 8 pairs) INCONCLUSIVE +0.43 % (SE 0.47), RSX -0.03 ms (SE 0.10), main -0.06 (0.10), p99 -0.75 (0.64), > 33 ms 6.1 -> 4.6 a run (SE 0.95), > 50 ms 1.0 / 1.0; plaza abseq (PRIO 1 both) over the 6 on-route pairs of 8 -0.44 % (SE 0.60), RSX +0.03 ms (SE 0.11), main +0.14 (0.16), p99 -0.37 (0.25), > 33 ms 0.50 -> 0.33, > 50 ms 0 / 0; counters (4 + 4 quick street runs) RSX cycles a frame -0.32 % (SE 0.65), instructions -1.14 % (SE 0.58): no group moves; exact: 420 runs / 2,884 draws replayed both ways, 8.1 GB of colour / depth / stencil, 0 bytes differ; RSX semaphore waits: quick street equal (in the window 8 vs 9 in 8 runs each), plaza more with the switch (in the window 10 vs 26 over 6 on-route pairs, 4.0 vs 12.8 ms in total, < 0.001 ms a frame; labels 0x870 / 0x890 as without it: read as the RSX reaching the light jobs' acquire a little earlier, a watch item). Sizing mode 9: 76 % of draws join, RSX -0.69 ms (SE 0.15) = the most the shader-side form could save. By rule 2 not worth turning on alone |
| (uncommitted in D; work/bench/s1-prio.patch, exe work/port/s1c = hd4's module + this engine; s1, 2026-11-20) | runner priority classes, `PS3_NATIVE_JOBS_PRIO` (**default 0** = upstream's single FIFO; flips live with PS3_LIVEAB): two ticket rings; with 1 a manager goes to the low class when its last flush came from a thread other than the main PPU thread (guest id 1) AND its jobs are long (mean of all its jobs >= `PS3_NATIVE_JOBS_PRIO_LONG_US`, 250 us) -- on the street and the plaza that is Edge (221, ~600 us a job) alone; FIFO inside a class, jobs never interrupted, the sticky pick yields to the high class, a low job older than `PS3_NATIVE_JOBS_PRIO_AGE_US` (8 ms) goes first anyway; bench modes 2 (static list `PS3_NATIVE_JOBS_PRIO_LOW`, default 221), 3 / 4 (awaited manager first), 5 (by kicker alone); stats in the `[jobs] prio` line; replaces sz1's PS3_JOBS_PRIO prototype; tests/jobrunner: + scenario `prio` (7 cases), 15 of 15 | mechanism (trace): first anim job 4.38 -> 1.52 ms after the flip, post-Edge anim waits 1.44 -> 0.59 ms a frame, main's runner waits -0.5..-1.0 ms but its time outside them +0.85..+0.97 ms (frame-end wait for the RSX +0.25); Edge end median 4.3 -> 9.1 ms (p99 15.4, none past the frame); RSX semaphore waits unchanged (1 a 479 frames). fps: in-run street-still (Edge low, 4 runs) +0.33 % (SE 0.62), main -0.07 ms (SE 0.12); plaza abseq (7 on-route pairs) **+2.06 % (SE 0.63)**, main -0.66 ms, RSX -0.23, p99 -0.5 ms; quick street abseq +1.25 % (SE 0.88, 8 pairs, main -0.40 ms; with s1b's flapping rule -0.32 %, SE 0.44); standing 10 min x 2 pairs (real clock, spot 2, 60 cap, real controller): on 59.68 / 59.65 fps, p99 18.0 / 17.9, > 33 ms 4 / 3, worst 41 / 44 ms vs off 59.72 / 59.59, p99 18.0 / 18.3, > 33 ms 0 / 3, worst 33 / 40, > 50 ms 0 in all four; full street route on / off 49.42 / 49.82 fps, both on route, one > 50 ms each (the world start); 39 runs exit 0; no `[jobs] WARN`, no new frames > 50 ms; no PGO retrain (pool_main, hook_token_test, ready_add_n lost their profile) |
| (parked, not in the tree: work/bench/j218-natives.patch, exe work/port/j218c2 = hd4's engine + the new module) | job 218: blend zero-weight shortcut (`PS3_NATIVE_ANIM_ZSKIP`), FK 0x179C0 first pass raw (`J218_FKRAW`), native 0x17280 (`PS3_NATIVE_ANIM_OFF=17280`; model from the Switch fork, MIT); natives.txt +0x17280 (SPU_NATIVE_MAX now full, 32) | 218 per job live -8.6 % (269.9 -> 246.6 us, counters batch), replay -7.2 % / -8.4 % (street / plaza best); fps: quick street INCONCLUSIVE at 8 pairs, -0.01 % (SE 0.61); plaza +0.38 % (SE 0.53, 8 clean pairs); in-run main +0.06 ms (SE 0.22): neutral by rule 2; exact (FULLPUT 800/800, valP2 table identical, check modes 0 of 7.08 M + 1.3 M live calls differ); no PGO retrain (coordinator: one combined retrain later) |
| (deck-v063, local) play.sh `PS3_PAD_THREAD_US=4000` | v0.6.3's controller thread every 4 ms instead of 1 ms on Linux (section 7) | ps3-pad 32 -> 13 ms of CPU a second; street guest 4-20 s 46.46 -> 47.12 fps (n = 4, 1.9 SE), SDL pads on |
| 2335d44 (deck-v063, local) | merge of upstream v0.6.3: Flood Town runner fix + stall repair, controller thread, Esc = START, tests; our SDL lock reworked into a lock of its own for sdl2-compat's joystick list, taken by the controller thread too (section 7) | replica 0 / 20 aborts (v0.6.3 as released 10 / 10, the old lock merged as is 4 / 20); A/B vs hd3: section 7 |
| (nothing kept; mt2, 2026-11-19) | main thread round 2: store slow path inline (`PPU_ST_LINE`, work/bench/m2-st-line.patch) and `PS3_CPU_PLACE_MAIN=cpu` (work/bench/main1-place-main.patch) measured and rejected (section 5); the tree is back at HEAD. Tools only (work/bench, not in git): m2-diag.patch (`PS3_STSTAT`), mt2-power.py / mt2-powsum.py / mt2-powwatch.sh (SMU power and clocks, perf stat per thread; section 3) | street M2 guest 4-20 s 44.96 / 44.92 / 45.09 fps (HEAD lift / inline / inline off), M7 46.96 -> 46.49 |
| (uncommitted; work/bench/m13-216.patch, exe work/port/m13) | job 216: native selection pass 0x4D80 (new natives/spu/job216_sel_native.c, `PS3_NATIVE_J216SEL`, default 1; 0 off, 2 check mode, `J216SEL_STATS=N`): O(n^3/6) -> O(n^2) dot products (each candidate keeps its running maximum), four candidates per exact SPU helper op; BSP clipper split(): vertex sides four at a time + the crossing slots from bit masks (`PS3_NATIVE_J220_VEC`, default 1; 0 = the scalar loop, 2 = check against it) | **neutral**: 216 per job live 661 -> 595 us street, 568 -> 510 plaza (replay 415 -> 317 us); street m13s + m13t (12 rotated rounds) full window 49.80 vs 50.19 fps (4 / 6 clean of 12, main 19.41 -> 19.22 ms), guest 4-20 s 46.80 vs 47.14 (n = 12, +0.7 %, 1.5 SE; main 19.53 -> 19.32), plaza m13p 51.53 vs 51.26 (4 / 4, main 18.71 / 18.72); p99 27.1 / 27.3 (street), 23.7 / 24.0 (plaza); exact (replay 400 street jobs FULLPUT 400/400; live check 660k 0x4D80 calls and 329 M vertex sides, 0 differ). By rule 2 not a commit on its own merit; PGO: bsp / split lost their profile (changed), new TU unprofiled |
| (uncommitted; work/bench/gpu2-lightcull.patch, exe work/port/gpu2l) | light pass per 16x16 tile (`PS3RECOMP_VK_LIGHT_CULL`, default 1; 0 = the original shader, 2 = check): a pass over 4x4-pixel position boxes and a tile pass (0.3 ms together) keep, per tile, only the lights whose sphere can reach the tile; the light shader walks those bits in order with the original loop body (rsx_vk_passes_glsl.h VK_LIGHT_GLSL, rsx_vulkan_backend.c vk_eng_light_pass) | street GPU 17.43 -> 13.17 ms (guest 4-20 s, 4 runs each), fps +3.2 %; plaza 17.58 -> 13.51 ms, 50.21 -> 51.83 fps (3 on-route rounds), +7.4 % where the GPU limited; exact (check mode: 0 bytes differ in 113 M pixels, street + plaza; end shots at noise level) |
| 626ab72 | `PS3_TB_FRAMESTEP_IDLE_US` (bench only, default off, work/bench/main1-fsidle.patch): the frame-stepped clock lets the flipping thread's clock-polling sleeps see real time after <us> (the game's timed wait 0xB1388 ended only by the 100 ms stall rule) | (tools) street: frames > 50 ms ~15 -> 1 per run, max ~130 -> ~60 ms; guest 4-20 s 39.5 -> ~45 fps (the artifact cost ~13 % there, ~3-8 % over guest 10-85 s); route replays (on-route runs m1s-fs-2 and m1x-xu-2: segments within 3 % of ZREF, end shots 13.7 / 13.9 %; all 8 runs agree to guest 20 s); off-route rate still high (6 of 8) |
| 365fd60 | `PS3_NATIVE_JOBS_HELP_PEEK` (default 1, work/bench/main1-runner-peek.patch): help_one looks at the queue without the lock before taking it -- the waiters' spin took the manager lock ~15,000 times a frame | neutral: street `m1a` 46.68 vs hd1 46.66 fps (2 / 4 clean of 8), guest 4-20 s 39.76 vs 39.49 (8 runs each, sd 0.48 / 0.26); plaza `m1z`+`m1z2` 50.96 (49.72 without one outlier, 4 / 3 clean of 7) vs hd1 49.28 (2 clean of 7); exact by construction (the locked test still decides). By rule 2 not a commit on its own merit (cleanup of ~30,000 lock calls a frame) |
| 04ddd13 | short tail for repeated draws also in a wide picture with the HUD pinned (`PS3RECOMP_ENG_FASTDRAW_HUD`, default 1): under the player's 16:10 it was off for every draw (rsx_draw_engine.c eng_fd_hud_note, rsx_draw_fast.inc fd_takes) | `rb3` 7 rounds (switch off / on, same binary): RSX 19.63 -> 18.59 ms/frame (2.57 -> 2.45 us per draw), **fps 48.44 -> 50.40**, p99 24.2 -> 23.3; final binary vs mgPr (`rb4`+`rb5`, 7 / 6 clean): RSX 19.61 -> 18.87, fps 48.03 -> 49.75, p99 24.6 -> 23.5, > 33 ms 2.7 -> 1.0 per run; exact (VERIFY=2: 13 M draws, 0 differences); main thread now co-limits; the short tail is still cold in the mg1r profile (retrain) |
| 1f22354 | merge of deck-merge: upstream v0.6.2 (native WWS job runner, whole-job 208/209/210, their 218) + 0381235 Linux PGO-gen module atexit, 60870c0 4 pool threads, 865ef66 `J218_PICK=ttt`, 36b24fb static TLS, f9bbfd8 pool names, b529db1 Far shadow in their 210, 5dfb0b2 TLS scratch; new profiles mg1r | **48.90 vs 41.76 fps (+17.1%)**, RSX -1.6, SPU -26 ms/frame, p99 23.8 vs 27.4; exact |
| 56427dc | job 204 type 0 fix: SLOT(12) lanes y..w were wrong in 231 of 517 slot-12 calls of rec-204b (also in the installed build); block buffers compared for every type; FB_RAND / FB_STALE guards | exact; replay time unchanged |
| 0183e2a | job 204 native: types 1 and 3 (sub-draw lists 0x69B0, type 1 slots 5/7), `J204_TYPES` switch, `PS3_JOBREPLAY_FULLPUT` | SPU -1.1%, fps +0.55% |
| b653037 | J204_STATS by job type | (tools) |
| 6b300ea | job 204 output PUTs via the lean DMA path; J204_STATS cycles; DMASTAT_OVL | small |
| 89e52ae | in-game "Far shadow detail" (`PS3RECOMP_SHADOW_LOD`, job 210 far cascade K.y x20) | RSX -12%, fps +2-3% |
| eed8799 | constant upload 8 words per step (AVX2); vertex remap pass vectorises | RSX -0.7% |
| b4eba3e | vertex fetch builds vertices in registers (store-forwarding stall); natives' ea_ok inline | RSX -5.3% |
| a77dd5a | job 218 blend: two bone groups per pass on AVX2 (exact, 850k live calls 0 differ) | SPU -2.2% |
| cb44e50 | deterministic clock, thread names, DMA / job 204 statistics | (tools) |
| 4cabf54 and older | see git log (natives from the Switch fork, job 210/218/220/223 natives, draw offsets...) | |

## 5. Tried and rejected (do not retry without a new reason)

* Texture- and program-changed draws, the cuts NOT built (2026-11-20, r8; NOTES.md "R8 texture/program draws"; sized
  with DELTA_STATS=2 counters, work/bench/r8-diag-delta.patch): taking the last draw's vertex / index work into a
  texture-changed draw -- its vertex / index registers are unchanged in only 1 % of them (a texture change comes with
  a new mesh); a texture-mask memo of the pipeline lookup keyed on the units' registers without their offsets --
  offset-only changes are 15-37 % of texture-changed draws, ~0.05 ms a frame; decoding only the changed texture units
  (the 16-unit decode is 0.8 % of the thread, ~0.09 ms to win) -- moves sink_end_body off its PGO profile. First form of
  R5 (kept descriptor sets given up whenever any view is destroyed): one view a frame dies on the street, so the sets
  never lived past a frame (new sets 498-565 a frame as before); fixed with per-image serials in the key (section 4).

* Variants of the store-test change (2026-11-20, cg1; NOTES.md "main-thread code generator (agent cg1)"): the page byte
  read with a volatile load -- clang folds neither an atomic nor a volatile load into the compare (movzbl + cmp + jne
  either way); a plain load folds but is a data race (the asm goto of `PPU_ST_CMPB` reads the same byte, same point).
  Store runs across conditional exits (`if (c) goto` inside a run, re-check at the exit): +1.4 % more grouped stores
  (static, 8 chunks): not built. Runs of two stores: the run test checks two pages, so no test is saved: not built.
  Keeping the per-store test out of the careful copy's inlining (clang does not inline into the cold copy): &_mm then
  lives in memory, four stores at every function entry -- the accessors are always_inline under `PPU_ST_RUNS`.

* Fewer Vulkan draws without a shader change (2026-11-20, r2; NOTES.md "R2 graphics thread"; kept as the default-off
  tool `PS3RECOMP_VK_MULTIDRAW`, section 4): neighbouring draws with identical pipeline, set, constant windows, buffers and
  dynamic state (24-32 % of draws on the street and the plaza) recorded as one vkCmdDrawMultiIndexedEXT, their
  repeated set binds left out. Exact (replay check: 8.1 GB compared, 0 bytes differ), but RADV charges only ~70 ns for
  such a draw: the Vulkan-call time falls 0.13-0.17 ms a frame and no in-run or between-run A/B shows it (quick street abseq +0.43 %, SE 0.47, RSX -0.03 ms; plaza -0.44 %, SE 0.60, RSX +0.03 ms).
  RADV's per-draw cost is the two NEW dynamic offsets of every other draw (descriptor / push-constant re-upload), which
  only the shader-side "constants by draw index" form removes -- sized with a wrong-picture mode (9): 76 % of draws join,
  RSX -0.69 ms (SE 0.15) at most, before the cost of its per-draw constant table. Not worth the shader-generator change
  on its own (days of work for <= 0.7 of 19 ms); the RSX thread's time is the per-draw interpreter (section 1).

* Runner priority variants (2026-11-20, s1; NOTES.md "job priority (agent s1)"; the kept form is section 4's
  `PS3_NATIVE_JOBS_PRIO`): **"by kicker" alone** (every manager another PPU thread flushes goes last: Edge 221 AND the SPU
  light jobs 219) -- the RSX thread waits for the light jobs' label (0x870): in-run vs Edge-only-low RSX +0.53 ms (SE
  0.14), fps -1.9 % (SE 0.68); the trace shows 4 RSX semaphore waits (4.8 ms) vs 1 (0.4-0.7 ms). **The manager the main
  thread is waiting on goes first** (sizing option b, dynamic): +0.04 % (SE 0.74) alone, -0.59 % (SE 1.39) on top of the
  classes -- the main thread starts waiting on anim at ~4 ms, when Edge's first wave ends anyway, and runs the awaited
  jobs itself (help). The "any PPU waiter" form cannot separate Edge from anim at all (the Edge kicker polls Edge's token
  test from its kick to its end). **Turning the sticky pick off** with the priority: 0.0 % (SE 1.06), main +0.06 ms -- the
  prototype needed STICKY=0 only because its check sat behind the sticky pick. **A running mean (1/8 per job) for "long
  jobs"**: Edge's mean hovered around the 250 us limit and its class flapped (use the mean over the manager's life).
  Not tried: reserving one pool thread for the high class (Edge would end later still: p90 13.9 ms of a 21 ms frame).

* Job 218 (2026-11-19, j218; NOTES.md "job 218 round"): **FK (0x179C0) two groups per pass on AVX2** -- only 1.5 % (street)
  / 1.7 % (plaza) of group pairs are independent (a parent of group g+1 is a child of group g in all the others: the bone
  list is a hierarchy walked in order), so the 8-lane pass would almost never run; the 4-lane pass went raw instead
  (kept). **The Switch fork's "raw" form** (no per-op checks at all, under a precondition on the inputs: every float
  < 2^56, |t| <= 8) not taken: upstream's gathered magnitudes cost one op per op and need no per-kernel proof of the
  bounds. **A native of 0x4F60** (3x4 -> 4x4 world matrices, 0.8 % of a live 218 job) written but not built: the engine's
  SPU_NATIVE_MAX (32) is full with 0x17280 (work/bench/j218-4f60-kernel.c.txt). **The clip sampler (0x18EC0) raw** not
  done: ~1 % of 218 by estimate (its FP ops are a minority of its work; mostly scalar bit-stream code).
* v0.6.3 merge (2026-11-19, mg3; section 7): **8833293's lock merged as it was** (the poll lock; v0.6.3's controller thread
  does not take it) is unsafe: the replica aborts in 4 of 20 runs (v0.6.3 as released: 10 of 10). Replaced by a lock of its
  own for the joystick list that every controller pass takes. **The controller thread under the poll lock** (the other
  obvious fix) was not built: a pass that blocks in a driver (8 ms SDL updates of the Deck controller, a 0.5-0.8 s Bluetooth
  open) would make the title's pad calls wait again, which is the freeze upstream's thread removes. **Upstream's 1 ms
  controller period on Linux**: 32 ms of CPU a second on the main thread's and the pool's CPUs; 4 ms in tools/play.sh
  (13 ms/s, +1.4 % at 1.9 SE). **Placing ps3-pad** (e.g. on the RSX core's idle sibling): not done, 13 ms/s is not worth
  it. **`PS3_NATIVE_JOBS_NODETECT=1 HEAL=0`**: no gain (46.78 vs 46.74 fps), and they are the Flood Town fix: kept on.

* Store slow path, inline line-bit test (M2, 2026-11-19, agent mt2; work/bench/m2-st-line.patch, lift switch `PPU_ST_LINE`,
  run-time `PS3_ST_LINE`; exe dirs work/port/mt2a / mt2b, no-PGO modules on both sides): counted first (`PS3_STSTAT`,
  work/bench/m2-diag.patch): the main thread made **1.92 M out-of-line stores a second** on the street (~38,000 a frame),
  96 % of them to a line no reservation ever marked, on ~55 pages that hold a marked line (one data page, 0x00A6E000, took
  half: its one marked line is a live job-queue line, reserved ~26,000 times a second by SPUs and PPU), 4 % (~1,650 a
  frame) to a marked line, and only 8 a second hit a line another agent held at that moment. The inline test (page byte 3
  = fast page with a reserved line: test the line's bit, store inline with ppu_lean_st's own re-check) removed all the
  unmarked-line calls (1.92 M -> 72 k/s, checked with the counter) and **bought nothing**: street 6 rotated rounds, guest
  4-20 s (n = 6 each) a0 44.96 / b 44.92 / boff 45.09 fps, main 20.37 / 20.48 / 20.48 ms; full window b 46.42 / boff (same binary, switch off) 47.82 / HEAD-lift a0 47.10 fps (n = 3 / 2 / 3), main 20.82 / 20.22 /
  20.44 ms; same off-route path a0 55.73, b 54.58 and 55.81, boff 54.69; plaza a0 49.99, b 50.03, boff 50.88 (n = 3 / 2 /
  1), main 19.42 / 19.41 / 19.03. The calls cost less than the noise (< ~8 ns each): main1's "~1 ms" for the slow path
  was sample skid (the samples sit on the call after a cache-missing load). And the module grows 17 % (111 -> 130 MB, the
  cold branch at ~405,000 store sites) and loses its PGO profile. Unmarking unheld lines (the other M2 idea) cannot help
  either: the hot pages' marked lines are reserved thousands of times a second (a re-mark = a process barrier).
* `PS3_CPU_PLACE_MAIN=cpu` (M7, 2026-11-19, agent mt2; work/bench/main1-place-main.patch, engine build-mt2e-eng + hd3's
  module = exe work/port/mt2m, the same binary on both sides): street, 8 rotated rounds: full window 48.94 fps (n = 5, sd
  0.74) vs 50.01 (n = 7, sd 0.77) without it, guest 4-20 s 46.49 (0.62) vs 46.96 (0.48) (n = 8, -1.0 %, 1.7 SE); main's own
  ms/frame 18.66 vs 19.26 (full window) but more of the frame spent waiting: the rest of the process gets 5 CPUs instead of
  6. With `=core` (main1, section 5 above) it was -3.6 %. Placement of the main thread is not a lever.
* CPU governor `performance` (EPP performance) via steamosctl (2026-11-19, mt2): street at the 15 W cap, the cores ran
  2,930 MHz vs 2,940-2,960 with the default EPP balance_performance; fps within noise. Not a lever (the power limit sets
  the clock). **Do not toggle it in benches:** on this kernel the switch back to powersave keeps EPP = performance (the
  driver's cached value), and the EPP file is root's -- only `sudo tee .../energy_performance_preference` or a reboot
  restores balance_performance (mt2 left it at performance, NOTES.md).
* Native job 213 (2026-11-19, m13; not built): a live 213 job is 37-42 us but its lifted code only ~10 us (replay of 400
  recorded street jobs, REPEAT=40); the rest is ~85 small synchronous GET-and-wait DMAs a job (pointer chasing, cache
  misses on the copies) and the runner's staging, which a native of its game logic (16k SPU instructions in 769 lifted
  fragments, a flat call tree, no leaf kernel) would still do. Faster 213 = a cheaper DMA command (section 6, M8).
* Prefetching job 204's item records in its native (2026-12-01, jw1; `PS3_J204_PREFETCH`, built, taken out in 12177c2):
  before item k, item k+2's E / H and item k+1's rec / T / S / material / extras asked for. Exact (replays, live check
  685,056 jobs 0 differ), but an A/B inside one run (on / off job by job, ~400 k accepted calls a state, 2 runs) gave
  29.15 / 29.16 and 29.66 / 29.68 kcycles a call: no gain; and the change cost run() its PGO profile (+14 % until a
  retrain). The native's load stalls are not what a one-item lead hides.
* The job API memo checked inline at each lifted `bisl` (2026-12-01, jw3; built, replaced before measuring): every lifted
  function holding a `bisl` changed its control flow and lost its PGO profile until a retrain -- job 213's hottest
  (0x103B8, 48 G counts) among them. The check now lives in the engine's spu_bisl_ib (the lift only renames the callee:
  no profile lost). The same lesson for natives: the IR PGO profile is matched after the pre-inliner, so new code inside
  a function that is inlined into a hot one before instrumentation (run()'s precheck, f_6FE0) costs the hot one its
  profile; jw3 kept 204's new work in noinline hooks and job_init (profchk: run() and f_7C18 keep theirs).
* Faster 216 alone for the main thread (2026-11-19, m13): exact and -10..-16 % per 216 job live, but main / fps unchanged
  within noise (section 2): the render burst is capacity-bound. Kept uncommitted behind switches (section 4).
* Main thread, street (2026-11-18, main1; NOTES.md; street A/B `m1a` 8 interleaved rounds, zone2/m1a.out):
  `PS3_NATIVE_JOBS_HELP=2` (waiters run any queued job of their manager): 45.58 vs hd1 46.66 fps (5 / 4 clean), main
  +0.5 ms/frame -- the main thread takes long jobs (218 at 300 us, 216 at 800 us) while the job it waits for ends within
  ~13 us. `PS3_NATIVE_JOBS_THREADS=5`: main -0.3 ms (busy 92 %) but SPU-side CPU +5.6 ms/frame and fps 46.11 (3 clean):
  no gain at 15 W. Over guest 4-20 s (the stretch all 8 runs of each share): hd1 39.49 / HELP=2 39.62 / THREADS=5
  39.65 fps (sd 0.26-0.32): equal. `PS3_CPU_PLACE_MAIN=core` (experiment, work/bench/main1-place-main.patch: the main
  thread alone on a core, everything else on the other 4 CPUs): guest 4-20 s 43.28 vs 44.91 fps (both with
  `PS3_TB_FRAMESTEP_IDLE_US=2000`, 2 runs each), main +1.5 ms (it waits longer for the jobs). `=cpu` (main pinned to
  its own CPU, the sibling shared): 45.64 vs 44.91 (2 runs each): inconclusive, not pursued.
* Job priority across managers for the main thread's waits (2026-11-18, main1, not built): the timeline shows no
  competition -- in both job bursts of a street frame only one manager's jobs are queued, in the guest's kick order.
* Keeping v20-v31 in locals across calls (lifter, not built): on x86-64 SysV every xmm register is caller-saved, so a
  vector local live across a call is reloaded from the host stack instead of ctx: no saving.
* `PS3RECOMP_EDGE_GPU=1/2` (GPU culls instead of Edge; renamed `PS3RECOMP_EDGE_GPU_CULL` on 2026-11-23): SPU -1%, RSX +8 points. No.
* `PS3RECOMP_RSX_SPLIT=1` (walker + exec threads, exec on the RSX core's SMT sibling): -19% fps. Again on hd5c (sz2,
  2026-11-20, quick street abseq): -2.53 % (SE 0.69, REJECT; walker 11.5 ms + exec ~17 ms = ~28 ms of work for the
  single thread's 18).
* Threaded Vulkan recording / VK_BT, `PS3_CPU_PLACE=rsxcpu`: slower on the Deck. **Re-measured on hd5c (sz2, 2026-11-20):
  the plain recording worker (`PS3RECOMP_VK_THREADED=1 PS3_CPU_PLACE_VKW=1`) now WINS, +2.12 % (SE 0.69, ACCEPT) -- see
  section 6 "Step 8 result"; `+ PS3RECOMP_VK_BT=1` still loses: -13.6 % (SE 0.69, REJECT).**
* ThinLTO over the module's lifted PPU units (`PORT_LIFT_LTO=thin` (parked: work/bench/sz2-thinlto.patch, not in the tree), sz2, 2026-11-20; patch
  work/bench/sz2-thinlto.patch): main cycles +0.3 %, quick street abseq +0.10 % (SE 0.60, 8 pairs): nothing. Not retried
  without a new reason (e.g. a lifter that makes small lifted functions).
* `J210_KZ_SCALE` / `J210_KX_SCALE` (camera-view detail knobs): no gain (K.z does not cut the camera view).
* `PS3RECOMP_SSAO=1` vs 2: GPU -0.6 ms only; GPU is not the limit.
* Packed key arrays for the index / vertex caches: RSX +1 ms (an unprefetched miss in front of the
  prefetched entry). Tag arrays for the descriptor-set memo / table: no gain.
* `PS3RECOMP_NATIVE_J220=1` (exact BSP native): no gain live.
* Job 204 SLOT(12) root cause (for the record): main (0x12C60) calls 0x7C58 per passing object, whose prologue
  saves main's r112 at main sp-0x210 = the type 0 handler 0x11580's sp+0x30, which slot 12 loads (only x
  inserted). r112 = rotqbyi(E,12) of the last fetched material; the item loop is pipelined, so item k sees item
  k+1's quad. The native had read entry sp-0x970 / r10.
* Job 204 type 4 natively: ~6,000 instructions of handler for 1.2% of job 204 calls -- not worth it (2026-11-18).
* `SPU_LIFT_XFN_BI` (cross-function const `bid/bie` as tail calls): -35..40% fps measured upstream.
* Huge pages: guest memory already mostly THP; TLB misses < 1% of cycles.
* Vectorising frest/frsqest: the compiler already uses gathers.
* GPU clock, street (2026-11-19, gpu2; section 2 table): with hd2 1100-1200 MHz are best (48.6-49.5 fps on the route),
  1400 MHz (the player's) -7 %, 1600 -10 % (the main thread loses power: +1.1 / +2.0 ms), 1000 GPU-bound (20.3 ms, 94 %
  busy). With the light tiles 1000-1200 MHz are equal (50.4 / 50.5 / 49.7 fps on the route), 1400 -5..-6 %.
  **New recommendation: manual 1100 MHz** (was 1000-1100 on the plaza, the player plays at 1400).
* `PS3_RSX_BARBATCH=1` on the Deck (2026-11-19, gpu2; the track-C switch that leaves out each GENERAL -> GENERAL image
  barrier right behind a full barrier; off on AMD by default): ~115 of ~215 barriers a frame left out, but no GPU time
  saved -- street guest 4-20 s 17.49 / 17.57 ms (bb / lcbb, one run each after discards) vs 17.32 for hd2; light tiles
  with and without it 13.23 vs 13.14 ms. The first pair measured (17.65 -> 15.23 ms) were two different off-route paths
  with the same draw count (the end shots showed it). Patch kept: work/bench/gpu2-barbatch.patch (turns it on under RADV).
* Light tiles in one stage (2026-11-19, gpu2, exe work/port/gpu2t1: one fragment per half tile reading all 256 depth
  texels): exact, but the tile pass took 0.70 ms (6,480 fragments, too few waves for 256 serial fetches each); replaced by
  the 4x4-box stage (0.30 ms for both small passes).
* GPU clock (2026-11-18, player settings, plaza): 1000 MHz 41.8 fps > 1100 41.2 > 1200 40.1 > 1400 38.2.
  Higher clocks take power from the CPU (at 1400 the RSX thread needs 23.2 ms and the SPUs 105 ms per frame,
  at 1000 20.7 and 95.6). Recommended: manual 1000-1100 MHz. Benchmarks stay at 1200 for comparability.
* Lower scheduling priority for the SPU threads (renice +3): no effect.
* `PS3RECOMP_ENG_PREFETCH_PATH` (2026-11-18, rsx1; patch work/bench/rsx1-engine-all.patch): prefetching the index /
  vertex cache probe's slots in front of the predicted entry. Det A/B `rb3` with the short tail on: RSX 18.77 vs 18.59
  ms/frame, fps 49.80 vs 50.40 (not better). Why: only ~10% of probes find their entry off its home slot, and the
  successor link is right for only 57.5% of probes (DBG_ICSTATS: several passes draw the same index lists, so an entry's
  successor flips). A better predictor (two successors per entry, or per-frame sequence) is the open idea, not this.
* Per-draw descriptor-set bind / push constants bound (2026-11-18, rsx1): leaving the fast record's
  vkCmdBindDescriptorSets out entirely (`PS3RECOMP_DBG_FD_NOBIND`, measurement only, wrong pictures) saved ~0.7 ms of
  19 ms (one clean pair). Push constants (item 4) would keep a per-draw constant flush, so < ~0.5 ms: not worth the
  shader-generator change on its own.

* GPU frame round 2 (2026-12-01, gp2; NOTES.md "2026-12-01 GPU frame round 2", GPU_PASSES.md sections 9-12):
  32-wide waves for EVERY guest program (`PS3RECOMP_VK_PS_WAVE32=all`) or every fragment shader (RADV_PERFTEST=pswave32):
  at a fixed 1000 MHz only f384 gains (-0.09 ms); the full-screen blur / DOF / sun-mask programs (+0.09 ms) and the
  backend's AA / CAS, depth decodes, light and SSAO passes (+0.5 ms) get slower: kept for f384 only (section 6 "gp2").
  The texture gamma decode and the sRGB output as a table: exact only for 8-bit inputs read without filtering (4 of f384's
  13 pow; ~0.06 ms at most, minus the lookups) and the output feeds a blend: not built. A hardware sRGB view instead
  (decode before the filter): inexact, up to 0.16 ms (the stub's), not built. glslang's SPIRV-Tools passes: the build has
  none, and NIR already scalarises the decompiler's register arrays (no program spills or uses scratch): not a lead.

## 6. Next candidates (expected gain, effort)

**Ranked by measured expected gain (2026-11-20, agent sz1; street, hd4's module, 46.7 fps = 21.4 ms; section 2 "The
street frame, sized"; NOTES.md "sizing (agent sz1)").** 60 fps needs the frame -4.7 ms: the main thread's chain (own code
15.6 ms + 2.8 ms of waits + 3.1 ms of jobs it runs) AND the RSX thread (18.3 ms, ~1 ms under the main thread now) both
below 16.7 ms; the GPU (13.2 ms at 1200 MHz, ~15 at 1000) fits.

| # | Candidate | What limits it | Measured sensitivity (ms of frame per ms) | Realistic speed-up | Expected fps on the street | Confidence |
|---|---|---|---|---|---|---|
| S1 | Runner priority -- **built (s1, 2026-11-20): `PS3_NATIVE_JOBS_PRIO=1`, default 0** (section 4; NOTES.md "job priority (agent s1)"): other threads' long-job managers (Edge) go behind the main thread's | Edge's ~15 jobs queued at 0.2 ms held all 4 pool threads to 4.3 ms; with the priority the first anim job starts at 1.5 ms instead of 4.4 and the post-Edge waits fall 1.44 -> 0.59 ms a frame, BUT the main thread's time outside its waits grows about as much (its frame-end wait for the RSX thread +0.25 ms; no extra cache misses, no run-queue delay) | measured: in-run street-still +0.33 % (SE 0.62, 4 runs); quick street abseq +1.25 % (SE 0.88, 8 pairs; main -0.40 ms, SE 0.20); plaza abseq +2.06 % (SE 0.63, 7 on-route pairs; main -0.66 ms, RSX -0.23, p99 -0.5); sz1's +2.4 % on the street not reproduced | the remaining frame gain is capped by the RSX thread finishing the frame last | **street ~+1 % (not proven), plaza +2 %** | medium: plaza 3.3 SE, street 1.4 SE; standing and full routes clean; pays more once R2 shortens the RSX thread; the default is step 6's decision |
| S2 | GPU clock 1000 instead of 1100-1200 MHz (a setting: the player's) | the 15 W cap: GFX watts are taken from the CPU's clock | 1200 -> 1000: frame -0.65 ms (SE 0.22), GFX -0.35 W -> ~1.9 ms per W | GPU busy 13.2 -> 15 ms (still < 16.7) | **+3.2 %** (SE 1.1) vs 1200; ~+1.5 % vs 1100 (interpolated, not measured) | medium (one in-run test; check the plaza / GPU-heavy views before advising). Note (orchestrator): the 19 Nov clock sweep with light tiles (section 4, "GPU clock, light tiles") measured 1000 and 1100 MHz as equal on the street (50.39 / 50.51 on route, 46.71 / 47.16 guest 4-20 s, small n), so the player's 1100 already takes most of this; 1000 leaves less GPU headroom for busy views. No change advised without a 1000 vs 1100 A/B on street + plaza. |
| S3 | Main-thread code generator -- **step 5 done (cg1, 2026-11-20)**: breakdown in section 2 ("The main thread's code by instruction kind"); built `PPU_ST_CMPB` + `PPU_ST_RUNS` (section 4, default off) | the lifter's overhead is spread: store tests 11 %, spills 10 %, register-file traffic 10 %, host frames 5 %, address arithmetic ~14 % of the lifted code; a removed instruction was worth ~0.4 cycles (they are the cheap ones) | measured: main -0.42 ms (SE 0.07) for -6.2 % instructions / -2.4 % cycles; the frame got ~half of it on the street (+0.96 %, SE 0.42), nothing on the plaza (RSX-bound) or with PRIO 0 (the saving becomes job waiting) | the rest of the store test (single stores): ~2.3 % of the thread's instructions, ~0.2 ms, only with a protocol change; the calling-convention items (spills + ctx + frames ~25 % of the lifted code) need a new ABI between lifted functions: ~0.5-1 ms at the measured exchange rate | street +1 % (measured, 2.3 SE), plaza 0 | measured; the next main-thread ms are in the ABI (large) -- and the RSX thread is now right behind (+0.2-0.3 ms) |
| S4 | Edge (223) on the GPU | as S1, plus 16 ms of pool CPU a frame (power) | Edge slow-downs 0.23 (0.16) / 0.13 (0.045) per ms of Edge CPU (follows Edge's end; MWAITX hides the power part) | after S1: the remaining 0.38 ms of post-Edge wait + ~0.5-1 W of CPU (minus the GPU's new work) | +1..+4 % beyond S1 | low (GPU-side cost unknown; very large effort) |
| M8 | SPU runtime per MFC command (55,000 a frame) | every job's DMA path, incl. the awaited 213s (85 DMAs a job) | 0.18 (SE 0.08) (spin delay 3.0 ms of CPU; large-signal 0.15) | -15..-30 ns a command = -0.8..-1.6 ms of CPU | +0.7..+1.4 % (speed-up likely weaker) | low-medium |
| G2-G4 | GPU passes (shadow copies, box/tile, depth decodes: 0.7-1.2 ms of GPU) | not the limit: only through power at a fixed clock | ~1.9 ms of frame per W of GFX (S2) | ~0.07-0.1 W | +0.5..+1 %, or room for a lower clock | low |
| R2 | RSX per-draw cost -- **profiled and built (r2, 2026-11-20)**: breakdown in section 1 ("RSX thread on the street"); `PS3RECOMP_VK_MULTIDRAW` (default off; section 4): neighbouring draws with identical state and constants as one vkCmdDrawMultiIndexedEXT + repeated set binds left out | the per-draw interpreter, spread over vertex / index caches 3.9 ms, FIFO walk 3.7, RADV 3.4, backend 1.7, libc 1.7, state tracking ~2.6; the Vulkan calls themselves 2.3-2.5 ms | with PRIO 1, street-still: +1.0 ms of RSX -> frame +0.14 (SE 0.30); +1.7 ms -> +0.86 (SE 0.24): ~1 ms of slack | built form ~0.15 ms of RSX (Vulkan-call time; not measurable in-run); the full "constants by draw index" form at most ~0.7 ms (sizing mode 9: RSX -0.69, SE 0.15) | 0 measured (section 4) | high: the Vulkan side is not where the RSX thread's time is |
| -- | More single-job natives (216 / 218 / 204 style) | the CPU of jobs nobody waits for | 216 -10 %, 218 -8 %: 0 measured | -- | 0 | high (measured twice) |

**Step 3 result (s1, 2026-11-20):** S1 is built as a default-off switch (section 4). Its mechanism works (the post-Edge wait is gone), but on the street the main thread then waits for the RSX thread at the frame end, so the frame gains ~+1 % (not significant) on the street and +2 % on the plaza. That moves R2 up: after S1 the RSX thread (18.4 ms, drained last) is what ends the street frame.

**Step 4 result (r2, 2026-11-20):** the RSX thread's ~19 ms on the street (with the priority on) is the per-draw
interpreter, spread: vertex / index caches 3.9 ms, FIFO walk + dispatch 3.7, RADV 3.4, our backend 1.7, libc 1.7, state
tracking / textures / programs ~2.6 (section 1). Fewer Vulkan draws is a small lever: the built form (identical
neighbours as one multi-draw, `PS3RECOMP_VK_MULTIDRAW=2`, exact) saves ~0.15 ms and measures as nothing (quick street
abseq +0.43 %, SE 0.47; RSX -0.03 ms, SE 0.10; plaza -0.44 %, SE 0.60, 6 on-route pairs); even the shader-side "constants by draw index" form is worth at
most ~0.7 ms (sizing mode 9). With PRIO 1 the standing street still leaves the RSX thread ~1 ms of slack (+1 ms of RSX
work: +0.14 ms of frame, SE 0.30). The RSX-side lever with a size is R8 (the texture-changed and program-changed draw paths:
8.2 ms for a fifth of the draws), then R5 (~0.5 ms), R3 / R4 (~0.5 together) and the step-6 PGO retrain; all are
engine-side (sink_end_body's profile), so they belong before step 6's retrain. Order unchanged: step 5 = the main-thread
code generator (S3), which the frame waits on first.

**Step 5 result (cg1, 2026-11-20):** the main thread's lifted code (61.5 % of its instructions) has no dominant
lifter overhead: store page-map tests 11 %, host spills 10 %, register-file traffic 10 %, host frames 5 %, 32-bit address
arithmetic ~14 % (section 2). The store test was the one cheap and exact target: `PPU_ST_CMPB` + `PPU_ST_RUNS` (section 4)
remove 6.2 % of the main thread's instructions (SE 1.1) but only 2.4 % of its cycles (the removed instructions ran in
parallel with the rest: ~0.4 cycles each), main -0.42 ms on the quick street with the priority on, and the frame gets
about half (+0.96 %, 2.3 SE) because the RSX thread is right behind (+0.2-0.3 ms busier in every A/B, the same work in
the counters: clock / pacing); plaza (RSX-bound) and PRIO 0 (the saving becomes job waiting) show nothing. What is left
of this kind: the single stores' tests (~2.3 % of the thread's instructions, needs a protocol without the per-store
re-check: ~0.2 ms), the load addresses (a lea / zero-extension per load: ~2 % of the lifted code, needs 64-bit addressing
with guard pages for the wraps), and the calling convention (every guest register through ctx at each call, the six
host pushes / pops, the spills of ~25 guest registers in 15 host ones: ~25 % of the lifted code, ~15 % of the thread's
instructions; at the measured exchange rate ~0.5-1 ms, a new ABI between lifted functions = weeks). So S3's -1.6..-3.1 ms
is out of reach with lifter patches; the S3 change is worth keeping for the PGO retrain of step 6 (with its lift), and
the next frame milliseconds on the street are again on the RSX thread (R8) and in the job latency the main thread waits for.

**Step 5b result (r8, 2026-11-20):** the texture- and program-changed draws (section 1, "Texture- and program-changed
draws") cost what they cost mostly because they are NEW work: a texture change comes with a new mesh (vertex /
index registers unchanged in 1 %: vertex work 1.1-1.35 us), a texture's first bind in a frame pays its index probe and
hash check, a program change pays a new pipeline bind (~0.8 us in RADV) and layout. What repeated from frame to frame
was the descriptor sets (~520-600 made and written again a frame) and the fragment programs' whole analysis on every
re-upload with other constants (~190 a frame): both are cut exactly by `PS3RECOMP_ENG_R8=3` (section 4: R5 + the
structural memo). Measured: the RSX thread -0.41 ms on the quick street (abseq, SE 0.05) / -0.5 ms in-run (street-still,
spot 2), counters -1.5 % cycles (-2.5 % per draw); the frame: spot 2 standing +1.96 % (SE 0.62), quick street +0.89 %
(SE 0.42, 2.1 SE), street-still and the plaza route within noise. The RSX thread now runs ~17.9-18.0 ms a frame on the
quick street against the main thread's ~19.2: on the walking street the main thread is the first wall again (the RSX
~1.3 ms behind), on the standing plaza view the RSX still paces the frame. The next RSX levers: R3 / R4 (index-cache
successors, dl_scan in AVX2: ~0.5 ms together), a per-(index entry, vertex signature) table in front of the vertex-cache
probe for draws whose index lists serve several vertex buffers (pair-memo signature misses ~1,150 a frame: <= ~0.2 ms),
the FIFO walk (3.7 ms); all in sink_end_body, i.e. before step 6's PGO retrain.

**Step 6 result (hd5, 2026-11-20; NOTES.md "combined check and hd5 (agent hd5)"): the combined check.** The three kept
pieces in one build, each measured inside the combination (all on minus that piece), no PGO module on either side (one
engine binary, HEAD's with mg3r's engine profile; modules: HEAD's lift = cg1a's byte for byte, and the store lift = cg1b's),
6 rotated rounds of 5 configurations per scene (work/bench/hd5rot.sh, REV=1; pairs by round: hd5pair.py), EPP performance,
HUD on in every run:

| Piece | All on minus it: quick street (steered, guest 4-20 s) | Plaza (G 16-100 s; 5-6 on-route pairs) | Slow frames | Decision |
|---|---|---|---|---|
| `PS3_NATIVE_JOBS_PRIO=1` (runner priority) | -0.76 % (SE 0.48), main +0.21 ms | -0.56 % (SE 1.01), main +0.18 | > 33 ms: street 34 (on) vs 37 (without), plaza 7 vs 2 (1.4 SE: the watch item, all 41-46 ms frames); none > 50 ms | **on** |
| store lift `PPU_ST_CMPB=1 PPU_ST_RUNS=1` | **-2.39 % (SE 0.73)**, main +0.56 ms, RSX +0.25 | -0.22 % (SE 0.84) | equal | **on** |
| `PS3RECOMP_ENG_R8=3` | **-1.69 % (SE 0.45)**, RSX +0.60 ms | -1.42 % (SE 0.92), RSX +0.45, p99 +1.06 ms | equal | **on** |
| all three vs none | **+2.6 % (SE 0.51)**: 46.27 vs 45.09 fps, main -0.56 ms, RSX -0.66 | **+2.1 % (SE 1.07)**: 50.81 vs 49.74, main -0.41, RSX -0.63, p99 -0.67 | standing 10 min each (real controller, 60 cap): 59.59 / 59.61 fps, p99 18.0 / 17.9, > 33 ms 1 / 1, worst 35 / 39 ms, > 50 ms 0 / 0 | |

The pieces add up on the street (alone today: +0.96 / +1.25 / +0.89 %; together +2.6 %): with R8's RSX saving the store
lift's main-thread saving reaches the frame (main -0.56 ms in the combination vs -0.42 alone, and the RSX no longer gets
busier). Defaults (uncommitted in D): tools/play.sh sets `PS3_NATIVE_JOBS_PRIO=1` and `PS3RECOMP_ENG_R8=3` (Linux launcher;
each can be set from outside, =0 = the old path); tools/rebuild_win.py lifts with `PPU_ST_CMPB=1 PPU_ST_RUNS=1` on Linux
builds only (`sys.platform` linux; Windows builds keep the old lift; `PPU_ST_CMPB=0` / `PPU_ST_RUNS=0` in the environment =
the old lift).

PGO retrain **mg5r** (E/work/pgo, new files): instrumented build pgogen5 made with NO lift variable in the environment (the
new Linux default produced the store lift: 35,039 runs = cg1b's), mg3's six training runs with `PS3_NATIVE_JOBS_PRIO=1
PS3RECOMP_ENG_R8=3` in every run (pgotrain-mg5.sh; raws E/work/pgo/train-mg5), mg5 = the training, mg5r = training x5 +
deck.profdata x2 (as mg3r). Use build **hd5c** (work/port/hd5c): stale-profile report module 0 ("every compiled function
matched its profile"), engine 1 = `main` (the gen build's dump code, as always); vk_eng_batch_set, pool_main,
eng_guest_programs, hook_token_test are warm again.

**The full gate, hd5c vs hd4 (work/port/mg3r = installed), one batch, label order rotated** (hd5c with PRIO 1 / R8 3 =
the launcher's new defaults; hd4's engine has neither and predates the steering, so its street runs are unsteered: 6 of
13 on the route, hd5c 13 of 13):

| Test | hd4 | hd5c | hd5c vs hd4 (paired by round) |
|---|---|---|---|
| Street, full window (guest 10-85 s, clean runs) | 49.12 fps (n 6, sd 1.53), main 19.67, RSX 17.31, p99 28.8 | 50.44 (n 13, sd 1.02), main 19.15, RSX 16.84, p99 28.5 | **+2.63 % (SE 1.11, 6 pairs)**; unpaired +2.7 %; main -0.50 ms, RSX -0.55; > 33 ms 5.7 / 5.2 a run, > 50 1.17 / 1.15 |
| Street, guest 4-20 s (all 26 runs) | 46.61 (sd 0.58), main 19.45, RSX 18.47 | 47.37 (sd 0.51), main 19.05, RSX 18.04 | **+1.65 % (SE 0.46, 13 pairs)**; p99 -1.38 ms (0.92); > 33 equal; > 50 1.08 / 1.15 (the frame-stepped clock's guest-16.4 s frame in every run) |
| Plaza (G 16-100 s) | 51.29 (n 5, sd 0.47), main 18.63, RSX 18.36 | 52.12 (n 4, sd 0.75), main 18.26, RSX 18.05 | **+1.70 % (SE 0.47, 4 pairs)**; p99 -0.30; > 33 ms 2 vs 3 in all; > 50 0 / 0 |
| Standing, 2 x 10 min each (real clock, spot 2, 60 cap, real controller; order hd5c hd4 hd4 hd5c) | 59.73 / 59.77 fps, p99 17.9 / 17.7, > 33 ms 1 / 1, worst 35 / 34 | 59.77 / 59.82, p99 17.9 / 17.7, > 33 ms 3 / 0, worst 38 / 33 | equal; > 50 ms 0 in all four; RSS growth equal (+4-6 MB after 5 min) |
| RSX semaphore waits (whole runs) | street 1.6 a run (1.2 ms), plaza 2.8 (1.2 ms) | street 3.5 (2.8 ms), plaza 1.0 (0.4 ms) | the runner priority's (Phase A: with PRIO 2.2-4.8 a run, without 0.5-1.2); < 0.001 ms a frame; watch item |
| Job replays (valP2 set + m13's 213 / 216 FULLPUT) | | | pass / fail table and native lines identical to hd4's; 218 timing replay (M9) best 103.3-103.9 vs 103.5-103.8 us: equal |
| tests/jobrunner | | | 15 of 15 (upstream's 8 + 7 prio cases) |

Every run of the round exited by itself (62 Phase A, 6 training, 40 gate), no `[jobs] WARN`. **Verdict: hd5c is the hd5
candidate** (not slower anywhere, faster on the street and the plaza by 3.6 SE each, no new stutter); it needs tools/play.sh
with the new defaults (without them it runs PRIO 0 / R8 0). Not installed: the player decides.

**Step 8 result: the three big options sized (sz2, 2026-11-20; NOTES.md "sizing the big options (agent sz2)").** Base hd5c
with the launcher's defaults (PRIO 1, R8 3), the street, HUD on, EPP performance; bench-only modes, default off, uncommitted
(work/bench/sz2-hooks.patch): `PS3_DBG_EDGE_SKIP` (Edge's skinning + decompression replaced by a memo of each segment's
outputs: the same geometry, frozen poses), `PS3_DBG_VK_SKIP` (the RSX thread records no Vulkan draw), `PS3_DBG_SMT_SPIN`
(a busy thread on CPU 7, the RSX core's sibling); all flip live with PS3_LIVEAB.

| Option | Measured upper bound (frame ms / fps) | Realistic gain | Effort | Risk | Confidence |
|---|---|---|---|---|---|
| 2a. RSX: the EXISTING recording worker, `PS3RECOMP_VK_THREADED=1 PS3_CPU_PLACE_VKW=1` (vkCmd* calls replayed on CPU 7) | street abseq **ACCEPT +2.12 % (SE 0.69, 3 pairs)**, RSX 18.14 -> 16.32 ms, main equal, the worker ~4.2 ms on CPU 7; plaza abseq +3.41 % (SE 1.14, 8 pairs; +2.35 % without one light-content pair), RSX -1.63 ms, p99 -0.96 ms | **+2 %** street, +2..+3 % plaza (the RSX's -1.3 ms target met: -1.6..-1.8 ms) | **hours** (a launcher default + the full gate + a PGO retrain) | low: existing code, the same commands in the same order; watch the ring's sync points, stalls | high (3.1 SE; lost on 11-17 with the old RSX thread, wins now) |
| 1. Edge (job 223, 13.8 ms of pool CPU a frame) off the CPU | measured for the skinning + decompression math (the memo removes ~2.1 ms of Edge's job time, ~4.1 ms of the pool group): **+3.43 % (SE 0.85, 24 pairs) still, +2.97 % (SE 1.28) walk; main -0.75 ms at the same clock** (contention on the shared cores, not power); all of Edge, extrapolated: main -1.5..-3 ms, frame **+5..+12 %** | GPU port **+4..+10 %** (its GPU cost ~0.2-0.4 ms of 13 + ~0.1 W, ~95 k vertices / 50 k triangles a frame); a CPU native for Edge's hottest lifted kernel 0x9C20 (~2.4 ms a frame) **+2..+4 %** | GPU: **weeks** (hand-over of the kernels, decompression / skinning / packing as compute, the RSX thread binding GPU-made buffers for the Edge ring, a check mode); CPU native: **days** | GPU: high (SPU float rules: truncation, FTZ, the estimate tables -- exactness needs float_controls RTZ or the user's OK); native: low (replay-exact, the known way) | sign high (4.1 SE + the slow-down mirror); size low (x6 extrapolation) |
| 2b. RSX: a new two-thread design (walker / recorder) | the Vulkan side = **5.4 ms** of the RSX thread (VK skip, by cycles at the same clock); SMT: **0.22 ms of RSX per ms on CPU 7** (30 % / 100 % spinner); the old designs: `PS3_RSX_SPLIT=1` **-2.5 %** (REJECT), `+PS3RECOMP_VK_BT=1` **-13.6 %** (REJECT) | beyond 2a: RSX -1..-2 ms more, **~0 %** on the street until the main thread is faster (it is the wall at ~19 ms) | weeks | high (every backend call that returns something is a sync point; labels / 0x870 / write tracking) | medium |
| 3. Cheaper calls (new calling convention) | ceiling 8.9 M instructions a frame (25 % of the lifted code); compiler-level: no PLT (hidden + -fno-plt, direct calls), no frame pointer, **ThinLTO built and measured: main cycles +0.3 %, abseq +0.10 % (SE 0.60, 8 pairs) = nothing** | a realistic convention: -3.3..-3.5 M instructions (6 % of main), main -0.45..-0.7 ms, **+1..+2.5 %** | weeks | high (every lifted function, the engine's entry points, PGO) | medium (cg1's cycles-per-instruction rate) |

**Order for steps 9-11 (sz2, by measured gain per effort):** step 9 = 2a, the recording worker on CPU 7 -- a switch that
exists, +2 % on the street and the RSX target met, needs only the gate (street, plaza, standing, replays) and a PGO retrain
with it on. Step 10 = Edge off the CPU, in two stages: first a CPU native for its hottest lifted kernel (0x9C20, ~2.4 ms a
frame) and a placement check (Edge's jobs kept off the main thread's SMT sibling) -- days, exact, they test the mechanism
the memo found (the main thread runs 0.75 ms faster without Edge's math beside it); then Edge on the GPU if 60 fps still
needs the main thread's -2.5 ms. Step 11 = the calling convention only after those (weeks for +1..+2.5 %); a new RSX split
design is not worth building now (2a takes its cheap part; the rest pays only once the main thread is faster), and the
compiler-level call fixes are done (nothing to gain).

**Order for roadmap steps 3-5 (sz1):** step 3 = S1 done properly (small: the ready ring gets a priority class for the
main thread's managers; gate it) and put S2 to the player (free). Step 4 = the main-thread code generator (S3), sized
first by a prototype (one lifter change, perf stat IPC / instructions on the main thread + an in-run A/B), because it is
the biggest ceiling (15.6 of 21.4 ms) and Edge's measurable effect (the post-Edge wait) is mostly taken by S1 at a
fraction of the cost. Step 5 = R2 (the RSX thread is the next wall: 18.3 ms) together with M8 (short job latency makes the
main thread's code savings count). Edge on the GPU (S4) moves behind S3: after S1 its remaining value is power, which
S2 shows can be bought more cheaply. The earlier plan's job-side track (M1 / M3: shorter 213 / 216 / 218 jobs for burst
capacity) is wrong: CPU removed from jobs nobody waits for buys nothing.

**GPU candidates (2026-11-19, gpu2; street, 1200 MHz, after the light tiles: ~13 ms of GPU per frame on the shared
stretch, ~12.2 on the route).** Ranked by the GPU time at stake; "exact" = the same picture by construction / by a check.

| # | Candidate | GPU ms/frame at stake | Effort | Exact? | Notes |
|---|---|---|---|---|---|
| G1 | DONE (uncommitted): light pass per 16x16 tile | measured street -4.3 (shared stretch), -5.1 (route), plaza -4.1 | -- | yes (check: 0 bytes differ in 113 M pixels, street + plaza, final code) | section 2 / 4 |
| G2 | Sun shadow copies: sample the shadow zeta itself instead of its R32F copy (3 x 2048^2 a frame) | 0.6-0.7 | medium-high | needs proof | the copy exists because the zeta is a 1280-wide buffer and the texture its 1024x1024 corner: sampling the zeta directly needs its own allocation at the map's size (or a coordinate change, not exact) |
| G3 | Box + tile passes of G1 (0.30 ms): fewer, wider fragments or one pass with shared memory (a compute pass) | 0.1-0.2 | small-medium | yes (same check) | the box pass at 288x180 is 0.2 ms |
| G4 | Depth-as-RGBA8 decodes (4.9 a frame, 0.49 ms with gaps): skip one whose depth had no write since the last decode of the same size | 0-0.2 | small | yes | every depth-writing draw invalidates them now; whether any of the five repeats is unknown |
| G5 | Shadow quality PS3 (1024) | 1.1 | setting | no (lower-resolution shadows) | section 2 table; the player's choice |
| G6 | SSAO "PS3", effects resolution "As game", texture filtering Off | 0.4-0.5 each | setting | no | section 2 table |
| -- | rejected: BARBATCH on RADV (0 ms), single-stage tile pass (section 5) | | | | |

Barriers, render-target formats (RGBA8 everywhere but the SSAO / depth scratch) and the post chain showed nothing
picture-identical to take. Per-material shader patterns were not profiled (the timestamps are per pass, not per draw: the
G-buffer and forward passes, 4.7 ms together, are where they would show); the AMD NaN rules the FP decompiler adds
(`PS3RECOMP_VK_NAN_PRESERVE`, `RSX_FP_NAN_MODE=rsx`, ...) are correctness fixes (GitHub #27) and were left alone. With the light tiles the GPU is no longer the street's second limit at 1200 MHz (~55-60 %
busy); the main thread (20 ms) is.

**Main-thread candidates (2026-11-18, main1; street, hd1: main 20.4 ms/frame busy, target <= 16 ms, i.e. -4.4 ms).**
Breakdown in section 2. Ranked by the expected saving on the main thread per frame:

| # | Candidate | Expected ms/frame | Effort | Risk | Notes |
|---|---|---|---|---|---|
| M1 | Shorter anim burst (213 + 218 + 200, ~22.5 ms of CPU): 2026-11-19 (m13) measured -- 213's lifted code is only ~1/4 of a live 213 job (the rest = DMA latency, see M8); 218 is the lever: ~18 ms/frame of pool CPU. **2026-11-19 (j218): 218 -8.6 % per job live (zero-weight shortcut, FK raw, native 0x17280; section 2 / 4) and the fps did NOT move beyond noise** (quick street -0.01 %, SE 0.61; the freed pool time becomes ready_pop spin). Left in a live 218 job: lifted rest ~27 % (flat), runtime ~22 %, clip sampler ~16 %, blend ~11 %, FK ~9 % | measured ~0 for -8.6 % (the 0.19 ms-per-ms rule of thumb predicted ~+1.3 %) | large | medium | the remaining 218 natives are overhead-bound (per-op checks, spills, estimate emulation); 0x4F60 native written, blocked by SPU_NATIVE_MAX |
| M2 | TRIED 2026-11-19 (mt2), rejected (section 5): the inline line-bit test removes 96 % of the main thread's out-of-line stores (1.92 M/s -> 72 k/s) and buys nothing measurable (b vs the same binary with `PS3_ST_LINE=0`: street main 20.82 / 20.22 ms, plaza 19.41 / 19.03); the module grows 17 %. Unmarking unheld lines: the hot pages' lines are live (thousands of reservations a second). Left: the ~1,650 marked-line stores a frame (lock + fence + two scans; 8 a second find a holder) | <= 0.2 (unproven: main1's slow-path estimate was sample skid) | medium (a per-line "held" summary the reservers keep, Dekker with the writer's fence) | medium-high (reservation protocol) | measure first: a causal switch that adds a busy wait per marked-line store, or skip notify_spus on lines no SPU ever reserved |
| M3 | Render-manager drain (204 x 520 at 18 us, 216 x 6 at 600-700 us behind barriers): 2026-11-19 (m13) DONE for 216 (0x4D80 native + vector BSP sides, -10..-16 % per 216 job live, exact) -- main / fps unchanged within noise (capacity-bound burst, section 2); left in 216: split's polygon loop, lifted 0x7C40 / 0x9DF8 / 0x6CB8 / 0x55A0 (~26 % of the job) | 216 rest: ~0.1; 204 -20 %: ~0.4 | medium-large | low (exact by replay) | SPU_NATIVE_MAX (32, spu_channels.c) is full since job216_sel_native.c: the next native needs it raised (engine) |
| M8 | SPU runtime per DMA command: the runner's staging copies (spu_wrch, 3.1 % of all samples: the out-of-line path, by its copy loop mostly wws_native.c WR()'s staging DMAs -- inferred, no call graph) and the jobs' commands (spu_wrch_cmd_fast 4.1 %), ~1/3 of both = the copy's cache misses: prefetch the next queued job's input buffers (the runner has its command list) while the current job runs; a leaner per-command path (overlay / coherency checks, bcmp) | 0.2-0.4 (1-2 ms of pool CPU in both bursts; helps 213, 204, 218, 220 at once) | medium (engine; hot functions lose their PGO profile -> retrain) | medium (DMA ordering is unchanged; exact by construction, replays) | the biggest single block of pool time (~12 ms/frame with indirect branches and wws_native_run) |
| M4 | Codegen: ctx traffic around calls (~6 % of hot guest samples) | 0.3-0.5 | large (lifter) | medium | host-stack spills (12 %) are register pressure; v20-v31 kept = no gain on SysV (section 5) |
| M5 | Codegen: VMX special-value tests | <= 0.3 | large | high (NJ / NaN exactness) | part of the 8.5 % vector/fp alu |
| M6 | DONE 2026-11-19 (pgo2, with R1): PGO retrain mg2r, build hd2 | measured 0 on the street (main 20.56 vs hd1 20.43 ms/frame, guest 4-20 s 20.51 vs 20.50), plaza -0.4 (18.98 vs 19.38) | -- | -- | the 9 changed engine functions (help_one, usleep, ppu_timebase_now, pump_messages, the crash fix's pad lock ...) have profiles again; stale after the use build: module 0, engine 1 (`main`, cold) |
| M7 | TRIED 2026-11-19 (mt2), rejected (section 5): `PS3_CPU_PLACE_MAIN=cpu` -2.1 % full window (48.94 vs 50.01 fps, n = 5 / 7), -1.0 % guest 4-20 s (n = 8) | -- | -- | -- | main's own time -0.2..-0.6 ms, but the rest loses a CPU |
| P1 | Power: the other threads' spins burn the budget the main thread's clock comes from (one clock for all four cores at the 15 W cap, section 2). First test 2026-11-19 (mt2, work/bench/mt2-poolspin.patch, `PS3_NATIVE_JOBS_POOL_SPIN`, street, 2 rounds): the pool's idle spin 3,000 -> 300 / 0 PAUSEs gives NO measurable clock (on the route 2,941 / 2,955 / 2,962 MHz, CPU 9.10 / 9.05 / 9.17 W) and guest 4-20 s 48.02 / 46.70 / 46.62 fps (n = 2 each, ~1-1.5 SE: the main thread runs more jobs itself when the pool sleeps). So a PAUSE spin costs little power here; MONITORX / MWAITX (user mode on Zen 2) would save less still | <= 0.2 (unproven; the spin's watts are small) | small-medium | low-medium | the bigger power items are the GPU's draw (clock, light tiles) and the total CPU work of the bursts |
| M2b | The ~1,650 marked-line stores a frame (stripe lock + seq_cst fence + scans of the PPU slots and SPU contexts; 8 a second find a holder): skip notify_spus on lines no SPU ever reserved (a second bitmap set before the barrier), or a per-line holder summary | <= 0.2 (unproven) | medium | medium-high (reservation protocol) | causal test first (a busy wait per marked-line store); M2's lesson: the slow-path samples were skid |
| M9 | (j218) Engine housekeeping before more SPU natives: SPU_NATIVE_MAX (32, spu_channels.c) is full with 0x17280 -- raise it (then 0x4F60, work/bench/j218-4f60-kernel.c.txt, ~0.8 % of a 218 job); and check why HEAD's engine (ft1's bench tools in, all off) replays 218 ~3 % slower than hd4's (best 107.0 vs 103.7 us; spu_jobrec_dma / spu_indirect_branch samples) before the next engine install | 0-0.1 | small | low | the replay difference may be replay-only (spu_jobrec_dma); ft1's live A/B of the tools: -0.20 % (SE 0.76) |
| -- | done / rejected: M2 inline line test, M7 PLACE_MAIN=cpu (section 5, mt2), help-peek (neutral, section 4), 216 natives (neutral, section 4), native 213 (section 5), HELP=2, THREADS=5, PLACE_MAIN=core, cross-manager priority, v20-v31 locals (section 5) | | | | |

Order after mt2 (2026-11-19): M2 and M7 measured and rejected (section 5). The main thread's work is guest code (14 ms, cache-miss bound, IPC ~1.0) and the jobs it runs or waits for; what is left with a known size: **M1 via 218** (the main thread runs ~6 of them itself: one to one, plus 0.2 per burst-ms; every ms of pool CPU saved also frees power for the one all-core clock), then M8 / M3; P1 (the spins) measured small. A PGO retrain is not needed for anything of this round (nothing kept).

Order after m13 (2026-11-19): **M2 first** (it is time ON the main thread: counts one to one, ~1 ms/frame at stake), then
M8 (runtime per DMA command, helps every job of both bursts at once), then M1 via 218; more single-job natives on the
render or anim burst buy ~0.2 ms of main thread per ms of CPU they remove (section 2).

The street's 60 fps also needs the GPU (17.5 ms/frame at 1200 MHz) and the RSX thread (17.9 ms) below 16.7 ms; the main
thread's remaining 14 ms of guest code is flat and data-cache-miss bound, so the job side (M1, M3) and the store path
(M2) are the levers with a known size.

Order after the RSX breakdown (2026-11-18, rsx1; target: a stable 60 fps, i.e. ~1.6-1.7 us of RSX thread per draw at
9,000 draws, now 2.45 us at the plaza). With the short tail working at 16:10 (section 4) the RSX thread and the main
thread are both at ~95%: RSX work alone no longer moves fps much; the main thread (PPU + jobs run in its waits) needs
its own breakdown. RSX candidates ranked by per-draw saving (plaza, ~7,600 draws; 1% of the thread = ~0.025 us):

| # | Candidate | Expected per draw | Effort | Notes |
|---|---|---|---|---|
| R1 | DONE 2026-11-19 (pgo2): mg2r profiles (mg1's 5 routes + the street, 16:10 snapshot), build hd2 | measured 0.04-0.07 us (street 2.14 -> 2.10, plaza 2.47 -> 2.40 us per draw vs hd1) | -- | fd_draw 1.0e8 / vk_fd_record 8.0e7 entries now (zero in mg1r); plaza **50.65 vs 49.73 fps (+1.8 %)**, street 46.08 vs 46.34 (= hd1, main-bound); R4 can now be built on mg2r |
| R2 | Constants by draw index + multi-draw (no per-draw set bind; consecutive draws with one pipeline and set as one vkCmdDrawMultiIndexedEXT) | **measured 2026-11-20 (r2)**: the plain tier (same constants too, 26-32 % of draws) ~0.02 us a draw (0.15 ms, built: `PS3RECOMP_VK_MULTIDRAW=2`, exact, not measurable); the full form (76 % of draws join) at most ~0.09 us a draw (RSX -0.69 ms, sizing mode 9, wrong picture) before the cost of its per-draw constant table | large (VS / FS read constants at a draw-indexed base; Vulkan-only HLSL path; shader cache key) | RADV's cost of a draw whose state did not change is ~70 ns; what it charges per draw is the two new dynamic offsets (descriptor / push-constant re-upload), which only the shader change removes -- and that is <= 0.7 ms of 19 |
| R3 | Index-cache successor prediction with two successors per entry (or a per-frame sequence) | 0.02-0.04 us | small (noinline helper, PGO-safe; 56 B of padding free in eng_ic_entry) | probe misses 2.0% + 0.6%: only 57.5% of links are right |
| R4 | dl_scan with AVX2 compares (work/bench/rsx1-dlscan-simd.patch, `PS3RECOMP_ENG_DELTA_SIMD`) | ~0.04 us | small, but changes sink_end_body's PGO hash: needs R1 | rsx_draw_delta.inc:293-298 ~2% of the thread |
| R5 | **BUILT 2026-11-20 (r8): `PS3RECOMP_ENG_R8` bit 1, default off** (section 4): descriptor sets kept across frames, a table per frame-in-flight slot, key + image serials | measured with bit 2: street RSX -0.41 ms (abseq, SE 0.05); new sets ~520-600 -> 40-69 a frame (street), 67 (plaza) | -- | by the stage marks ~-0.17 ms of the pair's ~-0.4..-0.5: the set work -0.14 / -0.36 us a texture- / program-changed draw, but the bind of a kept set +0.07-0.09 us (RADV reads the set's own memory, cold for an old set); next: keep the recently bound sets warm or make fewer distinct sets |
| R6 | Fetch vertices straight into the arena (no staging memcpy) | ~0.03 us | medium | memcpy of staged vertices / indices 1.4% |
| R7 | Push constants for the per-draw offsets (item 4) | < 0.06 us | large | bounded by NOBIND (section 5) |
| R8 | **BUILT 2026-11-20 (r8): `PS3RECOMP_ENG_R8=3`, default off** (section 4; profile in section 1 "Texture- and program-changed draws"): R5 (bit 1) + the fragment program's structural memo (bit 2: 96 % of the ~190 whole analyses a frame skipped) | measured: street RSX -0.41 ms (abseq, SE 0.05), -0.51 (in-run still, SE 0.13); spot 2 standing fps +1.96 % (SE 0.62), RSX -0.46; quick street abseq +0.89 % (SE 0.42) | -- | of r2's ~3.4 ms estimate ~0.45 ms was exact and buildable: the rest of the texture-changed draws' cost is a new mesh's vertex work (1.1-1.35 us) and the first bind of each texture in the frame, and the program-changed draws' a new pipeline bind and new layout |

Item 6 (graphics thread +1.4% with t13d / `J204_TYPES`): the rb0 A/B for it was cut short (mgPr install) and 5 of 8
runs left the route; still open (cheap: mgPr vs mgPr `J204_TYPES=0x5`, >= 4 clean rounds). Then (c) SPU leftovers:
job 223 Edge (15.6 ms/frame, the biggest job), 218, 204 declines (item 2), 220 / 213 / 216; (d) Edge on GPU only with
a new idea (section 5); (e) main thread (now co-limiting), GPU / power. Items 0, 1, 1b and 3 are done.

0. (player's request, 2026-11-18, next agent after the job 204 fix) Test upstream v0.6.x separately: upstream
   (origin = SamiEnazi/infamous2-port) went v0.5.7 (our base, a9716880) -> v0.6.0/0.6.1/0.6.2 (f746fc6): 171 files,
   +21.9k lines; claims +30% fps at 4 cores / 8 threads and +75% at 4c/4t on an i5-13600K (desktop, Windows), slowest
   1% not better. It includes a native WWS job manager (engine/libs/spurs/wws_runner.c, wws_native.c, wws_njob.c),
   native jobs 208/209/210 + cull_core.h, native_218.c, spu_avx2.h, inf2_dlogic.c, vm_guard.c, sharper shadows
   (rsx_shadow_res.inc), MSAA (off by default). Plan: separate worktree + build dir; add only our measurement commit
   (cb44e50's engine part: frame-stepped clock, thread names, DMASTAT) so the det bench applies; same plaza, same
   player settings, GPU 1200; compare against the dev build (and the installed 4cabf54). If upstream is clearly
   faster on the Deck, move the Deck work onto upstream (our natives 204/210/218/220/223 vs theirs: keep the faster
   exact one per job).

   **Result (2026-11-18): upstream v0.6.2 is 28% slower on the Deck (30.1 vs 41.8 fps), but its job side is much
   cheaper.** Tree `infamous2-port-upstream`, branch `upstream-test` (no upstream tracking): f746fc6 + e88e22c (our
   measurement engine part, Linux thread names only, no placement) + d4450b2 (`PORT_C_EXTRA`), no PGO, znver2;
   copy in `work/port/up62/` (engine exe + `libInfamous2Game.so`). v0.6 needs
   `GLIBC_TUNABLES=glibc.rtld.optional_static_tls=1048576 PS3_STATIC_TLS_RETRY=1`, else it re-execs and shows up
   as "exe" (invisible to `pgrep -x Infamous2Recomp`, budget.py, the lock checks). Isolated with
   `PS3RECOMP_VK_SHADER_CACHE` / `XDG_CONFIG_HOME` / `XDG_CACHE_HOME` in `U/work/sandbox`. Upstream picks
   `PS3RECOMP_SHADOW_RES=1` on the Deck by itself (1024 maps, = ours); its FBF1X / BARBATCH are off on AMD.

   | ab62 (4 rounds) | fps | main / rsx / spu ms/frame | GPU | W | p99 | >33 ms per run |
   |---|---|---|---|---|---|---|
   | upstream | 30.10 (sd 0.41) | 28.6 / 32.2 / 60.6 | 16.0 | 15.9 | 38.2 | ~810 |
   | t13g | 41.83 (sd 0.84, run 1 off-route) | 18.7 / 21.0 / 96.0 | 15.2 | 15.0 | 27.9 | 4 |
   | fs3 | 41.02 (sd 1.71) | 19.0 / 21.9 / 98.2 | 15.2 | 14.9 | 28.3 | 3.8 |

   * Upstream's limit is the RSX thread (97% of a CPU). Decomposition (`abx62`, 2 runs each): t13g with
     `PS3RECOMP_WTRACK=0` 33.75 fps / RSX 28.2 ms (upstream's `rsx_wtrack.c` is Windows-only); t13g with
     `PS3_CPU_PLACE=off` 37.8 fps / RSX 24.9 ms (upstream has no Linux placement); upstream pinned with taskset
     31.45 fps / RSX 30.6 ms; the rest (~2 ms) = PGO + our RSX commits. Upstream with 4 pool threads 30.05 fps.
   * Job side: SPU CPU 60.6 vs 96.0 ms/frame. Upstream runs 2 pool threads (87-100% busy) plus jobs on the main
     thread in its waits (7.5-10 of its 28.6 ms). Per job (`js62`, ours -> upstream, ms/frame): 218 20.5 -> 15.2,
     223 19.1 -> 15.5, 204 16.6 -> 11.2 (theirs = v0.5.7's native), 220 13.1 -> 9.1, 210 11.6 -> 2.4 (whole-job
     native), 213 8.3 -> 5.7, 208 2.1 -> 0.4, 212 2.0 -> 1.0, 209 0.85 -> 0.2; all 109 -> 68-74. Caution: same-code
     jobs being 25-40% shorter there is partly the setting (2 threads vs 4, so less SMT / cache sharing, and 30 fps
     instead of 42); only a merged build tells how much is real.
   * Merge dry-run (deck-perf + f746fc6): text conflicts in 2 files only, `vk_overlay.cpp` (our Far shadow row vs
     their MSAA rows; their menu moved to `vk_overlay_menu.inc`) and `vk_threaded_rec.h` (1 include hunk). Overlaps
     git does not see: job 218 entries 0x16320 / 0x17780 / 0x18B80 registered twice (our job218_native.c, their
     native_218.c); with their runner on, 208/209/210 run as whole-job natives (our nx_job208/209 and the j210
     walker unused; their job212.c is a stub, 212 stays lifted + our nx hook); their 204 = v0.5.7 (ours kept);
     201/211/220 ours only. The module split needs PGO
     retrained (`PORT_PGO` = module, `PORT_ENGINE_PGO` = engine) and the GLIBC_TUNABLES line in play.sh / bench.
   * Decision: do not install v0.6.2. Try moving the Deck work onto upstream in a test branch (item 1).

1. Merge test (next agent): deck-perf + upstream f746fc6 in a separate worktree / branch, keep our Linux RSX
   pieces (write tracking, placement, RSX commits), place their pool threads, per-job A/B ours vs theirs (exact
   only), pool thread count 2/3/4. Accept only if it beats t13g by the acceptance rules; then PGO retrain on the
   winner (item 3).

   **Result (2026-11-18): the merge wins against its fair baseline; it ties t13g without PGO.** Branch `deck-merge`
   (tree `infamous2-port-merge`, pushed to fork): 93a4593 merge, 5dfb0b2 job 218 check scratch on the heap (module
   static TLS), f75d36e + 865ef66 `J218_PICK=<blend><pose><palette>` (o = ours, t = theirs, default `ttt`: -13% per
   job 218, replay 134.5 vs 150 us), b529db1 Far shadow detail in their whole-job 210 (`g_j210_shadow_lod_k`),
   f9bbfd8 runner pool threads named `ps3-spuj<n>` (SPU role: CPUs 0-5, bench group "spu"), 36b24fb + 60870c0
   play.sh (GLIBC_TUNABLES line; `PS3_NATIVE_JOBS_THREADS=4` unless set, the exe default is still 2). Exe copies
   `work/port/mg/` (engine + module) and `work/port/Infamous2Recomp.dpNP` (deck-perf 306f6b1, no PGO).
   * Native registry: `spu_native_entry` runs the first registered native for an address (module link order), a
     declining one falls to the lifted code; a second native is never tried. Their whole-job natives:
     `PS3_NATIVE_CULL=0|1|2|<list>` (default 1). Their runner runs jobs on host SPU contexts through the same
     native hooks and MFC / atomic paths, so our per-function natives (204, 218 extras, 201/211/212, 216, 220,
     223) run under it; job 204 accepts 94.5% live as before. Our wtrack, rsxcore placement, frame clock live.
   * Choices (2 runs each): pool threads 2 / 3 / 4 = 37.75 / 40.75 / 41.00 fps (4); main thread running jobs in its
     waits on vs off 41.7 / 41.9 (kept on, as upstream); 210 their whole-job vs our walker: SPU 74.9 vs 83.9 ms
     (theirs); 208/209 theirs vs our nx: equal (theirs, replay-exact).
   * Exact: replays rec-204b/sel (FULLPUT) 1960/1960, rec-210-218 210 100/100 and 218 102/102 (ooo and ttt),
     rec-223 150/150, rec-220-211-208 211 / 220 100/100; new recording `mgrec` (1,800 jobs by the merged runner,
     natives off): 204 / 209 / 210 / 212 / 218 300/300 each, their 208 / 209 / 210 natives 300/300. Live checks:
     their 218 0 of 3.8 M; their verify 210 0 of 89k, 208 0 of 80k, 209 0 of 26k (209 verify only with our nx_209
     off: it compares an LS area nx_209 does not write). Our nx_208 fails every replay in t13g / dpNP too (replay
     tool limit, not new; unused under the runner). Screens: same spot, view, shadows, lighting as t13g; the window
     is 1152x718 (upstream's), so no pixel diff. 32 merged-build runs, no crash or hang.

   | ab3 (4 rounds) | fps (sd) | main / rsx / spu ms/frame | GPU | W | p99 | >33 ms per run |
   |---|---|---|---|---|---|---|
   | mg | 42.12 (0.54), 4 clean | 20.48 / 22.68 / 77.2 | 15.36 | 14.4 | 27.4 | 2.2 |
   | dpNP | 38.33 (0.74), 3 clean | 20.94 / 23.34 / 103.9 | 15.23 | 14.7 | 30.3 | 16.0 |
   | t13g | 42.13 (0.86), 3 clean | 18.60 / 20.99 / 95.8 | 15.19 | 15.0 | 27.7 | 6.7 |

   (I recomputed p99 / >33 ms from the playlogs: identical.) mg vs dpNP (both without PGO): fps +9.9%, SPU -25.7%,
   total CPU -18.5%, p99 30.3 -> 27.4 ms, frames > 33 ms 16 -> 2.2 per run. mg is now RSX-bound (95.5% of a CPU,
   pool 75-78% busy); its RSX +1.7 ms vs t13g is the PGO gap (dpNP 23.34 vs t13g 20.99). Per job (js1, mg vs
   dpNP): real savings are the whole-job natives (210 11.9 -> 3.2, 208 2.2 -> 0.5, 209 0.9 -> 0.2 ms/frame), their
   218 (19.5 -> 18.0) and the runner on short jobs with the same code (204 34 -> 25 us per job, 213 -20%, 201 -25%,
   212 -36%); 223 / 216 / 220 / 211 savings seen in the upstream build were its 2-thread, 30 fps setting.
   Total job time 112.5 -> ~92 ms/frame. Risks: Windows build of the module lacks import slots for our natives'
   extra engine calls (untested); v0.6's play.sh moves settings / mods / spots / shader cache into the port folder
   (matters at install).
   * Decision: continue on deck-merge. Next (item 1b): PGO retrain on it, long standing run (rule 3), final A/B vs
     t13g; if it wins, deck-merge is merged into deck-perf.

1b. PGO on deck-merge (next agent): train module (`PORT_PGO`) and engine (`PORT_ENGINE_PGO`) profiles on the
   merged build (work/bench/pgotrain3.sh adapted, new profile names, the 4-thread runner), rebuild, check the
   stale-profile warnings are gone, det A/B mg-PGO vs mg vs t13g (>= 4 rounds), a long standing run (30+ min,
   real clock, player's settings), the replays again on the PGO build.

   **Result (2026-11-18): accepted, merged into deck-perf (1f22354).** Profiles E/work/pgo/mg1-{module,engine}.profdata
   (training: spot 2 spin, spot 1 standing, video A/B, plaza) and mg1r-* (training x3 + deck.profdata real play; only
   529 module / 188 engine functions gain from real play, most lifted functions changed their hash in v0.6). Stale
   warnings: old t13g 13 functions (11 hot); mg1 / mg1r: module 0, engine 1 (`main`, cold). Replays on mgP and mgPr:
   the same pass table as mg (208 0/100 = the known nx_208 replay limit, 100/100 with `PS3RECOMP_NATIVE_J207=0`).

   | ab4 (8 rounds) | clean | fps (sd) | main / rsx / spu ms/frame | GPU | W | p99 | >33 / >50 ms per run |
   |---|---|---|---|---|---|---|---|
   | mgPr | 4 | 48.90 (0.35) | 18.70 / 19.47 / 71.1 | 15.10 | 14.6 | 23.8 | 1.0 / 0 |
   | mgP | 5 | 49.14 (0.32) | 18.89 / 19.33 / 72.4 | 15.19 | 14.9 | 24.2 | 1.8 / 0.6 |
   | mg | 6 | 42.52 (0.55) | 20.27 / 22.44 / 75.0 | 15.46 | 14.5 | 26.7 | 1.8 / 0.2 |
   | t13g | 5 | 41.76 (0.71) | 18.78 / 21.11 / 96.9 | 15.26 | 15.0 | 27.4 | 2.4 / 0 |

   (I recomputed every run's fps / p99 / >33 ms from the playlogs: consistent.) Discarded (off the route at the
   Hank's wall): mgP-3, mgPr-3/5/6/8, mg-7. mgPr and mgP are equal within noise; mgPr chosen (real-play coverage,
   long run done on it). Still RSX-bound (~95%). Risks: profile covers 5 city routes (combat / missions / cutscenes
   cold: a real-play session with the instrumented build would fix it); Windows module build untested; v0.6's
   play.sh moves settings.ini / mods.ini / spots.ini / the shader cache into the port folder (install step).

2. Job 204 remaining declines (5.5% of calls, t13d): type 4 (18.7k per run, handler ~3,650 instructions + ~2,600
   in callees: poor value), type 1 slots 6/8/9 (5.9k; 0x11080 sRGB->linear pow 2.4 and 0xA4A8), FB_STALE (material
   reads past the fetched material, 14.7k type 0 + 10.9k type 1 + 6k type 2), FB_FPUPLOAD 26.6k, FB_OP11B 20.7k.
   Recording: `<player>/native/recordings/rec-204b/jobrec` (8,000 calls), subsets `sel` (1,960), `sel0..sel3`.
   Details of the handlers and of 0x69B0 / 0x4740 / 0x5F38: work/bench/NOTES.md (2026-11-18 entries).
3. (superseded by 1b on deck-merge) PGO profile is stale: 13 hot functions now compile without profile data (job 218 blend_group, job 204 run /
   publish / emit_vec, j210_walker, f_7C18). Retrain (work/bench/pgotrain3.sh, new profile file name) and A/B.
4. (bounded 2026-11-18 by NOBIND, section 5: < ~0.5 ms of 19; see R2 / R7 above) Graphics thread: per-draw constant offsets as push constants (descriptor set only rebound when textures
   change): estimate revised to ~3% RSX (RADV already passes dynamic UBO offsets through its push-constant
   area, so the saving is only the bind/flush difference). Needs the HLSL generators (rsx_vp_decompiler.c
   emits `vp_c[(N + aK.c) & 511u]` / `vp_c[N]`, rsx_fp_decompiler.c `fp_constants[N]`, plus vp_posscale,
   vp_posoffset, fp_alpha; the same HLSL feeds D3D12/Metal, so Vulkan-only), the guest set layout
   (rsx_vulkan_backend.c ~3410, bindings VPCONST/PSCONST UNIFORM_BUFFER_DYNAMIC), 7 bind sites and a
   shader-cache key bump. Validate with det-bench screenshots. Low priority for the gain.
5. Job 218 FK / clip sampler widened like the blend: ~0.5-1% SPU.
6. Graphics thread +1.4% with t13d (not consistent between batches): check with a longer A/B (2026-11-18: rb0 cut
   short, inconclusive; see the table above).
7. Large, risky: WWS job manager natively (~7% SPU); Edge geometry on the GPU (~16% SPU).

**Edge on the GPU, step 1 (edge1, 2026-11-23; design docs/EDGE_GPU.md, NOTES.md "Edge on the GPU, step 1").** Mapped,
not built. Job 223 claims segments from per-batch work queues, and per segment decompresses (0x4448), skins (0xD0A8),
pushes shadow casters along their normals (0x41F8), decompresses indexes (0xC7B8), culls (a no-op: mesh trimming is off
by default), packs the vertices to the RSX formats (0x9780; **0x9C20 = the float3 + 2 x X11Y11Z10 pack**) and PUTs
indexes and vertices into its SPU's ring in RSX local memory. **The job writes each segment's RSX commands itself** into
a hole of the PPU's command block (vertex arrays 0 / 2 / 9, index array, draw, a semaphore release = the ring's read
position, NOP fill); the RSX parks at the hole until then. Nothing but the RSX reads the output; the matrices come from
job 218. Deck preset, street / plaza: Edge = **17.8-18.5 / 16.7-18.1 ms of pool CPU a frame** (~500-600 segments, ~100 k
vertices, ~150 k triangles): math 8 ms, packing 2.4 (0x9C20 2.2), the job's DMA / ring / command code 2.6, the runtime
under it 4-5. And **the RSX thread spends 3.2-3.9 ms a frame on the Edge draws** (27-28 % of its draw time, 0
vertex-cache hits: the ring moves). Design: keep the job's control flow, labels and holes; snapshot each segment's
inputs instead of decoding; a compute pass (RTZ + FTZ float controls: RADV has both) makes the attributes in the draw
engine's decoded layout; the draw engine binds them as a second vertex binding and fetches only the static attributes
(cache hits). Mode 2 compares. Step 2 stage A (~11-17 days): ~9-10 ms of pool CPU and ~1.5-2.5 ms of RSX thread a
frame; then the input DMA (stage B, ~2-3 ms) and the indexes (stage C, ~1 ms + RSX). Working estimate +5..+10 % on the
street, more where the RSX thread paces. The old `PS3RECOMP_EDGE_GPU` (cull only, section 5) needs a new name first.

**Edge on the GPU, step 2 part A (edge2, 2026-11-23; branch `edge-gpu`, docs/EDGE_GPU.md section 8, NOTES.md "Edge on the
GPU, step 2 part A").** Built, default off. `PS3RECOMP_EDGE_GPU=1`: per segment the job 223 rewrite copies the inputs
(streams, weights, matrices) into an upload ring, skips the decompression, skinning, normal offset, packing and the vertex
PUT, and publishes a record keyed by the ring offset; a compute pass (fp32 round-toward-zero + flush-to-zero float
controls, the estimates in integer code) makes the attributes; the draws read them through a second vertex binding. The
indexes, the ring and the hole's commands stay the job's. `=2` checks: **bit-exact** on the street (250 k segments,
61 M vertices) and the plaza route (1.47 M segments, 279 M vertices). Deck preset, same build, paired runs: **quick
street +7.3 %** (47.8 -> 51.3 fps; main -1.3 ms, RSX -1.4, pool -7.7, GPU -0.5, p99 -3.0 ms), **plaza route +6.7 %**
(52.9 -> 57.0; main -1.1, RSX -1.2, pool -7.0). Mode 0 vs the installed build: -0.01 % (SE 0.6). 1-3 % of segments (other
output formats) stay on the SPU. Not retrained: vk_eng_draw_ex_body and four lifted job-223 functions lose their PGO
profile. The old cull-only switch is now `PS3RECOMP_EDGE_GPU_CULL`; the step-1 `PS3RECOMP_ENG_EDGESTAT` is removed.

**Edge on the GPU, parts B + C and the candidate edge3c (edge3, 2026-11-23; branch `edge-gpu`, docs/EDGE_GPU.md section 9,
NOTES.md "parts B + C and the candidate").** Part B: the job no longer fetches a GPU segment's vertex streams and skin
weights (a stream cache on the GPU side, keyed by guest EA + size); the matrices and descriptors are still fetched, at
the job's moment, through the DMA engine's own GET. Part C: no index decompression and no index PUT (an index-list
cache; the draw engine builds its index buffer from it and keeps it resident). Both caches are validated by rsx_wtrack
page protection (an entry is used only while its pages stayed unwritten). `PS3RECOMP_EDGE_GPU_CACHE=0` = part A.
Mode 2 (bit-exact, cache audits 0 differences): quick street, plaza route 1.67 M segments, the opening's cutscenes
2.0 M. Hit rates 99.94-99.99 %. PGO retrained (mg7r: mg6's routes, the Deck preset, `PS3RECOMP_EDGE_GPU=1` in every run);
tools/play.sh on `edge-gpu` turns the switch on. Deck preset, 1280x800, frame-stepped: B + C over part A **+1.96 %**
(quick street, SE 0.62; pool -2.6 ms, RSX -0.6); mode 1 vs mode 0 same build **+8.0 %** street, **+9.5 %** plaza (high
state); **candidate vs installed wide4 +8.3 %** on the quick street (SE 0.9; main -1.2 ms, RSX -1.9, pool -10.2, p99
-2.8); plaza on the real clock (high state) +12.3 %; standing 300 s at the cap 59.96 vs 59.77 fps, worst frame 28 vs
33 ms; mode 0 vs wide4 +0.05 % (SE 1.8); replays identical to wide4's (valP2 set; edge1's 218 + 223 recordings 600/600
with FULLPUT). 75 min of mode 1, no error. Caveat for benches: the plaza route ends at Hank's wall instead of the plaza
when its first seconds run faster than ~54 fps (B + C: 10 of 16 frame-stepped runs; slowed back to mode 0's pace by a
flip delay: 1 of 4; other builds 2 of 24): compare plaza runs only within one end state.

**Cutscene check, GPU-bound frames, hitches (st1, 2026-11-24; branch `edge-gpu` 0dac67a / f0c0f8a / 9da4525, not
pushed, not installed; docs/EDGE_GPU.md section 10, NOTES.md "Cutscene check, GPU-bound waits, area-load hitches").**
- Cutscene pictures, Edge on vs off: a frame-exact capture (`PS3RECOMP_SHOT_SEQ`) and a pixel compare were built, but
  two mode-0 runs of the opening do not repeat each other (they drift from frame ~7 even with the stepped clock, a
  stepped audio clock and a quantized clock: diagnostics kept out of the tree), so there is no frame-exact verdict;
  mode 0 vs mode 1 differs no more than mode 0 vs mode 0, and no anomaly was seen. The odd draws can write pixels in
  mode 0 (depth off, RGBA on): `PS3RECOMP_EDGE_GPU_ODD=1` (default off) keeps a mesh an odd draw read on the SPU path,
  so the ring holds mode 0's bytes there (opening: odd draws on GPU segments ~100 k -> 39; street cost -1.0 %, SE 0.7).
- GPU-bound: hd8 does not lose. Deck preset 800p (the realistic setting): mode 1 53.1 vs mode 0 49.4 fps, the GPU at
  11.7 ms either way. 1080p 16:10 stress copy (render scale 1.5, FSR, SSAO 2): mode 1 vs mode 0 +1.4 % (SE 0.5), vs hd7
  (wide4) +1.7 % (SE 0.5); in-run standing (GPU-bound) equal fps, GPU +0.1 ms (noise), CPU -20 ms a frame. The Edge
  dispatch costs ~0.2 ms of GPU a frame (now stamped). hd8's extra "fif" waits are the CPU finishing earlier and
  waiting; the player's 20-fps stretch was a GPU-heavy place with the session's least Edge work.
- Hitches while streaming, Deck preset: the street (full route) and the plaza have no in-play frame over 50 ms on the
  real clock (one 50 ms frame in 12 runs), only the load's first frames (262-292, 135-143, 117-123 ms; plaza 239-248,
  114-116), in hd7, mode 0 and mode 1 alike; Edge's cache fills sit in the load's first frame (645 fills, 22 ms of pool
  time over 4 threads), none in play. In the load's frames the RSX thread is busy (~268 ms in user mode, 12 page faults
  a ms in an unsymbolised driver library); no cheap fix was found for them.
- The player's own logs show one renderer stall the bench does not: 45 batch-arena overflows since 15 Nov (39 on the
  first world frame after a load: frames of 350-906 ms; 6 in play: 62-224 ms), each a submit-and-wait of the whole GPU.
  Fix (f0c0f8a, `PS3RECOMP_VK_ARENA_FLOOR_MB=64,16` and `PS3RECOMP_VK_ARENA_PREGROW=1`, both default; `32,8` + `0` =
  before): larger first sizes for the vertex / index arenas, and each slot's arenas grown while idle when the last frame
  used more than 5/8 of them. Forced on the bench (floors 8,2): the second load frame's overflow (the other slot) is
  gone; fps cost on the quick street: -0.7 % (SE 0.7, 9 pairs): none measurable.
- Candidate edge4g (HEAD 9da4525's code; engine daa45532..., module 747e0bd4...): vs edge3c (hd8) +1.0 % (SE 1.0, 5
  pairs, measured on edge4f = the same code without the pre-growth's flush counting). Not installed.

**The plan from 2026-11-24 (agreed with the player; goal: past 60 fps at the Deck preset, 800p).** Where hd8 stands
(quick street, 800p, frame-stepped): 52.4-52.9 fps = 19.0 ms a frame; main thread 17.5 ms busy (the wall), RSX 14.5 ms,
GPU ~11-12 ms, job CPU ~65 ms a frame on the shared cores. 60 fps on the street needs ~+14 %. At the player's 1080p
the GPU is the wall (~43 fps standing on the street) and none of the steps below lifts it to 60; that needs GPU work.

What Edge taught: CPU work removed from the shared cores speeds up the main thread (Edge: pool -10.4 ms -> main
-1.3 ms, frame +8 %, through contention on the SMT siblings and the 15 W budget). So the direction is "less CPU work":
on the GPU only for a job whose output only the GPU reads (Edge: 10 ms of CPU -> 0.2 ms of GPU), otherwise as native
CPU code. Job CPU a frame (street, 19 Nov, m13 runner stats; to re-measure on hd8): 218 animation ~18 ms, the job
runtime's own overhead (DMA commands, M8) ~12, 204 render lists ~9.4 (output read by our CPU RSX thread: no GPU), 220
collision queries ~8.4 (sz3: not a BSP walk; the PPU reads its results through an atomic reservation, so it stays on the CPU), 213 game logic ~5.6 (branchy, the main thread waits: no), 216
render manager ~4.3 (no). Job 218 is the one Edge-sized candidate left; its 19 Nov speed-up of 8.6 % measured 0
(SE 0.61), which at Edge's rate (~0.13 ms of frame per ms of job CPU) was ~+1 % expected: within the noise, not a
verdict.

1. **Measure (1-2 days, agent next):** a sizing pass on HEAD (edge4g): the frame's parts again with Edge on; Edge's
   CPU left exactly (job 223 in mode 1: control code = part D, the cache lookups, the segments still on the SPU path);
   skip tests (like sz2's `PS3_DBG_EDGE_SKIP`) for 218, 220 and the runtime overhead = the most each could give;
   who reads 218's output (Edge only, other jobs, the PPU's code) = GPU or native CPU. Small items in the same round:
   `PS3RECOMP_EDGE_GPU_ODD=1` by default in the launcher (the player wants the exact match; try to make it cheaper than
   -1 %), a PGO retrain, a candidate and its check against hd8 (800p; the 1080p copy as the stress test).
2. **Finish Edge (about a week):** part D (the control code natively: claims, ring, commands; it talks to the game's
   job system on the CPU, so native code, not GPU), the cheaper cache hit path, the other output formats on the GPU.
   Expected +1..+2 % (step 1 gives the size).
3. **Job 218 off the CPU (weeks), if step 1's skip test pays:** on the GPU if only the GPU reads its output (then the
   bones never leave the GPU: 218's output feeds Edge's skinning), else a native CPU job (AVX2, exact as the 218 blend
   in a77dd5a). Expected +8..+10 % if it behaves like Edge: low confidence until step 1.
4. **The small speed-ups, one round each:** M8 (+0.7..+1.4 %), the calling convention (+1..+2.5 %, weeks), PGO
   retrains with each candidate.

Sum of 2-4, if step 1 confirms 218: the street around 60-62 fps at 800p (possible, not proven); the plaza (55-58 now)
past 60 earlier. Parked: the load's first frames (driver page faults), a frame-exact cutscene test.

**Step 1 done: the sizing on hd8's code (agent sz3, 2026-11-24; NOTES.md "Step 1: sizing on hd8's code (agent sz3)";
EDGE_GPU.md section 11).** Build edge4g = HEAD's code with PGO mg7r, the Deck preset at 800p (the panel's fullscreen,
`window swapchain 1280x800`), quick street guest 4-20 s, frame-stepped, HUD on, GPU 1100 MHz, Edge on.

*A. The frame (4 paired runs, mode 1).* 51.98 fps = 19.24 ms. The main thread is the wall: 17.9 ms of CPU, of which (one
timeline run, 19.00 ms frame) own code ~12.6 ms, the 218 jobs it runs itself 1.6 ms, job waits 3.4 ms (running jobs in
them 1.1, spinning 2.4; ended mostly by 213 tokens 0.93 ms and the 204 drain 1.46 ms), off the CPU 1.4 ms. RSX thread
14.5 ms, GPU 11.8 ms + the Edge dispatch 0.26 ms. Socket 15.0 W (CPU 9.6, GFX 2.2), cores ~3,065 MHz. Job CPU 57.8 ms a
frame: 218 15.7, 204 10.9, 220 7.3, 223 5.4, 213 4.3, 216 3.4, 210 2.6, 201 2.3, 200 1.4, 212 1.3, the rest 2.5. Of the
pool's CPU the SPU runtime under the jobs is ~15 ms (perf: DMA command path 8.9 ms, dispatch 3.7, the runner per job
2.4): M8's "~12 ms" of 19 Nov.

*B. Edge's CPU left.* Job 223 5.4 ms a frame in mode 1 (16.9 in mode 0): the plan and cache lookups 1.45 ms (0.6 of it
the plan's GETs), control code 1.6 (segment loop / claims 0.55, ring + RSX commands 0.53, DMA lists + descriptors 0.53),
matrices 0.43, hooks 0.19, output-compression control 0.13, SPU-path kernels 0.07 (the 1.5-1.8 % of segments in other
formats), the runtime under it ~1.6. Step 2 can reach ~3-4 ms of it: ~+2..+3 % (estimated).

*C. Skip tests (in-run A/B, street standing; bench hooks work/bench/sz3-hooks.patch).*

| Test | fps | main ms | pool ms | Note |
|---|---|---|---|---|
| Job 218 skipped, frozen pose re-rooted at the character's place (4 pairs, before the game broke) | **+12.1 %** (SE 1.1) | -2.0 | -12.4 | a frozen pose for ever breaks the game logic (null reads, a hang) |
| 218 skipped in 59 % of its jobs (refreshed every 70 ms; 8 pairs) | **+9.0 %** (SE 1.2) | -1.54 | -8.2 | the game ran on; plaza walk (65 %): +5.5 % (SE 1.2) |
| 218 run twice (exact, +100 % of its work; 8 pairs) | -14.6 % (SE 0.5) | +3.14 | +11.3 | |
| 218 +60 us a job as a PAUSE spin (4.0 ms) | -1.7 % (SE 1.1) | +0.35 | +1.4 | a spin reads ~3x lower than real work |
| 220 +40 us a job as a spin (2.9 ms) | -0.7 % (SE 1.0) | +0.15 | +1.0 | within noise |
| +25 ns spin per SPU MFC command (52,949 a frame, ~2.9 ms) | -1.0 % (SE 0.8) | +0.17 | +0.7 | within noise |

Real job work costs the frame 0.17-0.19 ms a ms in the speed-up direction (0.25 slowing down). All of 218 is worth about
**+12..+15 %** on the street at 800p; 220 and a quarter of the DMA path only by analogy (estimates): ~+5..+7 % and ~+2 %.

*D. Who reads 218's output.* Edge (its skinning matrices), job 204 (skinning and world matrices) and the main PPU thread's
game code every frame (world matrices most, also skinning, the extra floats and the capsule records; eight lifted
functions, e.g. func_00294BB8, func_0032557C, func_004AB698; it also writes some of those bytes). The RSX, the other PPU
threads and every other job never touch them (a census of every SPU GET and a page-protection census of every other
access). So 218 cannot go to the GPU alone: step 3 is a native CPU job (AVX2, exact).

*E. The small items.* (1) `PS3RECOMP_EDGE_GPU_ODD=1` is the launcher's default (88efe32). Its cost by counting: 0.3-2.5
segments a frame kept on the SPU path, <= 0.07 ms of CPU, <= ~0.1 % (estimated); measured on the candidate ODD 0 vs 1
+0.71 % (SE 0.49, 6 pairs), with st1's 5 pairs -0.07 % (SE 0.48, 11 pairs): nothing to make cheaper on the benches (only
the opening's busiest cutscenes keep up to ~130 segments a frame, ~3.5 ms of CPU). (2) PGO mg8r = the mg7r recipe with
`PS3RECOMP_EDGE_GPU=1 PS3RECOMP_EDGE_GPU_ODD=1` in every run, raws and profiles in work/pgo-edge4 (a real directory); the
street run left the route once although steered and was run again. Stale after the use build: the engine's `main` only;
job 223's and edge223's TUs none. (3) The candidate **work/port/edge4p** (engine fe1acff9..., module 9fc04452...)
against hd8 (edge3c), the Deck preset at 800p:

| Check | Result | main / RSX / pool+SPU ms (c - hd8) | GPU ms | p99, > 33 / > 50 ms a run |
|---|---|---|---|---|
| Quick street, 8 pairs | -0.25 % (SE 0.47), 53.09 -> 52.95 fps | +0.08 / +0.10 / +0.14 | 11.72 / 11.73 (+0.26 dispatch) | 30.1 / 31.1; 3.6 -> 3.3, 1 -> 1 |
| Plaza route, 6 pairs (two end states) | low state -1.1 % (SE 1.4; n 5 / 3), high -1.4 % (1 / 3 runs); same-state pairs +1.5, -1.5 % | about equal within each state | 10.8 / 12.0 (low / high) both | 17-22; 0-1, 0 |
| 1080p 16:10 copy (GPU-bound), 6 pairs | -0.03 % (SE 0.20), 43.70 -> 43.69 | +0.01 / -0.04 / +0.35 | 22.28 / 22.26 (+0.22) | 34.4 / 35.5; 4.5 -> 5.3, 1.0 -> 1.3 |

As fast as hd8 within noise everywhere; it adds the exact odd draws, the arena fix (f0c0f8a) and today's PGO. Not
installed.

*Recommendation.* Step 3 next, as a native CPU 218: it is the biggest lever left (all of 218 ~+12..+15 % at 800p, by the
skip test), its output must stay on the CPU (D), 8.6 of its 13.0 ms of own code are natives already and 4.4 ms are 170
flat lifted functions plus 3.3 ms of runtime under it; a whole-job native could take -5..-9 ms of job CPU = ~+5..+8 %
(estimated, weeks). Step 2 (finish Edge) is ~+2..+3 % (estimated) for about a week, lower risk; either order works. After
218: 220 natively (collision queries the PPU reads; ~+5..+7 % if it all went, by analogy: an estimate) and M8 (the DMA
command path, 8.9 ms a frame; ~+2 % for a quarter of it, estimated). With step 3 at +5..+8 % and step 2 at +2..+3 % the
street goes from ~52 to ~56-58 fps at 800p; 60 needs 220 or M8 as well.

**Step 2 done: finishing Edge (agent fe1, 2026-11-24; branch `edge-gpu` 36f5068 / 8692445 / 2e0ddaf / 1cd60de / 8e86fd8 + the docs, not pushed,
not installed; docs/EDGE_GPU.md section 12, NOTES.md "Step 2: finishing Edge (agent fe1)").** The Deck preset at 800p
(`window swapchain 1280x800`), quick street guest 4-20 s, frame-stepped, HUD on, GPU 1100 MHz, Edge on (ODD=1).

*Piece 1, part D: job 223's loop as native code.* main's loop head (0x6020) is a native chunk: each pass reads the work
queue, the segment's record, config and descriptors from guest memory, applies the plan's rules and the caches, claims
the segment (a lock-line update, only if still the one it read), snapshots the matrices with 0x5490's math (camera,
extra matrix) and 0xD0A8's layout, allocates in the ring, publishes the record and PUTs the hole (the job's commands
byte for byte: vertex arrays from the output descriptor, draw packets, the label's semaphore, the 128-byte-line
splits, the NOP). Any other segment goes to the unchanged lifted pass before it is claimed (~2 %).
`PS3RECOMP_EDGE_GPU_NATIVE` 1 (default) / 0 (edge3's path) / 2 check / 3 mixed. Same build, 8 pairs: job 223 **5.41 ->
3.42 ms** a frame, pool + SPU -2.29 ms (SE 0.39), main -0.23, RSX -0.10, fps **+1.79 % (SE 0.77)**; in-run on the
street standing pool -2.86 ms (SE 0.68), fps +0.9 % (SE 0.86).

*Piece 2, cheaper lookups and matrices.* The caches' hits without the lock (ec_hit_lf, the evictions' handshake
ec_take), the claim and the ring update through the runner's lock-line update instead of emulated GETLLAR / PUTLLC, the
matrices as byte-swapped quads (they already go straight from guest memory into the upload ring with 0x5490's math, and
GPU segments run no compression control, both with part D). Piece 2 against piece 1, 8 pairs: job 223 **3.52 -> 2.22
ms**, pool + SPU -1.64 ms (SE 0.16), RSX -0.26 (0.07), main +0.02 (0.12), fps +0.29 % (SE 0.57): the pool's relief did
not reach the frame this time (the pool runs 73-75 % busy in this window).

*Piece 3, the last output format on the GPU.* Left on the SPU path for its format was one descriptor: two attributes
(float3 position + one CMP normal, stride 16) that 0x42E8 hands to 0x8458, the generic packer; 2.5-6 segments a frame on
the street. Its CMP code uses 0x9C20's constants and order, so the GPU makes it as format 2 (`RSX_EDGE_OUT_F3_CMP`: 4
words, format 1's 48-byte arena vertex, so the draw engine's pipeline key needs no new bit). GPU mode 2 every word equal
on the street, the plaza and the opening (~1.3 M format-2 vertices in the opening alone). No segment stays on the SPU
path for its format now. Against FMT2=0 on the candidate (6 pairs): job 223 2.13 -> 1.98 ms, RSX -0.26 ms (SE 0.08),
fps +0.8 % (SE 0.63). *Piece 4* (the odd draws in the busy cutscenes) not attempted.

*Switches* (each read once at start-up, on by default, =0 = before that piece; tools/play.sh lists them):
`PS3RECOMP_EDGE_GPU_NATIVE` (piece 1), `PS3RECOMP_EDGE_GPU_LOCKFREE` and `PS3RECOMP_EDGE_NATIVE_FAST` (piece 2's two
halves: the engine's hits, the module's lock-line updates and quads), `PS3RECOMP_EDGE_GPU_FMT2` (piece 3).

*Exactness.* GPU mode 2 bit-exact on the quick street (172 k segments), the plaza route (1.45 M) and the opening's
cutscenes (1.94 M segments, 880 M vertices, cache audits 0 differ); the native loop's own check mode 0 differences over
~1 M (street), 2.5 M (plaza) and 2.4 M (opening, mixed with 3.4 M native segments) predicted segments; the odd draws at
the draw 0 differ (street 179, opening 303,766); the job replays (mode 0) identical to edge3c's; mode 0 and
`PS3RECOMP_EDGE_GPU_CACHE=0` run as before.
*Each piece alone and together* (the candidate, quick street, 6 pairs a switch; off vs all on): NATIVE=0 job 223
1.99 -> 5.39 ms, fps -1.34 % (SE 0.51), pool +3.3 ms; LOCKFREE=0 job 223 2.03 -> 2.65, fps +0.37 % (SE 1.00, noise),
pool -0.4 (SE 0.6, noise); NATIVE_FAST=0 job 223 1.96 -> 3.20, fps -0.36 % (SE 0.47), pool +1.2 ms (SE 0.4), p99 +1.1
ms (SE 0.4); FMT2=0 as above; all four off: job 223 2.02 -> 5.52 ms, fps -2.11 % (SE 0.37, all 6 pairs the same
sign), main +0.26 ms (SE 0.04), RSX +0.23, pool +4.1 ms. Every piece kept (none measures as a cost; the player's rule
on small gains). The job 223 and pool numbers are the solid ones; the fps of these 6-pair batches is the high end
(the same all-off comparison in one four-arm sitting: +0.97 %, SE 0.58; below).

*The candidate edge5d* (work/port/edge5d, HEAD 8e86fd8's code, PGO mg10r retrained on it in work/pgo-edge5; sha256
engine 1b86c4c5...2f91, module ba54292e...05ba; not installed; docs/EDGE_GPU.md 12.8). **Like for like (one sitting,
hd8 / edge4p / edge5d / edge5d all off interleaved, 8 rounds, quick street): edge5d vs hd8 +1.26 % (SE 0.54), pool
-3.0 ms; vs edge4p +0.78 % (SE 0.48); edge5d all off runs like edge4p (-0.16 %, SE 0.74) and hd8 (+0.30 %, SE 0.39)**,
so the PGO trained with the switches on does not slow the off paths measurably (job 223 5.60 vs 5.50 ms). Two-arm series
in other sittings: vs edge4p +1.39 % (SE 0.90; one pair +6.5 %), vs hd8 -0.09 % (SE 0.33; hd8 ran 0.8 fps faster in
that sitting): edge5d vs hd8 is 0 to +1.3 %. **Step 2's gain at the frame: about +1 %** (the pool 2.4-3 ms a frame
lighter, job 223 5.5 -> 2.0 ms; the frame is main-bound here). Plaza within each end state +1.7 % (slow state, SE
~1.4) and +1.8 % (fast, one edge4p run); the 1080p copy +0.07 % (SE 0.19, GPU-bound); GPU busy unchanged (11.7 ms at
800p). Left of Edge
on the CPU: job 223 ~2.0 ms a frame (the native loop's 3.3-3.8 us a segment: the game's queue, ring, hole and record
protocols, the matrices job 218 just wrote) and the odd draws' meshes on the SPU path by choice. For step 3 (job 218,
now 15.5 ms of the pool's ~55): take its work with the runner's lock-line update, not the emulated atomics (they cost
job 223 1.2 ms), reuse part D's peek / plan / claim with the lifted fallback and the check modes, a switch per piece,
and measure first how much of the waits on jobs is main waiting on 218.

**Step 3: job 218 natively (agent an1, 2026-11-25; branch `edge-gpu` 1cb5134 .. fd3b07b, not pushed, not installed;
the candidate work/port/an1z = HEAD fd3b07b, PGO mg11r; docs/JOB218_NATIVE.md, NOTES.md "2026-11-25 Step 3: job 218
natively (agent an1)").** Job 218 (character animation: blend tree, clip sampling, node program, FK, skinning
matrices) was the largest pool item (15.5-16 ms a frame on edge5d, 260 us x 60 jobs). Ten pieces, each exact and with
its own switch (on by default; `=0` = the code before it), listed in tools/play.sh:

| # | Switch | What |
|---|---|---|
| 1a | `PS3_NATIVE_ANIM_ZSKIP` | blend 0x16320: blocks whose bones all have a zero weight on one side take that side whole |
| 1b | `J218_FKRAW` | hierarchy 0x179C0's first pass in raw ops (magnitudes gathered, the flush where a zero's sign shows) |
| 1c | `PS3_NATIVE_ANIM_CHAN` | the float-channel blend 0x17280 natively |
| 2a | `J218_ROOTRAW` | the root loop 0x5814 two matrices a pass, raw |
| 2b | `J218_SLOT` | the pose-slot lookup 0x14450 natively (its tag wait and interrupt window as the lift) |
| 2c | `PS3_NATIVE_ANIM_4F60` | the world matrices' 3x4 -> 4x4 expansion 0x4F60 natively |
| 3 | `J218_BLENDNODE` | the blend node 0x145C8 natively |
| 4 | `J218_NODE9` | node type 9 (pose overrides, 0x6CE0) natively |
| 5 | `J218_EVAL` | the blend-tree evaluator's loop 0x14E58 as one C function generated from the lifter's own translation (natives/spu/gen/j218_relift.py) |
| 6 | `J218_EVALN` | that loop by hand for the node kinds the game uses; any other stage handed to the generated chunk at its dispatch |
| 7 | `J218_CLIPLS` | the clip sampler native's local-store accesses as whole words / quads |
| 8 | `PS3_NATIVE_ANIM_QCOPY` | the quad copy 0x13FC0 as one memcpy when its ranges are apart |
| 9 | `PS3_NATIVE_STATS_BATCH` | native_218.c's (default-on) counters per thread instead of three shared atomics a call |
| 10 | `PS3_SPU_NATIVE_HASH` | (engine, all jobs) spu_native_entry by a hash table instead of a scan of the 44 natives |

All exact: job replays with every PUT and the whole local store compared (`PS3_JOBREPLAY_FULLPUT=1`: j218rec-st-jr /
-pl-jr 400 + 400, rec-210-218 102, edge1-strec / -plrec 300 + 300, mgrec's 300), the check modes in the replays and in
live check runs (the street and the plaza with every check mode on: 0 differ), GPU mode 2, job 223's native check, the
opening in mode 2, the valP2 set (details in NOTES). Pieces 5 and 6 rest on two tools in natives/spu/gen/: j218_relift.py
lifts a region again as one C function from the lifter's own translation (gotos, the get-PC interrupt windows and the
jump tables resolved, register locals), optionally with extra entry points; and a register liveness pass over the
evaluator showed that only seven registers carry state between its pipeline stages, so the hand-written loop can hand
any single stage it does not take to the generated chunk.

**Headline (one sitting, an1/way4.sh, quick street, Deck preset 800p, Williams order, 8 rounds, every run 1280x800):**

| Arm | fps | main | RSX | pool | p99 | >33 / >50 | GPU busy | job 218 |
|---|---|---|---|---|---|---|---|---|
| hd8 (installed) | 52.27 | 17.76 | 14.64 | 65.70 | 30.9 | 3.75 / 1.25 | 11.75 | 262 us x 60.4 = 15.82 ms |
| edge5d | 53.50 | 17.44 | 14.49 | 62.12 | 29.2 | 3.25 / 1.00 | 11.71 | 261 us x 60.1 = 15.69 ms |
| an1z | 54.86 | 16.85 | 14.51 | 59.67 | 29.9 | 3.38 / 1.00 | 11.69 | 189 us x 60.8 = 11.48 ms |
| an1z, step 3 off | 52.81 | 17.67 | 14.56 | 62.98 | 30.2 | 3.12 / 1.00 | 11.74 | 269 us x 61.3 = 16.51 ms |

Rounds as pairs: an1z vs edge5d **+2.55 % fps (SE 0.25)**, main -0.59 ms (SE 0.04), pool -2.45 ms (SE 0.40); vs hd8
+4.96 % (SE 0.56); vs its own all-off arm +3.88 % (SE 0.44). The all-off arm is slower than edge5d (-1.27 %, SE 0.38),
probably because PGO mg11r was trained with everything on (not proven; fe1 found no such effect for edge5d: all-off vs
edge4p -0.16 %, SE 0.74). So the like-for-like gain of step 3 is the one against edge5d, +2.55 %, not +3.88 %. Plaza: bimodal end states that followed the
build; within a state +2.6 % and +6.7 % against single runs (shown, not a measure). 1080p 16:10: GPU-bound, +0.37 %
(SE 0.49), GPU busy unchanged, main -1.12 ms. Leave-one-out: no switch measured as a cost (fps does not resolve single
switches in 4 rounds; job 218's time per arm resolves the larger ones: zero-weight shortcut -11 us, evaluator by hand
-20 us, clip LS -8 us, hash lookup -4 us).

**What is left in 218 (189 us a job, 11.5 ms a frame):** natives ~65 % (clip + decoders 41 us, blend 37, FK 25, the
rest 18), lifted code ~15 % (29 us: node types 16, 8, 10, 4, 14 and their float helpers, the clip-leaf callback, the
node dispatch), the runtime under it ~20 % (39 us: DMA commands ~4-6 us, the lifted code's calls / returns / dispatch,
native entries, the runner). A second 218 round (wider or fused exact natives, the float kernels by hand, the control
code left) might take another 30-40 us a job (~2-2.5 ms of pool a frame) at high effort. For gain per effort, the
candidates elsewhere look better (same profile, ~1.1-1.4 ms of pool CPU a frame per 1 % of all samples): job 220 is
7.4 ms a frame and mostly lifted, with one function (0x7470) at 2.5 % of all samples; the DMA / channel command path
of all jobs (M8) is ~6.7 % (spu_wrch_cmd_fast 3.6, spu_wrch 2.1, coherence notify 0.4, ...); spu_indirect_branch 1.9 %
(the get-PC idiom below is part of it); main's own code is flat (no PPU function above 0.2 %), so it moves only through
broad codegen work or by taking jobs off its path.

A side finding for M8 / step 4 (not changed in this round): Sony's interrupt
windows around every MFC sequence and tag wait often take the form `brsl $rN, .+4; ai $rN, $rN, 8; bid / bihz $rN`. The
lifter's const-bi (`SPU_LIFT_CONST_BI`, the guarded goto) only sees the `ila $rN, <next>; bid $rN` form: the brsl's
target starts a new chunk, merge_chunk_groups treats it as a call target, and the `ai`'s value is not followed. So each
such window still returns to the drain loop and goes through spu_indirect_branch. Counted in the Python emulator on 5
street jobs of job 218 (native-runner recordings j218rec-st-jr): 149 of these a job, of ~300 non-return indirect
branches (and ~290 returns). The lifted 218 has 48 such sites against 24 that const-bi already turns into gotos; most
DMA-heavy job modules show the same split (e.g. 204: 81 slow sites, 86 const-bi). A lifter change (a get-PC brsl as
no group boundary, `ai` after it folded into the constant, the conditional forms too) would take them in every job.
Effect not measured; at the replay's ~3 ns and an estimated ~7-15 ns live per trampoline, ~1-2 us a 218 job, more over
all jobs. (Counted on edge5d's code. After step 3 most of 218's windows run in its natives (the evaluator, the slot
lookup), so for 218 little is left; for the other DMA-heavy jobs the count stands.)

**Step 5: job 220 natively (agent cq1, 2026-11-25; branch `edge-gpu` c21d0fc / 56b0952 / 1485e93, not pushed, not
installed; the candidate work/port/cq1z, PGO mg12r; docs/JOB220_NATIVE.md, NOTES.md "2026-11-25 Step 5: job 220
natively (agent cq1)").** Job 220 (the batched ray / segment collision
queries the PPU reads back) on hd9's code: 7.36 ms of pool CPU a frame (~110 us x 67 jobs), main's waits ended by it
0.08 ms a frame plus 0.07 ms of 220 jobs main runs itself.

*Where a 220 job's time goes live (TSC brackets per phase, quick street).* Runner set-up ~4-5 us; phase 1 (BVH 0x6BA0)
41-45 us = node-block fetch / wait 0x65E8 10-12 us + candidate callback 0x41B8 18 us + the loop ~14 us; phase 2 60 us =
the BSP traversal 0x7470 57 us (lifted) + the atomic 0x9B40 ~1 us (no reservation retries); ~4 % off the CPU. In the
native 0x7470 (piece 1) the GETs are about half (106-108 a call at ~200-250 ns) and the compute ~21 us (~4 us in a
replay). The GET sources are in cache (reading them first costs 14-17 ns a GET); inside the GET, the runtime's overlay
note was ~330 of ~570 TSC cycles: spu_overlay_note_get compares every GET into LS < 0x18570 with the fixed-lift raw-SPU
image 2 (a candidate list, a sort, gm_equal + bcmp) -- piece 3 below.

*Plan item from this round: code size / layout over all jobs (a measurement to start from, not a result).* The pool
threads are frontend-bound: IPC 1.47, instruction-fetch stalls (ic_fetch_stall.ic_stall_any) 54 % of their cycles,
cycles waiting on L2 fills 21 % (perf, an event group sampled on cycles, quick street; the group's counters are read at
each cycles sample, so only the pool's totals are reliable, not the split by function). The lifted job code is large
(0x7470 alone 76 KB of x86 code, the module 118 MB) and every job runs a little of a lot of code next to its SMT
sibling. Worth a round of its own: per-function i-cache / iTLB events sampled independently, then code-size measures
(hot / cold splitting of the lifted functions, PGO's function ordering, large pages for the module's text).

| # | Switch | What | Status |
|---|---|---|---|
| 1 | `PS3RECOMP_NATIVE_J220` | 0x7470 natively: the per-node math, the per-fragment distances and the split parameter as speculative regions (exact rerun out of line), LS as words / quads | on (commit c21d0fc) |
| 1b | `J220_LEANGET` | its GETs through the engine's one-call sync GET `spu_native_get_sync` (0 = the lifted 0x91B8) | on (c21d0fc) |
| 2 | `J220_FILTER` | the candidate filter 0x9670 natively: an opcode interpreter (~18 opcodes a call, ~12 calls a job) whose every opcode was an indirect branch through the drain loop | on (1485e93) |
| 3 | `PS3_SPU_OVL_LEAN` | (engine, all jobs) the overlay note's common case written out: a GET whose address / signature chains are empty and whose head differs from every lift source's has no effect, decided without the full function (2 = check mode) | on (56b0952) |

Each piece in the same build, off vs on, quick street (pairs; job 220 from sz3/jobs.py):

| Piece | Pairs | Job 220 us a job | Pool ms | Main ms | fps |
|---|---|---|---|---|---|
| 1 + 1b (cq1a) | 4 | 108.3 -> 90.9 | -1.15 (SE 0.43) | -0.26 (SE 0.03) | +1.36 % (SE 0.29) |
| 3 (cq1j) | 6 | 94.0 -> 82.2 | -0.87 (SE 0.67); all jobs -1.2 | -0.11 (SE 0.10) | +0.53 % (SE 0.69) |
| 2 (cq1k) | 6 | 81.2 -> 74.9 | -1.27 (SE 0.62) | -0.21 (SE 0.09) | +1.15 % (SE 0.64) |

Piece 3 over all jobs: spu_wrch_cmd_fast 4.08 -> 3.58 % of all samples (one profile run an arm); the other modules'
times move within +-0.3 ms, so its gain is mostly job 220's (its GETs land in LS < 0x18570).

Exact (each piece when committed): FULLPUT replays (j220rec-st 500, j220rec-pl 500, rec-220-211-208 100; 0x7470 also
with J220_SPEC=0); live checks on the quick street: 0x7470 105,000 + 80,000 calls, the filter 1,000,000 calls, the
overlay note 24 M + 28 M GETs, 0 differ.

*The candidate* **work/port/cq1z** (HEAD 1485e93's code, PGO mg12r retrained on it: raws and profiles in
work/pgo-edge7; every module function matched its profile, the engine's `main` (start-up) did not, as before; sha256
engine 7ed985e0...d5d7, module 755ed47a...3a28; not installed). Its exactness: FULLPUT replays 1,100 jobs; the valP2
set with hd9's pass / fail table; live checks with every check mode on, 0 differ: 0x7470 2.55 M calls on the street
(3 full routes, 1.30 M) and the plaza (3 routes, 1.25 M) plus 0.5 M in the opening (6 declined there as an instance
without a BSP: the lifted function ran, as designed), the filter 32.5 M calls, the overlay note 977 M GETs.

**Headline (one sitting, cq1/way3.sh, quick street, Deck preset 800p, Williams order, 8 rounds, every run 1280x800):**

| Arm | fps | main | RSX | pool | p99 | >33 / >50 | GPU busy | job 220 |
|---|---|---|---|---|---|---|---|---|
| hd9 (installed) | 55.20 | 16.75 | 14.33 | 58.89 | 29.1 | 3.38 / 1.00 | 11.65 | 110.6 us x 66.0 = 7.30 ms |
| cq1z | 55.91 | 16.55 | 14.37 | 56.86 | 27.9 | 3.50 / 1.00 | 11.68 | 71.7 us x 66.6 = 4.77 ms |
| cq1z, step 5 off | 54.87 | 16.91 | 14.35 | 59.61 | 28.0 | 3.12 / 1.00 | 11.68 | 114.5 us x 62.7 = 7.18 ms |

Rounds as pairs: cq1z vs hd9 **+1.28 % fps (SE 0.64)**, main -0.20 ms (SE 0.11), pool -2.03 ms (SE 0.60); vs its own
all-off arm +1.90 % (SE 0.57), main -0.37 ms (SE 0.08), pool -2.75 ms (SE 0.53); the all-off arm vs hd9 -0.60 % (SE
0.62, within the noise). Job 220 -35 % a job (-2.53 ms of pool a frame); job 218 unchanged (189.6 / 187.9 us a job). The
candidate's runs drew ~1.6 % more a frame than hd9's (8,245 vs 8,114; the all-off arm 8,132): more work per frame, so the
fps comparison is not flattered. The likely cause is the jobs' timing, not proven (an1's candidate drew 1.7 % fewer
than its edge5d; every compared 220 call was exact).

Leave-one-out in one sitting (cq1/loo.sh, all on and each of the four switches at 0, 4 rounds): the fps column does not
resolve single switches (the all-on arm had two low rounds, 54.70 and 54.72, so every off arm reads 0.2-1.6 % faster with
SE 0.7-1.0); job 220's time per arm resolves each piece: the native 0x7470 -18.5 us a job, its sync GETs -4.3 us, the
filter -7.6 us, the lean overlay note -19.6 us. The two that read fastest off were measured again in the candidate, 6 pairs
each against all on: J220_FILTER -0.15 % (SE 0.34; job 220 78.2 -> 72.4 us), PS3_SPU_OVL_LEAN +1.10 % (SE 0.75; job 220
90.6 -> 71.8 us, all jobs -2.7 ms): no switch measures as a cost, all kept. Plaza (6 pairs, every pair in the same end state on both sides): within
the slow state +0.26 % (4 + 4 runs), fast +0.36 % (2 + 2), as pairs +0.32 % (SE 0.74); job 220 over the route 117.3 ->
77.4 us a job (7.31 -> 4.76 ms a frame). 1080p 16:10 copy (GPU-bound, 6 pairs): -0.12 % (SE 0.39), GPU busy 22.18 / 22.25
ms (unchanged), main -0.44 ms (SE 0.18), pool -3.25 ms (SE 0.87).

*What is next, ranked (the candidate's profile cq1z-prof, quick street, ~1.3 ms of pool CPU a frame per 1 % of all
samples; sizes are estimates):*
1. **M8, the DMA / channel path of every job**: spu_wrch_cmd_fast 2.47 % + the sync GET's inlined copy 0.84 % + spu_wrch
   2.22 % + coherence and lock-line 1.6 % + tag updates 0.19 % ~ 7.3 % (~9-10 ms of pool a frame). Inside one GET (job
   220's window, TSC): set-up ~73 cycles, copy ~75, the overlay note's fast test ~91 + lean part ~146, tag ~45. A leaner
   command path for all jobs (what spu_native_get_sync does for 220, and fewer cold globals per command) might take
   ~2-3 ms of pool a frame.
2. **Code size / layout over all jobs** (the frontend-bound pool above): unknown size, possibly the largest; measure
   per function first.
3. **spu_indirect_branch** 1.82 % (hd9 2.05 %; the filter's dispatch went): the get-PC idiom in the lifter (noted by
   an1; 3 sites a 220 job, more in 204 / 218-like modules) and the other jump tables, ~1-2 ms of pool.
4. **Job 218 again**: ~2-2.5 ms of pool a frame at high effort (an1's estimate: wider / fused natives, the float node
   kernels, the control code).
5. **Job 220's phase 1**: the BVH loop 0x6C64 0.81 %, the node fetch 0x65E8 0.32 %, the callback 0x41B8 0.19 % (~1.7 ms
   of pool a frame); hand ports of quad-shuffle control code with GETs inside: maybe ~0.8 ms.
6. Job 204 (11.3 ms of pool a frame, the largest module; its native "run" 4.48 %), job 210's walk 2.33 %, job 216's bsp
   1.48 %: unexplored this round.
7. Main's own code: still flat (no PPU function above 0.2 %); it moves through the pool (this round: pool -2.03 ms gave
   main -0.20 ms, ~0.1 ms of main a ms of pool, below an1's ~0.24) or broad codegen work.

**Step 6: M8, the DMA / channel command path (agent dm1, 2026-11-25; branch `edge-gpu` 254dee9 .. 936309b, not pushed, not
installed; the candidate work/port/dm1z, PGO mg13r; docs/SPU_DMA_PATH.md, NOTES.md "2026-11-25 Step 6: M8, the DMA /
channel command path (agent dm1)").** The Deck preset at 800p (`window swapchain 1280x800`), quick street guest 4-20 s,
frame-stepped, HUD on, GPU 1100 MHz, Edge on (ODD=1).

*Step 0, the sizing on cq1z's code* (DM1_DIAG counters, 254dee9: diag builds only; perf with frame-pointer call
graphs; the job timeline). The DMA / channel / coherence path was 8.76 % of all samples (~1.3 ms of pool a frame per
1 %): pool 6.65 % (lifted job code 2.79, the runner's staging 2.02 -- six out-of-line spu_wrch calls a DMA, 85 % of all
spu_wrch calls --, natives 1.32 with 220's sync GETs 0.90, natives' atomics 0.31), SPU threads 0.88, main 1.22 % of which
0.89 = main's own coherent stores / store-conditionals into lines some SPU or PPU once reserved (6.7-9 k a frame; each
notify walked 16.5 PPU reservation slots, 0.4 of them valid, and 11.6 SPU contexts). Inside: the GET copy 2.16 %, the
per-command set-up ~1.8, the overlay note ~1.1, coherence ~1.6, the PUT copy 0.5. A frame: ~35 k GETs (lifted 28.6 k,
sync 7.4 k), 3.4 k PUTs, 1.8 k GETLLAR / 1.6 k PUTLLC, 1.2 k lists, ~20 k tag updates. By job: 220 11.7 k GETs, 213 10.6 k
(82 a job), 204 7.0 k GETs + 1.6 k PUTs + 1.1 k atomic pairs (13.7 / 3 / 2 a job), 218 2.7 k. Main's waits 3.45 ms a frame
(one timeline run): ended by 204 1.50 (the drain 0.96 + a token 0.54), 200 0.67, 213 tokens 0.62; main runs 218 itself
0.79 ms and 204 0.62. The DMA share of those jobs: 213 ~25 %, 204 ~18 %, 218 ~9 %.

| # | Switch | What | Pairs (same build) |
|---|---|---|---|
| 1 | `PS3_COH_WALK_LEAN` | (engine) the notify walks filtered: a context only when its last GETLLAR's line is the written line, a PPU slot only while its owner may hold a reservation; 2 = check | 8: fps +0.11 % (SE 0.54), main -0.08 ms (SE 0.10); main's notify_spus + ppu_resv_clear 0.80 -> 0.28 % of all samples |
| 2 | `PS3_SPU_CMD_LEAN` | (engine) a plain GET / PUT with its run-wide gates decided once, the PUT's line test inline; 2 = check | 8: fps +0.37 % (SE 0.63) |
| 3 | `PS3_WWS_DMA_LEAN` | (engine) the runner's staging DMAs' channel accesses in the lifted code's own forms | 6: fps -0.57 % (SE 0.54); spu_wrch 1.92 -> 1.00 % |
| 4 | `PS3_SPU_GETPC_BI` (lift `SPU_LIFT_GETPC_BI`) | (lifter + engine) the get-PC interrupt windows `brsl .+4; ai; bi*` and the conditional const-target forms as guarded gotos | 6: fps +2.12 % (SE 0.92), main -0.31 ms (SE 0.16); 218 -4.8 us, 216 -38 us a job |
| fix | `PS3_NATIVE_JOBS_ENTRY_ATOMIC` | (runner) a job-array entry read with one 8-byte load: a pre-existing torn read (below) | correctness |

Pieces 2+3 together (one profile an arm): the pool's DMA path 6.66 -> 6.21 % of all samples. The joint test the
coordinator asked for (the job timeline, five arms x 2 runs): all on vs all off frame -0.15 ms (+0.9 %), main's waits
-0.11 ms (all of it the 204 drain), main's own code equal; each piece alone within the noise. Piece 4 measured larger
than its ~1.3 k windows a frame suggest: after an indirect branch into the middle of a merged group, the rest of the
group ran as its single-chunk functions; the goto keeps it merged.

*A pre-existing race, found and fixed (PS3_NATIVE_JOBS_ENTRY_ATOMIC, 2237409 + d5e3cf6).* The first PGO training runs
aborted with `[jobs] FATAL: job 00B01D00:0 #131 (desc 0047D180, module 0) not run: RunJob: code buffer not in use`.
An abort-time dump (an LD_PRELOAD shim, the binary unchanged) showed the array entry as 00400001 : 4047D080 and the
runner's descriptor as 0047D080 (first byte 0, PPU code). The game appends by storing the write index, then the 8-byte
entry with one std (an unwritten entry is 0 = "not visible yet"); the claim read it as two 4-byte values of byte loads,
which every PGO-instrumented engine (before this round too) ordered descriptor bytes first -- a std landing in between
gave a torn entry. The installed hd9 and cq1z load the type first, which x86 orders safely, by the compiler's choice.
On the failing instrumented layout: 14 FATAL in 18 runs, one of them with every switch of this round at 0 (so the
pieces only moved the timing); with the 8-byte load 0 in 10 (4 beside two CPU-bound loops), 0 in the training and in
every run since. Not reproduced on cq1's instrumented build in 3 runs.

*Exactness* (the candidate): FULLPUT replays with PS3_SPU_GETPC_BI 1 and 0 (213 400, 218 2,000, 220 1,000, 220-211-208 as
before); valP2's table as cq1z's; the check modes of pieces 1 and 2 live over the full street twice, the plaza twice and
the opening: 1.16 G walks (7.2 M reservations broken) and 1.46 G plain commands, 0 differ; no FATAL anywhere since the fix.

*The candidate* **work/port/dm1z** (HEAD 936309b's code, PGO mg13r retrained on it in work/pgo-edge8: the six runs on their
routes by the draws; every module function matched its profile, the engine's `main` (start-up) did not, as always;
sha256 engine 7ee0ab6b...f3ad, module 5454984d...a159; not installed).

**Headline (one sitting, dm1/way4.sh, quick street, Deck preset 800p, a 4x4 Williams square, 8 rounds, every run 1280x800):**

| Arm | fps | main | RSX | pool | p99 | >33 / >50 | GPU busy | runner waits | 213 / 218 / 216 us a job |
|---|---|---|---|---|---|---|---|---|---|
| hd9 (installed) | 55.48 | 16.68 | 14.41 | 58.85 | 29.7 | 3.25 / 0.88 | 11.65 | 2.97 | 33.8 / 188.9 / 570 |
| cq1z | 56.17 | 16.38 | 14.41 | 56.33 | 29.0 | 3.38 / 1.38 | 11.67 | 2.86 | 33.3 / 184.0 / 550 |
| dm1z | 56.72 | 16.21 | 14.46 | 55.30 | 28.7 | 3.25 / 0.88 | 11.72 | 2.57 | 31.7 / 180.1 / 521 |
| dm1z, step 6 off | 55.59 | 16.62 | 14.32 | 56.98 | 29.6 | 3.25 / 1.12 | 11.67 | 2.92 | 33.3 / 186.3 / 575 |

Rounds as pairs: dm1z vs cq1z **+1.00 % fps (SE 0.75)**, main -0.17 ms (SE 0.13), pool -1.03 ms (SE 0.53); vs hd9
**+2.24 % (SE 0.47; all eight rounds positive)**, main -0.47 ms (SE 0.08), pool -3.55 (0.50); vs its own all-off arm
+1.96 % (SE 0.55), main -0.41 (0.11). The all-off arm is slower than cq1z (-1.01 %, SE 0.47; PGO mg13r was trained with
every switch on, not proven to be the cause) and like hd9 (+0.22 %, SE 0.32), so the like-for-like gain of step 6 is
the one against cq1z, +1.00 %, not +1.96 %. dm1z runs 17.63 ms a frame; 60 fps needs ~0.96 ms more.

(The leave-one-out, the plaza, the 1080p copy and the candidate's profile, redone under auto on hd10 = dm1z by cp1,
2026-11-29 -- step 7's entry below, "0b": no switch is a cost (each at 0 makes 213 / 204 / 218 / 220 slower; fps
-0.4..-2.8 % with one auto-disturbed round, -0.3..-1.2 % without it); plaza by state -0.7 / +1.7 % vs cq1z; 1080p copy
+0.23 % (SE 0.67), GPU-bound; the DMA path main 1.11 -> 0.67 %, pool 7.23 -> 6.03 % of all samples.)

*What is next, ranked by what can still move the frame (sizes from this round's profiles and timelines; estimates
marked). The frame waits on main, and main's own code is no longer the whole story: piece 1 took ~0.35 ms of main's own
code a frame and main's CPU moved -0.08 ms, because main reaches its waits earlier and spins longer. Main moves only
when the jobs it waits for end sooner:*
1. **Job 200's long job** (jobmod_10071fac1d5e_ec7b8; float-heavy, 8 DMA sites; 0x5F00 its hottest function, 0.36 % of
   all samples): when it shows (0.7 a frame in one timeline, absent in ten others) main waits ~0.9 ms for one 1.65 ms
   job 200 with the pool 25 % asleep -- serial, its own run time is the path: up to ~0.67 ms of main a frame, 1:1.
   Size the job first (its share of frames, its functions, a native port of the hot loop).
2. **Job 213's time per job** (manager 218's token waits: 0.6-0.9 ms a frame, 20-33 waits of ~30 us): each awaited
   213 starts as main begins to wait and main waits its whole run (38-41 us), so every us off a 213 job is ~20-30 us of
   main's wait a frame. 213 makes 82 GETs, 52 tag waits and ~168 indirect branches a job; 84 unguarded `bi` sites in its
   lift (62 through r2: interrupt windows whose target lies in another merged group). A guarded direct tail call for
   those (SPU_LIFT_XFN_BI exists, rejected in Nov for a cathedral regression; piece 4 showed what such a site costs)
   or a native 213 (deep, branchy) could take ~5-10 us a job (estimate) = ~0.15-0.3 ms of main a frame.
3. **Job 204's throughput at the frame end** (the 204 drain: ~0.95 ms a frame at 16.6-17.2 ms after the flip; the pool
   85 % on 204, main runs jobs in 61-65 % of the wait): 514 jobs, 11.4 ms a frame; the runner's staging and its atomics
   are ~18 % of it. Ends sooner with less 204 work or less of 216 / 210 interleaved (the joint test's -0.11 ms came from
   here). The runner's per-job cost (staging, the claim) and 204's lifted / native code: ~0.2-0.4 ms of main (estimate).
4. **Code size / layout of the frontend-bound pool** (IPC 1.47, IC stalls 54 %): unknown size; it would help 204 / 213
   throughput (items 2-3). Measure per function first (i-cache / iTLB events sampled on their own).
5. **Pool-only items** (218 again ~2-2.5 ms of pool, 220's phase 1 ~1.7 ms, 216 / 210, the overlay note's lift-source
   compares 0.6 %, the GET copy 2.2 %): reach main only through the bursts' throughput (~0.1-0.24 ms of main per ms of
   pool) -- below items 1-3 per unit of work.
6. **Main's own code** (flat; the coherence path now 0.9 -> ~0.5 % of all samples): shorter own code alone does not
   end the frame sooner while main spins on 204 / 200 / 213; it pays only together with 1-3.

**GPU clock: manual vs auto on hd10 (agent gc1, 2026-11-26; NOTES.md "2026-11-26 GPU clock: manual vs auto on hd10
(agent gc1)", tools work/bench/gc1).** The player played hd10 and found `auto` (no fixed GPU clock) much faster than
manual 1100. Tested on work/port/dm1z (= hd10) with only the GPU performance level and manual clock changed
(steamosctl), the player's manual 1400 put back after every series (at the end: auto, the new standard). W and clocks
from the SMU's gpu_metrics (20 Hz) over the measured frames. Every sitting interleaved (Williams / Latin squares), SE
over the rounds as pairs; no run was disturbed. The socket sits at the 15 W cap (14.7-15.0 W) in every arm except the player's settings at 1100 on the real
clock (standing 13.1 W, plaza 14.4 W: the GPU is the wall and the CPU idles), so every GFX watt is taken from the CPU:
~-1 W of CPU and -120 (Deck preset) to -190 (GPU-heavy settings) MHz on all four cores per +1 W of GFX.

*Frame-stepped quick street (guest 4-20 s), swapchain 1280x800:*

| Settings (rounds) | Arm | fps | vs 1100 (SE) | vs 1400 (SE) | main | GPU busy | GFX MHz mean (p10-p90) | cores MHz | CPU / GFX W | p99 | > 33 / > 50 a run |
|---|---|---|---|---|---|---|---|---|---|---|---|
| Deck preset 800p (8) | 1100 | 57.62 | | +5.34 % (0.42) | 15.94 | 11.70 | 1100 | 3087 | 9.25 / 2.43 | 28.4 | 3.25 / 0.62 |
| | 1400 | 54.70 | -5.06 % (0.38) | | 16.81 | 9.84 | 1400 | 2921 | 7.94 / 3.81 | 29.3 | 3.12 / 1.12 |
| | 1600 | 53.20 | -7.66 % (0.43) | -2.74 % (0.39) | 17.28 | 9.15 | 1600 | 2835 | 7.20 / 4.53 | 29.1 | 3.38 / 1.00 |
| | auto | 55.57 | -3.55 % (0.38) | +1.60 % (0.57) | 15.87 | 15.37 | 751 (387-1006) | 3122 | 9.51 / 2.16 | 38.0 | 6.88 / 1.12 |
| 1080p 16:10 copy (6) | 1100 | 44.22 | | -6.51 % (0.46) | 16.46 | 22.26 | 1100 | 3001 | 7.53 / 3.93 | 34.2 | 5.33 / 1.00 |
| | 1400 | 47.30 | +6.98 % (0.53) | | 19.18 | 18.89 | 1400 | 2557 | 5.28 / 6.21 | 33.6 | 5.17 / 1.00 |
| | 1600 | 44.98 | +1.72 % (0.34) | -4.91 % (0.59) | 20.49 | 17.46 | 1600 | 2313 | 4.28 / 7.17 | 35.6 | 6.00 / 1.00 |
| | auto | 47.38 | +7.15 % (0.48) | +0.18 % (0.75) | 18.45 | 20.20 | 1257 (1015-1470) | 2693 | 6.07 / 5.39 | 42.3 | 8.17 / 2.33 |
| player's settings copy (6) | 1100 | 43.08 | | -9.13 % (0.48) | 16.03 | 23.01 | 1100 | 3010 | 7.36 / 3.93 | 35.0 | 5.17 / 1.33 |
| | 1400 | 47.41 | +10.06 % (0.58) | | 18.77 | 19.44 | 1400 | 2545 | 5.06 / 6.40 | 33.7 | 4.33 / 1.50 |
| | 1600 | 44.73 | +3.83 % (0.52) | -5.65 % (0.48) | 20.75 | 18.05 | 1600 | 2246 | 4.02 / 7.44 | 34.8 | 6.33 / 1.00 |
| | auto | 47.13 | +9.40 % (0.69) | -0.58 % (0.94) | 18.49 | 20.33 | 1311 (1060-1562) | 2600 | 5.42 / 5.96 | 44.7 | 9.50 / 2.00 |
| player copy, fine-tune (6) | 1200 / 1300 / 1400 / 1500 | 45.06 / 47.12 / 47.32 / 46.46 | | -4.77 (0.53) / -0.41 (1.07) / - / -1.81 (0.46) % | 16.73 / 17.49 / 18.74 / 19.80 | 21.73 / 20.42 / 19.53 / 18.73 | | 2911 / 2771 / 2540 / 2368 | | 34.6 / 34.3 / 33.1 / 34.0 | 5.7 / 5.5 / 4.5 / 5.2 |

*Real clock (no frame stepping), 1280x800; standing = spot 2 with the file's 60 fps cap (both files have FPS_CAP=60),
measured 15-140 s after the world mark; plaza = the route, uncapped, measured over the first 1-10 s (every run walks
the same path with the same draws there; later the route splits into states that follow the arm):*

| Settings, view (rounds) | 1100 | 1400 | 1500 | 1600 | auto (GFX MHz mean) | Best |
|---|---|---|---|---|---|---|
| Deck preset, standing (4) | 59.99 | 59.99 | | 59.97 | 59.98 (895) | all at the cap |
| Deck preset, plaza 1-10 s (4) | **60.53** | 58.34 (-3.61 %, SE 0.55) | | 56.40 (-6.82 %) | 59.27 (-2.08 %, SE 0.93; 779) | 1100 |
| player copy, standing (4) | 45.60 | 53.55 (+17.43 %) | | 53.14 | 55.14 (+20.92 % vs 1100, +2.97 % vs 1400, SE 0.15; 1474) | |
| player copy, standing (C2, 3) | | 53.68 | **55.44** (+3.28 %, SE 0.29) | | 54.91 (+2.30 %, SE 0.38; 1466) | 1500 |
| player copy, plaza 1-10 s (4) | 43.69 | **50.05** (+14.56 %) | | 47.72 | 50.00 (+14.44 % vs 1100, -0.11 % vs 1400, SE 0.48; 1381) | 1400 |
| player copy, plaza 1-10 s (C2, 3) | | **50.27** | 49.42 (-1.68 %, SE 0.91) | | 50.10 (-0.33 %, SE 0.49; 1368) | 1400 |

Slow frames on the real clock (frames > 33 ms a run): auto has the most in every GPU-loaded view (player standing 1.75
/ 4.33 vs 1.00 / 1.33 at 1400; player plaza 4.50 vs 2.50; Deck plaza 2.75 vs 1.00 at 1100), and the widest frame-time
spread (sd 1.7 vs 0.8 ms standing).

*Answers.*
- **Best at 800p (Deck preset): manual 1100.** Frame-stepped +3.7 % over auto, +5.3 % over 1400; real-clock plaza
  +2.1 % over auto, +3.8 % over 1400. **Best at the 1080p copy: manual 1400** (+7.0 % over 1100; auto equal on the
  mean, +0.18 % SE 0.75, but p99 42 vs 34 ms and twice the > 50 ms frames). **Best with the player's own settings:
  manual 1400** (street and plaza; 1500 is +3.3 % only standing at spot 2 and -1.7 / -1.8 % walking).
- **Why, in watts and ms.** The socket is at 15 W, so the GPU clock only moves watts between GFX and CPU. `auto` sets
  the GPU by its load, not low-when-idle to help the CPU: with the light Deck preset it drops to ~750-900 MHz and runs
  the GPU ~90 % busy (15.4 ms of an 18 ms frame); that frees only 0.27 W for the CPU (+35 MHz, main unchanged) while the
  GPU starts to end frames (p99 +9.6 ms, twice the > 33 ms frames): -3.6 %. With GPU-heavy settings it climbs to
  ~1,260-1,475 MHz (GFX +1.5..+3.7 W, CPU -1.5..-2.4 W vs 1100), like manual 1400-1500. Above the frame's need each
  +100 MHz takes ~0.4 W from the CPU and adds ~0.25-0.3 ms of main at the Deck preset (1400: CPU -1.31 W, main
  +0.87 ms; 1600: -2.05 W, +1.34 ms); with the player's settings 1400 -> 1500 takes 0.62 W and adds 1.05 ms.
- **The player's "dramatic" increase is real against 1100, with their settings:** +9.4 % (SE 0.7) frame-stepped on
  the street, +14.4 % on the plaza walk and +20.9 % standing at spot 2 on the real clock (45.6 -> 55.1 fps). At 1100
  their frame is GPU-bound (GPU 22-23 ms, 98-99 % busy; standing the socket even stays at 13.1 W, below the cap). It is
  not a gain over their usual 1400: -0.6 % street, -0.1 / -0.3 % plaza, +2.3 / +3.0 % standing, with more slow frames.
  With the Deck preset auto is slower than 1100 (-3.6 %).
- **Bench standard (the player's decision, 2026-11-26): from 2026-11-26 the bench runs with the GPU on `auto`; older
  numbers are at manual 1100; at the Deck preset 800p, auto = -3.55 % vs 1100 (SE 0.38) on hd10.** The player's
  reasoning: 1100 was best for the CPU-heavy builds, and the project is moving work to the GPU. Conversions, all
  frame-stepped quick street on hd10: an old 1100 number x0.965 at the Deck preset 800p, x1.07 at the 1080p copy
  (+7.15 %, SE 0.48), x1.09 with the player's settings (+9.40 %, SE 0.69). Under auto the GPU clock follows the load
  (p10-p90 spans 200-600 MHz): an A/B that moves GPU (or CPU) work also moves the GPU clock and the CPU's watts, so
  read such A/Bs with the clocks and watts beside the fps (work/bench/gc1/power.py logs them per run). The bench
  scripts' `set-manual-gpu-clock 1100` calls fail under auto and leave it (checked). Resting state: auto.
- **For the plan:** at 800p the frame stays CPU-bound at every manual clock (GPU busy 9-12 ms of 17-19 ms; main
  15.9-17.3 ms) -- CPU work remains the lever; GPU work helps there only through power. With `auto` at 800p (the new
  standard) the GPU becomes a co-limit (15.4 ms of 18.0, ~89 % busy, p99 38 ms): under auto, GPU-side savings should
  show at the Deck preset too (expected, not measured). With the player's settings the frame is balanced at 1400
  (main 18.7, GPU 19.4 ms): there both CPU and GPU work pay, and GPU work pays twice (fewer GPU ms, and a lower clock
  that gives the CPU watts).

**The player's bugs: the 16:9 cost, the audio crackle, live resolution / aspect, a Steam Deck preset (agent bx1,
2026-11-29; NOTES.md "2026-11-28 Bugs: 16:9 cost, audio crackle, live settings, Deck preset (agent bx1)", tools
work/bench/bx1, docs/AUDIO_TIMING.md).** The player played hd10 and reported: 720p 16:10 with far shadows reduced is a
steady 60; 720p 16:9 is much slower; audio crackles in explosions (mostly at the 1080p copy) while fps stays >= 38; and
asked for live resolution / aspect and a Steam Deck preset. Every A/B under the bench standard, the GPU on `auto` (the
player's decision relayed at the round's start; the player's manual 1400 put back after every series); "800p" = the
panel's 1280x800 fullscreen swapchain (a requested 1280x800 or 1280x720 window comes out 1280x718 on the desktop).

*1. 16:9 vs 16:10 at 720p: a default, not the extra pixels.* Frame-stepped quick street, hd10, 9 arms x 4 rounds
(pairs over rounds 2-4: round 1 of one arm was overwritten):

| Settings | 16:10 fps | 16:9 fps | 16:9 vs 16:10 (SE) | GPU busy 16:10 / 16:9 | GFX MHz (auto) | CPU W | main |
|---|---|---|---|---|---|---|---|
| the player's (render scale 1, FBFETCH unset) | 58.05 | 48.62 | -16.2 % (0.6) | 14.7 / 20.0 ms | 824 / 1,277 | 9.00 / 6.57 | 15.64 / 17.79 |
| the player's + FBFETCH=1 | | 57.34 | -1.2 % (1.3) | 14.9 ms | 831 | 8.98 | 15.74 |
| Deck preset (FBFETCH=1) | 56.77 | 55.86 | -1.6 % (1.0) | 15.2 / 15.3 ms | 777 / 774 | 9.31 / 9.44 | 15.53 / 15.64 |

The player's settings.ini has `PS3RECOMP_ENG_FBFETCH=` (empty: kept as theirs, so unset). Unset, the decals'
framebuffer fetch is on when the targets are scaled (16:10 scales x by 0.9) and at render scale 1.0 only through
PS3_RSX_FBF1X, which the draw engine leaves off on every AMD GPU (the #27 history of AMD's Windows driver). So at
16:9 720p every decal draw copied its three targets first: the GPU at 20 ms a frame, auto raised it to ~1,280 MHz
and took 2.4 W from the CPU (cores -283 MHz, main +2.15 ms). What 16:9 really costs is the bigger picture (1280 vs
1152 wide, +11 % pixels) and the wider view (+6 % draws): -1.2 to -1.6 %. The 1280x718 window vs fullscreen: within
the noise (-0.7 .. +1.4 %). Game mode's 1280x720 swapchain scaled by gamescope is not reproducible on the desktop.

**Fix: `PS3_RSX_FBF1X_RADV` (default 1, engine).** On Mesa RADV (the Deck) framebuffer fetch at 1.0 is on when
PS3_RSX_FBF1X is unset and MSAA is off: the backend sets PS3_RSX_FBF1X=1 at the device pick, before the draw engine
reads it (the draw engine's file, and its PGO profile, unchanged: a first version inside eng_fbf_1x cost
sink_bind_textures its profile). An explicit PS3RECOMP_ENG_FBFETCH (0 or 1) still decides (checked: =0 runs the
copies, 48.65 fps). On one build (bx1b, the player's 16:9, 4 rounds): 58.62 fps with it vs 48.79 with
PS3_RSX_FBF1X_RADV=0, **+20.1 % (SE 0.5)**, GPU -5.6 ms, the auto clock -438 MHz, CPU +2.6 W; now equal to their 16:10
(58.32). Real clock, standing at spot 2 with the 60 cap (2 rounds): every arm holds 60, but the 16:9 copy path
runs the GPU at ~1,490 MHz and 6.1 W (CPU 5.1 W, main 14.6 ms, 27-30 frames > 20 ms a run); with the fix 976 MHz,
2.7 W (CPU 8.8 W, main 11.3 ms, 4.5 frames > 20 ms), as FBFETCH=1.
Pictures: **not proven byte-exact.** No two runs of the game are byte-identical, even with the same setting (frame-stepped, the first 60 world frames after the load, PS3RECOMP_SHOT_SEQ): copies vs copies differ
in 1.5-6 % of the bytes, copies vs fetch in 2.5-6 %, within that run-to-run noise (plaza frame 0: 1.50 % vs 1.37 % of
the pixels, > 32 levels 0.005 % vs 0.004 %). In principle the two differ only where one decal draw overlaps itself at
a pixel (fetch then sees its own earlier triangle) or by a rounding bit of the copy's sampler. RADV already runs this
path at 16:10, at 1.5x and with the Deck and low-end presets (FBFETCH=1). For roadmap H (frame-exact picture tests):
an in-run diagnostic that draws one frame both ways would make this a byte test.

*2. The audio crackle: the audio path's threads starved (docs/AUDIO_TIMING.md).* On the Deck the game's sound goes
through the system's SDL (sdl2-compat 2.32.70 on SDL3) to PipeWire with 256-frame buffers, so PipeWire runs the
game's stream at a 5.3 ms quantum and SDL's device thread must answer every one; the game's mixer thread keeps
21 ms queued. Both threads ran at nice 0 on CPUs 0-5 beside the main thread, the four job threads and the busiest SPU
thread, which fill those CPUs in heavy scenes. A missed quantum is a PipeWire xrun (pw-top's ERR), heard as a
crackle; the title itself was never late (no title gap in any run; at least 4 blocks, 21 ms, written ahead in
every 10 s window logged during play).

**Fix: `PS3_AUDIO_PRIO` (default 1, engine).** Both threads at nice -10 through RealtimeKit (SDL_LinuxSetThreadPriority;
the process's RLIMIT_NICE is not raised, so the game's own threads' nice requests stay as they were); 2 = SCHED_RR,
0 = as before. The samples, the queue (21 ms) and the device buffer (5.3 ms) are unchanged: no added latency. The
opening played by itself (the gate's bolts, the pier collapse, the Beast), real clock, the 60 cap, PipeWire's own xrun
count (pw-top ERR), the arms interleaved (builds bx1a for the first pair, bx1b after: the same audio path):

| Settings | PS3_AUDIO_PRIO=0 (before) | PS3_AUDIO_PRIO=1 |
|---|---|---|
| 1080p 16:10 copy, 3 runs each (20.5 min) | 19 xruns (5, 8, 6) | 0 |
| the player's 720p 16:10, 2 runs each (13.7 min) | 8 xruns (6, 2) | 0 |

The xruns came at the change from the cutscenes to play, the gate's bolts, the pier's end and the Beast. The
always-on counters (`[cellAudio] late audio in the last 10 s: queue empty, mixer late, device late, title gaps, lead
min`, and the totals at exit) show such a session in the log from now on; "device late" (a pull more than two
5.3 ms quanta after the last) follows pw-top's xruns (on bx1z, the 1080p copy, one run each: PS3_AUDIO_PRIO=1 0
xruns / device late 0, =0 4 xruns / device late 6).

*3. Live resolution / aspect: not done; why both need the restart.* The internal resolution is built into the start:
vk_res_init (once, at the engine's init) sizes the display image, its readback and the bounce arena; every screen
target is a scaled backend object made when the game first binds it and kept by the draw engine across frames (with
snapshots, crops, texture aliases; some carry content from frame to frame; there is no "drop every target" path); the
fragment-program decompiler bakes the scale into each program's text (`_rsx_wpos`, DDX, the shadow-map texel scale),
and programs and pipelines are memoized per program; Edge's culling raster and the light / SSAO passes follow the
targets. A live change needs all of that remade at a frame boundary (every program compiled again: a hitch of seconds
the first time), estimated 1-2 days with its tests. The aspect adds the game's side: the camera width is a word the
port writes before the game runs, and the camera constructor copies it into each camera when the camera is made, so
live cameras keep the old shape (a live version must find and rewrite them, or hook SetFov), plus the HUD pinning, the
bars and the window fit switched at the same frame. The menu rows keep saying "at the next start".

*4. A "Steam Deck" preset: `PS3RECOMP_DECK_PRESET` (default 1, engine: vk_overlay.cpp kDeck, vk_overlay_lowend.inc,
vk_overlay_menu.inc).* Values: 720p (render scale 1), 16:10, far shadows reduced (SHADOW_LOD 20), FBFETCH 1, SSAO 1,
soft shadows 1, the game's effects resolution (FX_RES 1), the PS3's 1024 shadow maps, the low-end memory limits
(texture cache 512 MB, VRAM pressure on), the 60 fps cap. On a Steam Deck (DMI board vendor Valve, product Jupiter = LCD or Galileo = OLED; the menu's
Vulkan device is "AMD Custom GPU 0932 (RADV VANGOGH)"; PS3RECOMP_DECK=0|1 overrides the check) the preset's values
are the defaults: at every start, before the game's patches read the aspect, every preset setting the player has not
set (no variable at start, no line in the file; the launcher's PS3_OVERLAY_DEFAULTS are not a choice) takes the
preset's value, in place of the low-end automatic choice ("[deck] Steam Deck Galileo (OLED): the Steam Deck preset
for N setting(s): ..."; the low-end choice then stands back: "[lowend] ... the Steam Deck preset is in effect");
nothing is written to the file, so whatever the player sets is theirs from then on. The Graphics
page shows a "Steam Deck" pill on a Deck (before Low-end PC, Standard, Your mix) that sets all of them as the
player's choice (saved; the aspect and the internal resolution at the next start); the menu script verb
`preset=deck` (PS3RECOMP_OVERLAY_MENU_AT) does the same in tests. =0: the low-end choice and no pill, as before.

*Choosing its values (frame-stepped quick street at the panel's 1280x800, GPU auto, 4 rounds; base k0 = the Deck preset
+ 16:10 + far shadows reduced + FBFETCH 1 + the 60 cap):*

| Candidate | fps (SE) | vs k0 (SE) | p99 ms | > 33 / > 50 ms a run | GPU busy ms | GFX MHz (auto) | CPU / GFX W |
|---|---|---|---|---|---|---|---|
| k0 (SSAO 0, soft 0, FX 1, shadow res 1) | 58.87 (0.55) | | 38.0 | 6.00 / 0.75 | 14.06 | 773 | 9.30 / 2.38 |
| + SSAO 1 | 59.44 (0.19) | +0.99 % (0.98) | 34.0 | 4.75 / 1.00 | 14.04 | 818 | 9.16 / 2.55 |
| + soft shadows 1 | 58.87 (0.57) | +0.05 % (1.65) | 37.5 | 6.75 / 1.00 | 14.20 | 796 | 9.25 / 2.42 |
| + FX_RES full | 58.51 (0.20) | -0.58 % (1.10) | 37.3 | 7.00 / 1.00 | 14.22 | 825 | 9.12 / 2.53 |
| + shadow res 2 | 58.75 (0.19) | -0.17 % (1.24) | 38.1 | 6.50 / 1.00 | 14.41 | 903 | 9.00 / 2.63 |
| + SSAO 1 + soft 1 + FX full (the player's look) | 58.43 (0.39) | -0.72 % (0.79) | 38.8 | 6.25 / 1.25 | 14.65 | 864 | 8.95 / 2.69 |

At 16:10 with far shadows reduced the street frame is CPU-bound (GPU 14.0-14.7 ms of ~17 ms), so no option moves the
fps beyond the noise; what each costs shows as GPU time and, under auto, GPU clock and watts taken from the CPU.
Chosen: SSAO 1 (full ambient occlusion) and soft shadows 1, the two that cost nothing measurable here (GPU +0.0 /
+0.14 ms); FX_RES stays at the game's (full-resolution fire and smoke cost most exactly in the heavy scenes) and the
shadow maps at the PS3's 1024 (2048 raised the auto clock the most of the single options, +130 MHz).
Real clock, k0 vs the chosen values (SSAO 1 + soft shadows 1) on bx1z: standing at spot 2 (60 cap, 2 rounds) both
59.99 fps, p99 17.8 ms, GPU 11.3 / 11.7 ms; the plaza walk's start (uncapped, 1-10 s, 3 rounds) 64.02 vs 64.50 fps
(+0.75 %, SE 0.44), with the player's look (+ FX full) 63.74.

*The preset's checks (start-ups only).* The player's own settings (their file now, sha256 c58ee271..., which they
changed themselves in the menu on 2026-11-27: render scale 1.5 -> 1, SSAO 2 -> 1; the bench's copy is
work/bench/bx1/settings-player-now.ini) on hd10 and on bx1z: their file has a line for every preset setting, so
"[deck] ... for 0 setting(s)" (all "yours, kept") and the low-end choice stands back, as hd10's changed 0; the same
aspect and internal-resolution lines: no value differs from hd10. Their `PS3RECOMP_ENG_FBFETCH=` (empty) stays unset:
at their 16:10 the targets are scaled, so the decals read in place in both builds; at 16:9 720p it is now on (the
RADV piece). A first start (a file with only the HUD line + the launcher's Deck defaults): 10 settings take the
preset's values, 60 s standing at 60.0 fps, p99 17.1 ms. The pill through the menu's own script (preset=deck) saves
the eleven values. On a 16:9 output (docked, or Steam's 1280x720 per-game resolution) the 16:10 picture is
pillarboxed (fitted by its shape, from the code; no screen grab: ImageMagick is not installed); `auto` cannot replace
16:10 on Linux (decided before the window exists, reads the screen only on Windows: in fullscreen on the panel it gives
16:9), so the README tells docked players to pick 16:9.

*The GPU clock for Deck players* (a Steam setting the game cannot set; README "The GPU clock on a Steam Deck", from
gc1's results above): manual 1100 MHz with the light settings (the Steam Deck / Low-end presets: 1400 -5 %, 1600
-8 %, auto -3.5 % with twice the slow frames); manual 1400, or auto, with GPU-heavy settings (1080p, SSAO 2, ...),
where 1100 leaves the GPU as the wall (-7 to -10 %). (gc1 measured the older Deck preset, 16:9 with the game's AO and
shadow filter; the Steam Deck preset is about as light on the GPU -- 11.7 ms standing, 13.6 ms on the plaza walk under
auto -- so 1100 is expected to stay the best fixed clock for it: not measured at fixed clocks this round.)

*5. The candidate* **work/port/bx1z** (edge-gpu afc338b + 2b2f03d + 87cf241 + 3bb5587; hd10's PGO profiles mg13r: the
changed functions are cold -- the mixer's loop on its own thread, the menu, start-up -- so no retrain; sha256 engine
c904faac...b890, module 7fcdfc46...bbec; not installed). One sitting, hd10 vs bx1z, quick street, the Deck preset
800p (the candidate with PS3RECOMP_DECK_PRESET=0, so both run the same settings), 8 rounds, GPU auto: **55.85 vs
56.11 fps, +0.52 % (SE 0.75)**, main -0.07 ms, GPU -0.24 ms; one hd10 round took a lighter path (7,720 draws; without
it +1.11 %). Nothing got slower.

**Step 7: the critical path under auto (agent cp1, 2026-11-29; branch `edge-gpu` 8188c39 .. 10f2085 + docs, not pushed, not
installed; NOTES.md "2026-11-29 Step 7: the critical path under auto (agent cp1)", docs/SPU_GROUP_ENTRY.md,
docs/GPU_PASSES.md).** Every run: the Deck preset at the panel's 1280x800 fullscreen (`window swapchain 1280x800`; a
1280x800 window comes out 1280x718 on the desktop, so the brief's window form was not used), quick street, frame-
stepped, HUD on, **the GPU on auto** (the bench standard; the player's manual 1400 restored at rest),
PS3RECOMP_DECK_PRESET=0 in every run, GPU clock and watts per run (gc1/power.py).

*0b. dm1's open items on hd10, under auto.* Leave-one-out (6 rounds x 5 arms): each switch at 0 against all on
(55.99 fps): PS3_COH_WALK_LEAN -2.83 % (SE 1.48), PS3_SPU_CMD_LEAN -2.18 % (1.35), PS3_WWS_DMA_LEAN -1.88 % (1.47),
PS3_SPU_GETPC_BI -0.39 % (0.57). Three consecutive runs of round 6 lost ~9 % when auto dropped the GPU to 200 MHz
inside the window (GPU 17-18.4 ms vs 15.3); they stay in (auto's own behaviour); without round 6: -1.2 / -0.9 / -0.8 /
-0.3 %. Per job every switch at 0 is slower (213 +0.1..+1.6 us, 204 +0.1..+1.0, all jobs +0.1..+1.4 ms a frame): no
switch is a cost. The plaza, the 1080p copy and the profile: below (end of this entry).

*0c. What ends the frame under auto (job timeline, 3 runs).* Main 18.2-18.6 ms: own code ~12.3 ms, job waits 2.9 ms
(jobs run inside them 1.5), usleep / syscalls 1.8-2.1 ms. The waits, ended by: the 204 drain at the frame end 0.81-0.86
ms, 213 tokens 0.72-0.81, a 204 token mid-frame 0.44-0.50, job 200's long job 0.10-0.18 (0.1-0.2 a frame), 218 0.11.
New under auto: main's frame-end poll (guest lr 0x13C280) 0.93-1.14 ms a frame (0.22 at manual 1100) waits for our RSX
thread, which drains (CPU-busy) in 99 % of it; it drains late because it waits 1.24-1.46 ms a frame for the GPU at the
frames-in-flight slot swap after the present (frame N-1 must finish before N+1 is recorded). So ~1 ms of main is GPU
time seen through the 2-frame pipeline. A third frame in flight would end it with the same picture, at up to +1 frame
(~17-18 ms) of latency when the GPU is behind; the backend's slot model is two-way throughout, so not this round
(ranked first below). A lazy fence wait does not help: the next frame's first clear begins the slot's command buffer
at once.

*0d. The GPU's frame (docs/GPU_PASSES.md):* Deck preset 15.24 ms at ~750 MHz: G-buffer 3.15, forward / composite 2.81,
full-screen post buffers 1.87, lighting 1.25, AA / CAS 1.00, depth decodes / snapshots 0.95, small FX buffers 0.93,
SSAO 0.89, shadow maps 0.86, decals 0.65, Edge's dispatch 0.42 (own command buffer). The player's settings 14.89 ms
(~845 MHz), the 1080p copy 20.35 ms (~1,250 MHz; SSAO 2 2.65 ms).

*0e. Who reads jobs 200 / 201 / 210 / 212 (a census build, CP1_DIAG: every SPU GET against the producer's PUT bytes +
page protection of its output pages):* 200 -> itself and the main PPU thread; 201 -> our RSX thread, the PPU, jobs
203 / 207 / 217; 210 -> job 204 only; 212 -> job 216 only. Every one has a CPU reader in the frame: none can move to
the GPU (200: native CPU at most; the others keep their natives).

*Job 200 (the brief's piece 1): not done.* Its long job ends 0.1-0.2 ms of main's waits a frame under auto (one 1.8 ms
job ~0.15 times a frame), and its hot function 0x5F00 is ~1,600 float instructions with loops and four callees: a
round of its own for at most ~0.1-0.2 ms.

*Piece 2: `PS3_SPU_GROUP_ENTRY` (lift `SPU_LIFT_GROUP_ENTRY`; docs/SPU_GROUP_ENTRY.md, commit 10f2085).* A chunk inside
a merged group used to run the rest of the group as single-chunk functions whenever it was entered in its middle (an
indirect branch, a branch from outside): job 213 made 174 indirect branches a job that way (its tag-wait loop and DMA
windows). Now the chunk's function enters the group function at its own label. Indirect branches a job: 213 174 -> 32,
204 49 -> 20, 200 78 -> 44. Exact: FULLPUT replays in three modes (on, off, on with PS3_SPU_CONST_BI=0 = every window
enters a group) on dm1's sets and on new live recordings (204 / 213 / 200, street and plaza), valP2 as hd10. Same
build (cp1c, mg13r), 8 rounds: 213 33.3 -> 28.0 us a job (-16 %), 204 21.8 -> 21.2; fps -0.35 % (SE 1.44). Builds of
the new lift with hd10's profile run ~1 ms more pool than bx1z even with the switch at 0 (the changed group functions
no longer fit mg13r); hence the retrain (mg14) before the verdict.

*The candidate* **work/port/cp1z** (HEAD 10f2085's code; PGO **mg14r** retrained on it under auto in the new real
directory work/pgo-edge9: the six runs exit 0 by themselves, on their routes by the draws -- the real-clock plaza in its
middle end state; every module function matched its profile, the engine's `main` (start-up) did not, as always; sha256
engine 07a364d2...2639, module ad87c7eb...56e5ea; not installed). Exact: dm1's FULLPUT sets in three modes, the new
live recordings, valP2 = hd10's table.

**One sitting** (cp1/fsser.sh, quick street, the Deck preset 800p, GPU auto, 4 arms rotated / reversed, 10 rounds):

| Arm | fps | main | RSX | pool | GPU busy | GFX MHz | p99 | >33 / >50 | 213 / 204 / 216 us a job |
|---|---|---|---|---|---|---|---|---|---|
| hd9 (an1z) | 53.85 | 16.47 | 14.29 | 59.07 | 15.89 | 724 | 39.7 | 8.9 / 1.3 | 33.8 / 22.4 / 574 |
| hd10 (dm1z, installed) | 54.87 | 15.93 | 14.27 | 55.16 | 15.48 | 744 | 38.8 | 7.8 / 1.2 | 31.4 / 21.9 / 549 |
| cp1z | 55.25 | 15.82 | 14.19 | 54.79 | 15.56 | 743 | 38.9 | 7.6 / 1.2 | 27.0 / 20.6 / 568 |
| cp1z, PS3_SPU_GROUP_ENTRY=0 | 55.27 | 15.82 | 14.15 | 55.35 | 15.48 | 737 | 38.7 | 7.9 / 0.9 | 31.9 / 21.8 / 567 |

Rounds as pairs: **cp1z vs hd10 +0.80 % (SE 1.15)**, but that rests on hd10's round 1 (49.95 fps, flagged SUSPECT(stall)
by zstat: one 733 ms frame in the window); without round 1, **-0.25 % (SE 0.51, 9 pairs)**: the candidate runs as
hd10 within the noise. cp1z vs hd9 +2.59 % (SE 0.33, all ten rounds positive), main -0.65 ms. The piece's switch,
cp1z vs its off arm: -0.02 % (SE 0.48), pool -0.56 ms (SE 0.34), 213 -4.9 us a job; not a cost, kept on. The lift's
other effect costs 216 ~+18 us a job in both cp1z arms against hd10.

*Why the piece does not reach fps under auto* (the coordinator's ask): on the timeline (3 + 3 runs) it takes main's 213
waits 0.85 -> 0.67 ms a frame while the RSX poll (0.81 -> 0.77), the RSX fence wait (1.37 -> 1.30) and the GPU (15.5 ms
at ~745 MHz) stay: ~0.15-0.2 ms of main, below the sitting's resolution. A labelled diagnostic at manual 1100 (6
rounds, then back): +1.39 % fps (SE 0.87), main -0.29 ms (SE 0.14), pool -1.22 ms. **Under auto about 1 ms of every
frame is GPU time seen through the 2-frame pipeline; CPU savings show at a fixed clock and are mostly absorbed under
auto. The next round should be RSX / GPU (item 1 below).**

*Extra rows (hd10 vs cp1z, 6 rounds each, auto):* the player's settings copy (bx1/settings-player-now.ini) **+2.15 %
(SE 1.12)**, main -0.28 ms (SE 0.13), pool -1.47 ms, GPU 14.6 / 14.3 ms at ~845 MHz; the 1080p 16:10 copy -0.78 % (SE
0.50), GPU-bound (20.2-20.3 ms at ~1,250 MHz, 96 % active); the plaza by end state (the route ends in states with
different draws): the high state (8,040-8,240 draws) hd10 60.43 (5 runs) vs cp1z 61.64 (3 runs), +2.0 %, single runs;
the all-runs pairs mix states (+5.05 %, SE 4.23) and are not used.

*0b, the rest (dm1's items on hd10, under auto):* plaza cq1z vs dm1z by state -0.7 % (~6.4 k draws) / +1.7 % (~8.1 k);
1080p copy +0.23 % (SE 0.67), GPU-bound; profile, step 6's switches on vs all off: the DMA / channel path main 1.11 ->
0.67 %, pool 7.23 -> 6.03 % of all samples.

*What is next, ranked by what can still move the frame under auto (sizes from this round's timelines and GPU
labels; gains are estimates):*
1. **A third frame in flight (RSX / Vulkan backend).** Main's frame-end poll waits ~1.0 ms a frame for our RSX thread,
   which waited 1.3-1.5 ms for the GPU at the slot swap (frame N-1 before N+1). Upper bound ~1 ms of main (~5 %),
   less if auto then raises the GPU clock; cost: up to +1 frame (~17-18 ms) of latency when the GPU is behind, a third
   set of per-slot arenas. Needs the slot model generalised (`^ 1`, the parked slot, Edge's per-slot buffers, the
   async present) and a way to show the picture unchanged (frame captures are not repeatable run to run).
2. **Job 204's throughput at the frame end** (the drain 0.81-0.86 ms + a token 0.44-0.50 ms of main's waits; 514
   jobs, ~11 ms of pool): the profile, then the cheapest exact piece; group entry took 204 to 20 indirect branches a
   job, so what is left is its native and the runner.
3. **Job 213 again** (0.72-0.81 ms of main's waits, ~28-31 us a job after group entry): its DMA path (82 GETs, 52 tag
   waits a job) and the 32 indirect branches left.
4. **GPU work** (docs/GPU_PASSES.md; Deck preset 15.2 ms at ~750 MHz): the scene passes (~6.6 ms) and the post chain
   (~2.9 ms) first; a cheaper GPU frame shortens item 1's wait or lets auto clock lower and give the CPU watts --
   which of the two, measured per change.
5. **The raw SPU threads' indirect branches** (~20 k a frame, unchanged by group entry: targets 0x052C4 / 0x0F668 /
   0x0F690 of a non-job image) and job 216's 320 a job (target 0x4030): small each (~0.2-0.4 ms of CPU).
6. **Job 200** (0.1-0.2 ms of main a frame under auto): a native port of 0x5F00 only after 1-3.

**Step 8: the RSX thread and a third frame in flight (agent rx1, 2026-11-29; branch `edge-gpu` ab6753f .. HEAD, not
pushed; NOTES.md "2026-11-29 Step 8: the RSX thread and a third frame in flight (agent rx1)", docs/FRAMES_IN_FLIGHT.md,
docs/GPU_PASSES.md section 5).** Every run: the GPU on auto, the Deck preset at the panel's 1280x800 (`window
swapchain 1280x800`), PS3RECOMP_DECK_PRESET=0, HUD on, and -- new this round -- **without the GPU profiler** (the async
present, as the player plays; section 3's note) unless labelled.

*0. Baseline and the GPU-to-CPU table (cp1z).* The RSX thread drains the FIFO 13.4-13.5 ms a frame and then waits
1.2-1.5 ms at the slot swap for the GPU (frame N-1 before N+1 is recorded): the only GPU wait of a normal frame (0
mid-frame submit-and-waits in the street window). Main's frame-end poll (lr 0x13C280, the reference waiter) 0.8 ms.
Every value the game reads from "the RSX" -- labels / semaphores, the reference, GET, reports / zcull (constants), flip
status, guest-to-guest copies -- is written by our RSX thread at walk time; the one GPU-made path (a drawn target
written back into guest memory) waits for the whole queue at its own FIFO point (docs/FRAMES_IN_FLIGHT.md section 2).
The bench's GPU profiler forced the synchronous present in every sitting up to cp1: fps the same as the async present
(-0.14 %, SE 1.08), the RSX thread's CPU and fence wait not (section 3).

*Piece 1: `PS3RECOMP_VK_FRAMES=3` (default; 2 = the two slots before; commit ef2d6f7).* The backend's slots go in
turn; the RSX thread records N+1 while N-1 and N may be on the GPU. One binary, 2 vs 3 alternating:
Deck preset 800p **+3.40 % (SE 0.92, 8 rounds; 55.59 -> 57.46 fps)**, p99 -5.0 ms, frames > 33 ms -2.75 a run; the
fence wait 1.93 -> 0.23 ms a frame, main's poll 1.04 -> 0.31. Player copy **+4.22 % (SE 0.37; 58.16 -> 60.62)**. The
1080p copy +1.66 % (SE 1.14). With the GPU profiler (sync) +1.62 % (SE 0.99), the GPU's work a frame unchanged (15.18 /
15.23 ms). Latency (input -> picture done, per frame): +0.7 ms on the mean (+2.8 ms p90) at the Deck preset, +0.6 ms at
the player copy -- but **+12 ms at the 1080p copy**, where the GPU is the limit and 39 % of the frames wait behind two
others. Memory: +~290 MB of system memory (the third slot's arenas), +~57 MB GPU. Edge's ring: 0 fallbacks.

*Piece 2 (R4): `PS3RECOMP_ENG_DELTA_SIMD=1` (default; commit da61991).* The draw engine's dirty-register scan in two
AVX2 compares. Exact: the old compare's mask beside the new one for every block, 0 differences in 34 M (street), 186 M
(plaza), 30 M (opening) blocks. RSX -0.27 ms (SE 0.06), fps +0.41 % (SE 0.27), 4 rounds.

*R3: `PS3RECOMP_ENG_PREDICT2` (default 0, commit e2a335b).* Two successors per index / vertex cache entry, both
prefetched: the prefetched entry is right more often (index 44 -> 57-62 %, vertex 50 -> 61-67 %), but the RSX thread
paid +0.26 ms (SE 0.10) for the second prefetch: a cost, so off by default (=1 on). Prefetch hints only (exact).

*The candidate* **work/port/hd11z** (edge-gpu e2a335b: this round + the coordinator's Graphics row "Decal rendering"
for PS3RECOMP_ENG_FBFETCH, 8729295; PGO **mg15r** retrained on it under auto in the new real directory
work/pgo-edge10: six runs exit 0 by themselves, routes by draws as mg14's, the real-clock plaza in its high end state;
every module function matched its profile, the engine's `main` did not, as always; sha256 engine a03e897a...d5e0b5,
module b026744a...9c95).

**One sitting** (rx1/fsser.sh, quick street, the Deck preset 800p, GPU auto, the async present, 3 arms rotated /
reversed, 6 rounds):

| Arm | fps | main | RSX | pool | GFX MHz | GPU active | p99 | >33 / >50 |
|---|---|---|---|---|---|---|---|---|
| hd10 (dm1z, installed) | 55.10 | 15.76 | 13.69 | 54.58 | 731 | 88 % | 37.9 | 7.0 / 1.2 |
| hd11z | 56.66 | 16.10 | 13.90 | 55.87 | 739 | 91 % | 35.1 | 5.2 / 1.0 |
| hd11z, this round's switches off | 55.26 | 15.47 | 13.84 | 53.97 | 734 | 87 % | 37.5 | 6.3 / 0.8 |

Rounds as pairs: **hd11z vs hd10 +2.83 % (SE 0.87)**, p99 -2.8 ms (SE 1.0), frames > 33 ms -1.8 a run (SE 0.6); hd11z
vs its off arm +2.53 % (SE 0.75); the off arm vs hd10 +0.29 % (SE 0.42), not slower.

*The install's quick checks on hd11z (the player copy):* start-up "[deck] ... the Steam Deck preset for 0 setting(s)",
"frames in flight: 3", framebuffer fetch on (PS3_RSX_FBF1X_RADV), every setting has a row; the new row "Decal rendering"
through the menu's test hook saves `PS3RECOMP_ENG_FBFETCH=1` (Faster), `=0` (Safe) and the empty line (Auto), and its
effect shows in the GPU busy (12.2-12.7 ms a frame with fetch, 14.3-15.0 with Safe's copies). Real clock at the 60 cap:
standing 60.0 fps, p99 17.0 ms, 0 frames > 33 ms; the plaza 59.8 fps, p99 17.5 ms, 1 frame > 33 ms (37 ms), no stall;
audio late 0; GPU memory 527-561 MB (driver 633-650 MB of 5.3 GB), system memory 1,055 MB. Job replays = hd10's table.

*What is next, ranked by what can still move the frame under auto (estimates):* with the third slot the GPU is 91 %
busy at ~740 MHz (15.2 ms of work a frame at the Deck preset), main 15.8-16.1 ms of CPU, the RSX thread 13.8-13.9 ms.
70 fps (14.3 ms) needs all three below it:
1. **The GPU's frame** (docs/GPU_PASSES.md section 4: the scene passes ~6.6 ms, the post chain ~2.9 ms): now the
   nearest wall at the Deck preset, and the cause of the latency cost at 1080p; needs the in-run dual-render picture
   check first (GPU_PASSES.md section 5, designed, not built).
2. **Main's job waits** (~2.5 ms a frame: the 204 drain at the frame end ~0.75, 213 tokens ~0.7, a 204 token ~0.5):
   204's throughput and 213's DMA path (step 7's items 2-3).
3. **The RSX thread's CPU** (13.9 ms, docs/FRAMES_IN_FLIGHT.md section 6): spread; the next exact items are
   ~0.1-0.3 ms each (the index probe's key array, the descriptor-set table lookups, the per-draw switch loads).
4. **Main's own code** (~12.2 ms): the calling convention (weeks).

**The title's late audio blocks: PS3_AUDIO_CHAIN_PRIO (agent au2, 2026-11-30; branch `edge-gpu`, not pushed; NOTES.md
"2026-11-29 Audio: the title's late blocks (agent au2)", docs/AUDIO_TIMING.md section 6, tools work/bench/au2).** On hd11
the player still heard crackles in heavy fights (cars, soldiers, everything exploding at once), worse at 10 W or 1080p;
their logs: device late ~0 (PS3_AUDIO_PRIO holds), title gaps up to 77 per 10 s. *Cause:* the title (Wwise) mixes on an
SPU of its own one-SPU SPURS instance, driven by the PPU thread AK::EventManager (~7 round trips per 1024-sample frame,
21.3 ms); both ran at nice 0 on CPUs 0-5 with every busy game thread, and under load the SPU thread waited for a CPU
(5.2 ms per frame on average, 100 ms in a bad stretch, against 7-8 ms of its own CPU per frame): the frames came late,
the title's lead in the 85 ms ring melted and the port played cleared blocks (silence): a dropout per gap, each one in
pw-record's capture of the game's stream. *Fix:* the SPU host thread that writes the ring (found through the SPU PUT
hook until its first PUT into the ring, then the hook goes back) and the guest thread AK::EventManager at nice -10
through RealtimeKit (`PS3_AUDIO_CHAIN_PRIO`, default 1), behind the host's own mixer and device thread, now at -15
(`PS3_AUDIO_PRIO_NICE`, default -15; -10 = before), ahead of the game (0).

*How it was found* (NOTES.md for the raw numbers): the title registers no notify queue, so it paces itself. A
diagnostic build (`-DAU2_DIAG`, `PS3_AUDIO_DIAG`) watched the ring's pages: every page is written by that one SPU's DMA.
PS3_FTRACE plus the SPU thread's schedstat split each frame. A street fight with 4 busy threads at nice 0 on CPUs 0-5
(the stress arm; a lower TDP as a test arm was not allowed in this session) reproduces it on hd11z: 199-418 title gaps a
run. pw-record of the game's stream (its real mix into a null sink) holds the same dropouts (838 in the recordings for 837
counted). Per frame (means), the chain at nice 0: wall 13.95 ms = SPU CPU 7.20 + run-queue wait 5.17 + waiting for the PPU's replies
1.22; at nice -10: 11.98 = 7.84 + 1.40 + 1.04. The tail is what matters: catch-up stretches of up to 200 ms became at
most 71 ms. The mixing itself (7-8 ms of 21.3) needs no native.

*Levels* (4 busy threads, the 1080p copy; gaps / xruns per run): hd11z 220/0, 418/0, 199/0; host -10 + chain -10:
1/2, 1/1, 0/8, 0/2, 0/2; host -10 + chain -5: 0/0, 0/2, 0/0; host -15 + chain -5: 1/0, 1/2; **host -15 + chain -10:
0/0, 0/0, 0/0** (the defaults: PS3_AUDIO_PRIO_NICE=-15, PS3_AUDIO_CHAIN_NICE=-10); the fix at =0: 333/0.

*The candidate* **work/port/au2z** (edge-gpu 0b830d2; PGO **mg16r** retrained on it in the new real directory
work/pgo-edge11, the mg15 recipe; engine 191ea58f..., module f1752706...; not installed). Audio check (the street fight,
the real mix into the null sink, 130 s; gaps / xruns / recording's dropouts per run): the 1080p copy with 4 busy threads
0/2/1, 0/4/1, 0/0/0, 0/0/0, 0/0/0; the same with PS3_AUDIO_CHAIN_PRIO=0 PS3_AUDIO_PRIO_NICE=-10 (before) 329/0/328,
56/0/55; the player copy without stress 0/0/0, 0/0/0 at 60.0 fps. Each xrun count sits in one second of its run.

**One sitting** (rx1/fsser.sh, quick street, the Deck preset, GPU auto, the async present, a 1280x800 window, 6 rounds
alternating): hd11z 57.70 fps (SE 0.30), au2z 57.37 (SE 0.38); **au2z vs hd11z -0.56 % (SE 0.92)**, p99 -0.83 ms (SE
1.04), frames > 33 ms -1.0 a run (SE 0.37): within the noise. The fix alone on the same binary (au2z defaults vs au2z
with PS3_AUDIO_CHAIN_PRIO=0 PS3_AUDIO_PRIO_NICE=-10, 6 rounds): **+1.15 % (SE 0.98)**, main -0.30 ms (SE 0.15): no cost.
Added latency: none.

*The host path in SCHED_RR* (`PS3_AUDIO_PRIO=2`, built by bx1, measured here for the first time; the coordinator's extra
arm). On au2z with 4 busy threads: title gaps 0 / 1 / 0, xruns 0 / 0 / 0, and the host threads' run-queue wait ~0.
RealtimeKit granted it every time, and no run hit SIGXCPU or an RLIMIT_RTTIME problem. A 4-round A/B against the
defaults: -0.34 % (SE 1.13). So **tools/play.sh now defaults PS3_AUDIO_PRIO to 2** in its PS3_OVERLAY_DEFAULTS. The
environment and settings.ini still win, and the binary and its PGO profile stay as built.

*Not covered:* a lower TDP as a test arm (not allowed in this session), game mode / gamescope, Windows, and the player's
own fight scene (the street fight plus 4 busy threads gives the same counter pattern). To check after an install: in
the player's next heavy fights the "[cellAudio] late audio" lines (printed only when a counter moved) should show no
title gaps.

**Audio round 2: the title's writer under the player's load (agent au3, 2026-11-30; branch `edge-gpu`, not pushed;
NOTES.md "2026-11-30 Audio round 2: the writer under the player's load (agent au3)", docs/AUDIO_TIMING.md section 7, tools
work/bench/au3).** On hd12 the player still heard crackles in heavy fights, worse at 10 W and at higher render scales,
also above 30 fps. Their logs showed the fix's lines present, the host side at 0 and title gaps 5-77 per 10 s. They play
with the GPU on auto.

*Reproduced* on hd12 with a copy of the player's save (slot 0, the recruitment-office plaza). Cole walks to the road and
holds the bolt stream, with a grenade every 2 s and a blast every 6 s at the traffic for 75 s (work/bench/au3/px2.steps,
a pad replay only). Cars pile up wrecked and burning. On GPU auto with the player's settings, 3 runs each: render scale
2.0 gave 484 / 399 / 285 title gaps a run (61 / 50 / 36 per 10 s), every one a dropout in pw-record's capture of the
game's stream; render scale 1.5 gave 0 / 38 / 41. The old air-shooting fight, an explosion scene on a bench save, manual
1400, scale 2.0, a SCHED_IDLE power load and 6-8 busy threads all gave 0 on hd12.

*Cause:* the title's audio writer is CPU-bound in that scene. It is Wwise's mixer on its one-SPU SPURS instance, the
lifted relocatable modules. At 2.0x on auto the GPU takes the power (~1500 MHz) and the cores run at ~1.8 GHz. The
explosions add voices: 23.4 M cycles a Wwise frame against 18.8 M in the old fight, at 1.6 GHz effective. That is
14.6 ms of the 21.3 ms frame on average and 16.9 ms in the heaviest seconds, with catch-up stretches of up to 360 ms of
continuous work. Run-queue waits are 2 % of the writer's busy time and the round trips with AK::EventManager 12 %. A slow-down of the writer alone (`PS3_AUDIO_DBG_WDELAY_US`, bench only) shows a cliff: no gaps
at an 11 ms writer frame, 2-22 per 10 s at ~15 ms, ~130 at ~18 ms. What grows with the explosions is the per-voice module
relocmod_008f7300 (×1.8 between the light and the heavy seconds; ~40 % of the writer). A fixed bus effect
(relocmod_0090ce80:0x16D8, ~15-19 %) does not grow.

*Built and measured* (engine/libs/audio/cellAudio.c, vk_overlay_menu.inc; commits fdd2240 and 5a245cd):
- **`PS3_AUDIO_HOLD=4` (default; the menu's Audio page "Sound buffer": Off / Small (21 ms, default) / Large (43 ms),
  live)**: the mixer keeps n more blocks queued for the device (n x 5.33 ms: **+21.3 ms**, a fixed delay that never grows)
  and waits for the title's next block instead of playing it unwritten. Written marks come from the SPU PUT hook, which
  stays in. The wait ends at the latest when the queue is down to two device buffers. The samples are the same, only
  later. In the player's scene at 2.0x on auto: **0 / 0 / 0 title gaps and 0 / 0 / 0 dropouts** with n = 4 (heavy runs,
  at most 254 waits a run, the longest 27.6 ms), 0 / 0 / 0 with n = 8 too, against 285-484 on hd12. `=0` (the row's
  Off) is exactly hd12. The player agreed to it (relayed) as a menu option.
- `PS3_AUDIO_CHAIN_RT` (the chain in SCHED_RR below the host path, with a SIGXCPU fallback and a 40 ms block guard):
  off by default, the switch kept. With the buffer on, in the scene and in the scene with the writer slowed (the 10 W
  stand-in), 3 + 3 runs against `=0`: the writer's run-queue wait went to ~0 and fewer waits ran to the floor, but the
  gaps were not lower (slowed: 17 / 42 / 48 against 16 / 20 / 16). A real-time audio thread still ran past RLIMIT_RTTIME
  in 4 of the 6 runs; the fallback caught it each time. fps and p99 showed no difference beyond the spread. That fails
  the player's condition ("do not ruin game performance or stability"). Section 6's untested `PS3_AUDIO_CHAIN_PRIO=2`
  (SCHED_RR without a handler) killed a game with SIGXCPU once: not to be used.
- `PS3_AUDIO_DBG_WDELAY_US` (bench only): the writer slowed alone, the stand-in for 10 W in these tests.
- Not done: a faster writer, the next round (see AUDIO_TIMING.md section 7's plan): an exact native of the per-voice
  module (~41 %, x1.8 with the explosions) and the reverb-like bus effect (~16 %) could take the heaviest frame from
  16.9 ms to ~11.5 ms at 1.8 GHz, so 10 W has margin and the buffer could shrink.

*The candidate* **work/port/au3z** = edge-gpu 5a245cd (PS3_AUDIO_HOLD default 4, the "Sound buffer" row, PS3_AUDIO_CHAIN_RT default 0),
PGO **mg18r** retrained on that code by au2's recipe. The work: the instrumented build build-pgogen18; the six training
runs of au3/pgotrain-mg18.sh (spin, spot1, videoA, videoB, plaza, street; GPU auto; every one exit_code 0); the merges
mg18 and mg18r (REAL=5 REALW=2: the player's deck.profdata read only). All of it went into the new real directory
**work/pgo-edge12**, made first; work/pgo was never touched. The build reports "PGO: 1 function(s) changed since the
profile and compiled without it; hottest: main" (the engine) and "every compiled function matched its profile" (the
module). sha256: engine 8fc0d2a06e492deda565be476eca45e86ed654b032e9e078988f98507e33cfaf, module
aae62aa6af22a79a5f538f09abca3e554b70526f1db8ab0c6f335688b839ed39. Not installed.

One sitting (rx1/fsser.sh: quick street, the Deck preset 800p, GPU auto, the async present, a 1280x800 window, 6 rounds
alternating; au3/final.out, final-table.txt):

| | fps (SE) | rounds | main / RSX ms | p99 | frames > 33 / > 50 ms a run |
|---|---|---|---|---|---|
| hd12 (au2z) | 56.49 (0.37) | 56.41 55.99 56.15 57.35 57.75 55.30 | 15.94 / 14.13 | 32.9 ms | 3.83 / 0.83 |
| au3z | 56.69 (0.24) | 56.38 56.44 56.67 56.91 56.00 57.74 | 15.89 / 13.78 | 33.5 ms | 4.83 / 1.33 |

au3z vs hd12 by round: fps **+0.38 % (SE 1.00)**, main -0.04 ms (SE 0.16), RSX -0.35 ms (SE 0.08), p99 +0.55 ms (SE 0.88),
frames > 33 ms +1.0 a run (SE 0.45). That is within the noise, except one more frame over 33 ms a run (2.2 SE; worth
watching). The buffer's PUT hook, in for the whole run, costs nothing visible.

The audio check (au3/s11.arms, s11-table.txt; GPU auto, the real mix into the null sink, pw-record; the player's scene
window 5-84 s):

| arm | title gaps | dropouts in the capture | xruns | waits (to the floor), the longest | fps | p99 |
|---|---|---|---|---|---|---|
| the scene, 2.0x, the defaults (Small) | 0, 0, 0 | 0, 0, 0 | 0, 0, 0 | 39 (4), 574 (39), 17 (1); 27.6 ms | 35.6, 31.0, 35.3 | 31.2, 35.4, 32.0 ms |
| the scene, 2.0x, the row's Off (PS3_AUDIO_HOLD=0) | 352 (44 per 10 s) | 351 | 0 | - | 31.7 | 35.0 ms |
| the scene, 1.5x, the defaults | 0 | 0 | 0 | 56 (3) | 51.7 | 23.6 ms |
| the scene, 1.0x (the player copy at scale 1), the defaults | 0 | 0 | 0 | 0 (1) | 59.2 | 19.0 ms |
| au2's arm: the old fight, the 1080p copy, 4 busy threads | 1 (outside the window) | 1 in the whole capture | 0 | 0 (1) | 29.3 | 53.0 ms |
| the SIGXCPU fallback: PS3_AUDIO_CHAIN_RT=1, the writer spinning 150 ms a PUT | - | - | 0 | 1 (890) | 18.1 | - |

The row's Off gives hd12's numbers (hd12 itself: 285-484 gaps). In the last arm one SIGXCPU came, the fallback took all
four real-time audio threads back to their nice levels and the run ended normally (exit code 0). The fallback's log
shows the threads still in SCHED_RR when its RealtimeKit calls began, so the handler's own sched_setscheduler call did
not take; the RealtimeKit calls (milliseconds later, inside the 100 ms between the soft and the hard limit) did. Worth
a look if the switch is ever used; it is off by default.

**Audio round 3: the buffer's 85 ms holes (agent au4, 2026-11-30; branch `edge-gpu`, not pushed; NOTES.md "2026-11-30
Audio round 3: the buffer's 85 ms holes (agent au4)", docs/AUDIO_TIMING.md section 8, tools work/bench/au4).** On hd13
the player heard "the same or worse" cuts. A recording of their session (2.0x, Sound buffer Large) showed 103 of 108
dropouts were exactly 16 blocks (85.3 ms) of digital silence, one for each time the buffer ran out (a wait "held to
the floor"). au3's "0 gaps" was wrong: the engine counted gaps only up to 8 blocks, and the capture check stopped at
about 8 blocks. AUDIO_TIMING.md section 7 is corrected in section 8.

*The cause* (a diag build, block by block): at the floor, hd13 gave up on the late block. The port then counted as
stalled, so the mixer refilled the device queue at once, consuming 6-10 unwritten blocks in 0.05 ms. The title's late
frame landed about 2 ms later, behind the reader, and played one ring (16 blocks) later. 17 of 17 give-ups were such
ring slips.

*The fix* `PS3_AUDIO_HOLD_PAD=1` (edge-gpu 9a64e3d; default on with the buffer; 0 = hd13's give-up): at the floor,
the mixer keeps the read index and feeds the device 5.33 ms of silence at a time until the block lands. The wait is
limited by `PS3_AUDIO_HOLD_PAD_MS=200`; after the limit, the unwritten blocks go at the device's pace, never in a burst.
Off is still hd12's reader. The 10 s line also counts "long gaps", "padded / resynced" and the delay.

Measured in the player's explosion scene (GPU auto, 3 runs an arm, work/bench/au4/m1-table.txt; silent ms a minute
inside sound, mean (SE); xruns 0 in every run):

| arm | hd12 | hd13 | the fix |
|---|---|---|---|
| 2.0x: silent ms a minute | 1445 (943) | 972 (357) | 741 (318) |
| 2.0x: the longest; runs >= 20 ms a run | 85.3 ms; 10.0 | 85.3 ms; 15.0 | **26.7 ms; 2.7** |
| 1.5x: silent ms a minute; the longest | 54 (41); 16.0 ms | 130 (99); 85.3 ms | 45 (39); 16.0 ms |
| 1.5x + 4 busy threads | 11; 16.0 ms | 0 | 0 |

The fix removes the 85 ms holes. The total silence at 2.0x is 24 % lower, but that is inside the noise: the fix reaches
the floor about 8x as often, each time with a short pad of about 8 ms, and the silence left is the CPU-bound writer's
own deficit. The 4-busy-thread arm does not stand in for 10 W: it slows the whole game, so the writer has less to do.
The fix adds no delay (mean 81.9 against 86.1 ms for hd13's mode on the same binary; no growth over a run).

*The sitting* (hd13 against the fix, the quick street run, Deck preset 800p, GPU auto, 6 rounds; au4/sit-table.txt):
57.65 (SE 0.38) against 57.45 (SE 0.45) fps, **-0.32 % by round (SE 0.97)**; p99 34.0 against 31.1 ms (-2.92, SE 2.15).
There is no fps cost. *No candidate yet:* the PGO retrain (into a new work/pgo-edge13; au4/chain-cand.sh, written, not
run) waits for the round's final code, since a time stretch when the lead runs low may join it (a sketch is in
AUDIO_TIMING.md section 8).

**The sound engine faster, round S1 (agent se1, 2026-11-30; branch `edge-gpu`, not pushed, nothing installed; NOTES.md
"2026-11-30 Sound engine speed-up S1 (agent se1)", docs/AUDIO_TIMING.md section 9, tools work/bench/se1; code edge-gpu
8cf8bf0 + eecd008).** The writer
(Wwise on the audio SPU) is CPU-bound; the player's 10 W session was ~16 % short of real time. Each piece has its own
switch (default on, =0 = before) and is listed in tools/play.sh:

- *A live check* `PS3_SPU_NATIVE_CHECK=<n>` (default 0, bench only) and *region natives* in the lifter (natives.txt
  `T@H:C`): a native takes over a stretch of a lifted function; checked, it runs on a copy of the SPU context and is
  compared with the lifted region at its exit (all registers, the local store, the MFC fields, the DMA log).
- `PS3_NATIVE_REVERB=1`: the reverb's FDN loop and allpass loop (relocmod_0090ce80, 75 % of its 0x16D8) natively,
  exact (the last iteration in the lift's own statements). Live check, every call, three scenes: 1,691,610 + 105,972
  checks, **0 differ**. The reverb 2.2x faster: **-1.1 ms of the writer's 21.3 ms frame** (at 1.6 GHz).
- `PS3_SPU_PUT_WIDE=1`: a DMA PUT's copy in 16-byte stores (unit test 0 differ): the copy 2.12 -> 0.95 % of the writer
  (-0.12 ms a frame). `PS3_SPU_GET_PREFETCH=1`: the GET copy 1.24 -> 1.14 % of the writer (small, no cost).
- The float slow path: analysed, nothing kept (it is the unused lanes of two per-voice IIR filters saturating; an
  exact faster slow body was 5 % slower). The cure is part of the next round (S2: the per-voice decoder and filters).

Measured (the explosion scene px2 at 2.0x, GPU auto, 3 runs an arm): the writer 703 -> 663 ms/s, 24.6 -> 22.7 M cycles
a Wwise frame, silent 1,321 -> 377 ms a minute (wide spread). The 10 W stand-in (labelled: GPU manual 1600 MHz, cores at
1.45 GHz) reproduces the player's 10 W silence (hd14t 9.7 s a minute; their session 9.4) and se1a cuts it 30 % to 6.9
s: still short, S2 is needed. The sitting (quick street, Deck preset): fps +0.25 % (SE 0.83), no change. Replays: dm1's
table. No candidate this round (no PGO retrain: the test builds reuse mg18r). *Next (S2, planned in AUDIO_TIMING.md
section 9 with a loop-level profile):* the two per-voice biquads, the dequantisation loop 008f7300:0x2568 (4.5 % of the
writer alone), the inverse transform's data movement, the integer decode stages: ~4 ms of the heavy frame.

**The sound engine faster, round S2 (agent se2, 2026-11-30; branch `edge-gpu`, not pushed, nothing installed; NOTES.md
"2026-11-30 Sound engine speed-up S2 (agent se2)", docs/AUDIO_TIMING.md section 10, tools work/bench/se2; code edge-gpu
c3d46d8).** S1's plan items 1 and 2, as region natives proven with S1's live check; each piece has its own switch
(default on, =0 = the lifted loop) and is listed in tools/play.sh:

- `PS3_NATIVE_BIQUAD=1`: the two per-voice biquads (relocmod_008f4300:0xC4, relocmod_00907980:0x118). Their unused lanes
  carry a recurrence and saturate at the SPU's Smax, so the native computes all four lanes exactly (the sample lane in
  single precision with an overflow-flag verdict, all lanes in exact doubles, the last iteration in the lift's own
  statements); the lifted code's float slow path goes with it. The filters: 10.9 -> 4.7 % of the writer, -0.78 ms a
  frame (-1.01 in the heavy third).
- `PS3_NATIVE_DEQUANT=1`: the decoder's dequantisation loop 008f7300:0x2568: -0.53 ms a frame (-0.66 heavy).
- `PS3_NATIVE_TWIDDLE=1`, `PS3_NATIVE_RADIX2=1`: the inverse transform's three twiddle loops and two radix-2 passes:
  -0.49 and -0.24 ms a frame (-0.65 / -0.28 heavy).

Exactness: offline against the lift's statements 0 differ (random and adversarial contexts); live, every call, in px2
2.0x / 1.5x and the street fight: 349,105 + 46,767 biquad checks, 3,376,253 dequantisation, 390,371 per twiddle loop,
3,531,794 per radix-2 pass, **0 differ**, 0 lost. Measured (px2 2.0x, GPU auto, 3 runs an arm): the writer 676 -> 594
ms/s, **23.3 -> 19.2 M cycles a Wwise frame (-17.7 %)**, light / heavy 11.7 / 16.9 -> 9.5 / 15.5 ms, silent 489 -> 42 ms
a minute, fps unchanged (the scene is GPU-bound). **The 10 W stand-in** (labelled: GPU manual 1600 MHz): silent ms a
minute hd14t 8,325, se1a 6,543, se2b **464** (runs of 20 ms or more 110, 98, 3 a run): the writer now nearly keeps up at
the stand-in's clocks. The sitting (quick street, Deck preset): +0.44 % (SE 0.71), no change. No candidate this round
(no PGO retrain: the test build se2b reuses mg18r). *Next (S3, AUDIO_TIMING.md section 10):* the transform's post loops
and bit-reversal, 0x4398's loops, then the integer decode stages; the biquad native's in-game cost (2.4x its bench).

**Audio round 4: the time stretch, and the sound candidate st1z (agent st1, 2026-11-30 / 12-01; branch `edge-gpu`, not
pushed, nothing installed; NOTES.md "2026-11-30 Audio time stretch and the sound candidate (agent st1)",
docs/AUDIO_TIMING.md section 11, tools work/bench/st1; code edge-gpu 714b619).**

The stretch:
- `PS3_AUDIO_HOLD_STRETCH` (default **0**; `=1` with the buffer on). When the title's audio writer runs late, the mixer
  plays its blocks up to a few percent longer, with the pitch kept. It is WSOLA in its sparse form: a block now and then
  is 2.7-13.3 ms longer, spliced where its sound repeats best. There is no FIFO and no delay of its own. Its other
  switches are `_MAX` (1.04) and `_LO` / `_HI` (8 / 12 blocks of slack); it is listed in tools/play.sh.
- **Exact at r = 1, proven in game.** Held at r = 1, what the device got equalled the pre-stretch mix byte for byte
  (22,929 blocks). Stretching, 22,644 blocks were bit-identical and all 112 splices were verified to the bit. That proof
  also caught a bug (a splice's tail read before the mix buffer when L > 256), fixed before any measurement.
- **Offline, on the player's own session.** 0 of 1,015 splices step beyond their source by more than 1e-3; the pitch is
  kept (220.00 -> 220.01 Hz, where a resampler gives 211.5); listening samples are in work/bench/st1/listen/.
- **Cost.** 2-6 us a stretched block on the mixer thread.
- **Off by default: it did not clearly beat the pad alone at the 10 W stand-in.**
  - 3 rounds: se2b 3,412 (SE 334) against the stretch's 3,268 (1,333) ms of silence a minute.
  - A within-run A/B: +49 (SE 113) ms of pad a window for the defaults, -125 (143) for 1.06 with LO 12.
  - Where the pads are, the writer is 10-15 % short and the stretch adds ~1 % of the time.
  - At GPU auto it has almost nothing to fix: se2b 47 / 0 ms a minute at 2.0x / 1.5x.

**The candidate st1z** (S1 + S2 + the pad + the buffer + the stretch, off):
- A fresh PGO retrain on the final code: mg19 / mg19r in the new work/pgo-edge13, mg18r's recipe. The module matched
  its profile everywhere; the S1 / S2 natives now have counts.
- Hashes: engine `2caeb832e72f0033770539513ea3ca1bb5a6f60344d4326d2aed0cd4509702e0`, module
  `ffffec5af135ed7dd1c81a5b5776215f39731fb866e64edd07fb3062ba912cba`.
- **The 10 W stand-in** (GPU manual 1600, px2 2.0x; hd14t / st1z / se2b, 5 rounds interleaved): silent ms a minute
  **7,699 (2,044) / 989 (627) / 4,670 (1,482)**.
  - Every st1z run is below its round's hd14t run; runs of 20 ms or more fall 118 -> 13 a run.
  - The writer: 20.37 / 17.17 / 18.51 M cycles a Wwise frame.
  - Load-matched (10 s windows binned by the writer's ms/s), st1z pads far less in every bin both arms share. The
    writer's ms/s is not the same scene load on different code; scaled by an estimate, hd14t still pads several times
    more.
- The start test: Off / Small / Large from the settings copy, plus the live switch, all pass; Off = hd12.
- **The sitting** (quick street, the Deck preset 800p, GPU auto, 6 rounds): hd14t 56.96 (SE 0.34), st1z 57.50 (SE 0.25)
  fps; by round +0.97 % (SE 0.57), p99 +0.62 ms (SE 1.30), frames over 33 ms +0.33 a run (SE 0.67): no cost.
- **Not installed**: the player decides.

**The sound engine faster, round S3 (agent se3, 2026-12-01; branch `edge-gpu`, not pushed, nothing installed; NOTES.md
"2026-12-01 Sound engine speed-up S3 (agent se3)", docs/AUDIO_TIMING.md section 12, tools work/bench/se3; code edge-gpu
7bd3d4d + ab89f2c).** The voice decoder's (relocmod_008f7300) transform, the rest, and two of its other loops natively,
each exact bit for bit with its own switch (default 1, `=0` = before; tools/play.sh):
- `PS3_NATIVE_BITREV` (the bit-reversal 0x3D48 and its swap; integer, two passes, the last swap and the last iteration
  in the lift's statements), `PS3_NATIVE_POST` (the post loops 0x3E90 / 0x3F68 / 0x4068), `PS3_NATIVE_PCM` (the output
  stage's float-to-16-bit loops 0x45F8 / 0x4728), `PS3_NATIVE_SCATTER` (the unpack stage's scatter-add 0x1B10). The lifter
  now takes `T@H:C+X` (the live check's probe on a region's second way out).
- **Exact:** offline 0 differ (random realistic and adversarial contexts); live (`PS3_SPU_NATIVE_CHECK=1`, every call,
  px2 2.0x / 1.5x / the street fight, se3a + se3b) bit-reversal 197,237, post loops 197,237 / 197,237 / 178,172, output
  loops 268,712 / 223,048, scatter-add 15,747,993 checks: **0 differ**, 0 lost.
- **px2 2.0x, GPU auto** (base st1z, test build se3b on st1z's profiles, no retrain): per piece, switch off -> on, its
  own code -0.50 / -0.23 / -0.42 / -0.19 ms a Wwise frame (-1.34 together, the heavy third -1.55). st1z against se3b,
  7 runs each: the writer 17.69 -> 16.36 M cycles a frame (-7.5 %, SE ~1: the scene's load swings more than that), S3's
  stages 3.33 -> 2.27 ms a frame, silent 22 -> 5 ms a minute; fps 31.5 / 31.2 with the order alternating. Without a
  retrain the compiler stops inlining 0xEF0 into the 0x1888 stage, so that stage is about even against st1z for now.
- **The 10 W stand-in** (GPU manual 1600, px2 2.0x, st1z / se3b, 5 rounds): silent ms a minute **1,544 (985) / 915 (369)**,
  per run 5,335 101 648 1,551 85 / 1,288 899 57 235 2,094; S3's code 3.87 -> 2.85 ms a frame. Confounded by the reverb's
  bimodal load (3 of 5 st1z runs in its light mode, 1 of 5 se3b runs): with the full reverb st1z 3,443 (n 2) / se3b 1,085
  (n 4) ms a minute. Still short in the heaviest windows (se3b's worst run 2.1 s a minute).
- **The sitting** (quick street, the Deck preset 800p, GPU auto, 6 rounds): st1z 58.11 (SE 0.28), se3b 57.80 (SE 0.18)
  fps; by round -0.52 % (SE 0.40), p99 -0.63 ms (SE 1.04): no change.
- *Next (S4, AUDIO_TIMING.md section 12):* the codebook decode 0x1068 (~10 % of the writer, five variants of one
  per-symbol loop), the integer loops 0x1B78 / 0x48F8 / 0x2720 (~9.5 %), the scatter-add's per-call cost, the biquad's
  in-game cost, then a block-level profile of the bus stage 00905b00:0x30 (6.8 %) and libsre (6.2 %). An install
  candidate with S3 needs its own PGO retrain (it should also give 0xEF0's inlining back).

**The sound candidate se3z, then se3h (agent cz2, 2026-12-01; branch `edge-gpu`, not pushed, nothing installed; NOTES.md
"2026-12-01 The sound candidate se3z (agent cz2)", docs/AUDIO_TIMING.md section 12's end, tools work/bench/cz2).** No new
code. It is a PGO retrain on the final code (03551e0) and the checks.
- **The retrain.** mg20 / mg20r in the new real directory work/pgo-edge14, st1's chain and recipe (six runs, all exit 0).
  - Every S3 native has counts.
  - se3z: the module matched its profile in every function; the engine in all but `main` (cold).
  - 0xEF0 is inlined into the 0x1888 stage again (no measurable gain from it).
- **se3z** (work/port/se3z, mg20r for both): engine `3162c103...`, module `ac37084b...`.
- **The live check** (every call, px2 2.0x): every audio native 0 differ, 0 lost.
- **The 10 W stand-in** (LABELLED: GPU manual 1600, px2 2.0x; hd14t / st1z / se3z, 6 rounds rotating):
  - silent ms a minute **6,110 (972) / 2,761 (643) / 1,542 (562)**; runs >= 20 ms 55 / 33 / 16 a run;
  - se3z - st1z by round -1,218 (SE 915); se3z is below hd14t in every round;
  - the reverb's two load modes switch inside runs. By 10 s window and mode, se3z pads least in both: full 1,203 / 584 / 413,
    light 932 / 315 / 93 ms a window.
- **px2 2.0x, GPU auto** (st1z / se3z, 3 rounds): silent 66 / 0 ms a minute, fps 32.2 / 33.4, the writer -1.78 M cycles
  a frame by round (SE 0.71).
- **The sitting found a cost in se3z's engine.** se3z ran -1.68 % fps against hd14t (SE 0.54, 6 rounds). The RSX thread took
  +0.75 ms a frame (SE 0.04).
  - The engine's code has not changed since 714b619 (se3b's engine .text = st1z's), so the cost is mg20r's engine profile.
  - A hybrid (se3b's mg19r engine + se3z's module) took it back: rsx 13.76 against se3z's 14.35 and hd14t's 13.57 ms, fps
    +1.03 % against se3z (SE 0.59).
- **The candidate is se3h** (work/port/se3h, copies): se3z's module with the engine on mg19r.
  - engine `06a2aaa0d675ee53ce66490fbebfdd650218feedfae0ac4e8cc17bb39856bf43`
  - module `ac37084ba3cbdb4c05f56cd26e5ddf48608763b9ab21698885f846d77822f119`
  - Its sound at the stand-in equals se3z's within the noise (3 rounds; the engine's DMA path 1.49 / 1.49 ms a frame).
  - Its sitting (se3h / st1z / hd14t, 6 rounds): fps 57.38 / 58.02 / 57.65. By round, se3h is -1.11 % against st1z
    (SE 0.86) and -0.47 % against hd14t (SE 0.73). Without se3h's one outlier run (its first: the RSX thread 14.62 ms, its
    others 13.58-13.70), se3h is -0.42 % against st1z (SE 0.63). The module (S3 on mg20r) shows no cost within the noise.
- **The start test** (se3z): the Sound buffer row Off / Small / Large and the live menu switch all work.
- **Not installed**: the player decides.

**Installed 2026-12-01 07:28: hd14** (the player: "Can you install?") = edge-gpu f8a9826, tag hd14, exe dir work/port/se3h:
engine 06a2aaa0 (mg19r, work/pgo-edge13; its .text = st1z's; the engine code is unchanged since 714b619, and mg20r's
engine cost the RSX thread +0.75 ms), module ac37084b (S1 + S2 + S3, mg20r, work/pgo-edge14). The pad and the buffer
as hd14t; the stretch off. 10 W stand-in silent ms a minute: hd14t 6,110 -> se3z 1,542 (se3h = se3z within noise);
sitting se3h vs hd14t -0.47 % (SE 0.73).
- Backups: E/work/port/installed-hd14t-20261201/, E/{input.toml,settings.ini,tools/play.sh}.installed-hd14t-20261201,
  saves E/saves-backup/before-hd14-20261201-072840 + <player>/../infamous2-saves-backup-before-hd14-20261201-072840.
- Start test play/20261201-072845: started, the audio lines as expected (HOLD 4, PAD 1, STRETCH 0, PRIO 2, CHAIN), exit
  clean; slot 0's STATE / PARAM.SFO / ICON0.PNG restored from the backup, all 86 save files verified.
- Rollback: `git -C E switch -C installed hd14t` + the two binaries from E/work/port/installed-hd14t-20261201/.

**The roadmap order, agreed with the player 2026-11-30** (written down 2026-12-01; the sound first, then the frame):
1. The sound: the pad (au4, hd14t), S1, S2 and the stretch (st1) are done; the candidate st1z waits for the player's
   OK (as hd14). Still short at the 10 W stand-in (~1 s of silence a minute in the heaviest fights), so **S3** (the
   writer's remaining loops and its integer decode, AUDIO_TIMING.md section 10's plan) comes next, then one more
   install with its own PGO retrain. (2026-12-01: S3 done by se3, not installed, above; S4's plan in AUDIO_TIMING.md
   section 12. The install candidate with S3 and its retrain: se3h, built and checked by cz2, not installed, above.)
2. The GPU frame: first an in-run dual-render picture check, then the scene and post passes (the nearest wall to
   70 fps at the Deck preset 800p).
3. The main thread's job waits: 204's drain at frame end and 213's ordering (~2.5 ms a frame). (2026-12-01: round jw1,
   below: the runner's page masks kept, main's waits 2.73 -> 2.55 ms a frame on the timeline; not installed. Rounds jw2 and jw3,
   below: 204's STALE / FPUPLOAD / OP11B declines native, 213's branches, the job API's calls direct; not installed.)
4. The RSX thread's small items.
5. The main thread's own code (weeks).
- Along the way: a 70 fps cap option, frame-pacing checks every round, the 216 lift exclusion (2026-12-01: done by jw1,
  its gain waits for the retrain).
- Open, the player's call: live resolution / aspect changes (~1-2 days).
- Every install: asked first, saves backed up twice, a fresh PGO retrain on the final code.

**GPU frame round 1 (agent gp1, 2026-12-01; branch `edge-gpu`, not pushed, nothing installed; NOTES.md "2026-12-01 GPU frame
round 1 (agent gp1)", docs/GPU_PASSES.md sections 6-8).** Every run GPU auto, PS3RECOMP_DECK_PRESET=0, HUD on; check runs on
-DRX1_DUAL builds, GPU tables on CP1_GPU_DIAG builds; the engine profile hd14's (mg19r), the module se3h's.

*1. The in-run dual-render picture check* (`PS3RECOMP_VK_DUAL`, check builds only; GPU_PASSES.md section 6). Old vs old 0 (draws
with copies 1,088, with fetch 1,236; decodes 9,283 + snapshots 7,028); deliberately changed passes caught (a one-pixel shift:
663 of 1,942 draws; a one-bit test shader: every decode and snapshot). Running a draw's body twice is not always the same
work (11-23 % of the picked decal draws record more indices the second time: the first run's leftovers in the draw-collection
buffers), so the frame's way runs first and a digest of both runs guards each compare (those draws are excluded and counted).
*First use: PS3_RSX_FBF1X_RADV at the Deck preset* (framebuffer fetch vs the per-draw copies): street 1,427 and plaza 12,612
draws, 0 px differ; the opening 18 of 14,727 draws differ, all one decal program (d85c140c710de801, the pier's stripes), and that
program also differs from itself under fetch (12 of 800 draws): a race inside a self-overlapping decal draw, not a fetch-vs-copy
mapping error. Everything else is byte-identical.

*2. Per-program GPU time* (`PS3RECOMP_VK_GPU_PROF=3`; GPU_PASSES.md section 7): five one-draw full-screen programs of the forward
pass are 1.88 of its 2.68 ms (f384f111ad5956ba alone 1.03 ms); the decal pass's 0.65 ms is 55 % one full-screen draw
(d19bc3a8f8f548d7, 0.36); the G-buffer's 3.1 ms is spread over 79 programs (d206f53b30311400 0.84 ms in 90 draws).

*3. The first exact GPU savings: none this round.* The decode skip (`PS3RECOMP_VK_ZSKIP`, exact by a change serial) was built
after the check showed half the zrgba decodes identical to the previous one, and never fired: every identical decode followed a
pipeline that could have written the depth. FXAA + CAS fused: FXAA 1.00 / CAS 0.42 / both 1.20 ms measured, a fused pass saves
~0.05-0.1 ms of traffic and recomputes FXAA on the tile borders (+0.13-0.27 ms): not built. So no candidate and no sitting;
the GPU frame at the Deck preset stays 15.2-15.6 ms (GPU_PASSES.md section 7's runs).

*What is next for the GPU, ranked (sizes measured, gains estimated):* (1) the forward composites f384 / 32bc / 5931 / c18a and the
decal pass's d19b: 2.2 ms in five full-screen draws; what each spends (ISA, fetches, the decompiled code) first, then a cheaper
program proven byte-identical with a dual-check kind for "another pipeline for the same draw"; (2) the G-buffer's top programs
(d206 0.84, 3075 0.30, a7a0 0.21 ms); (3) the fetch race on self-overlapping decals (picture: copies 0 of 823 draws of d85c
differ run to run, fetch 12 of 800; the player's call). (The 63 -> 87 indices are the check's own artefact: the second run of the
body reads back state the first left in the draw-collection buffers; a normal frame runs it once.)

**GPU frame round 2 (agent gp2, 2026-12-01; branch `edge-gpu`, not pushed, nothing installed; NOTES.md "2026-12-01 GPU frame
round 2 (agent gp2)", docs/GPU_PASSES.md sections 9-13).** Every run PS3RECOMP_DECK_PRESET=0, HUD on, GPU auto unless a
labelled 1000 MHz arm; check runs on -DRX1_DUAL builds, GPU tables on CP1_GPU_DIAG builds of the same tree; the engine profile
hd14's (mg19r), the module se3h's.

*1. What the costly programs spend* (a new diag, `PS3RECOMP_VK_PSTATS`: RADV's statistics and ISA per engine pipeline;
GPU_PASSES.md section 9). No program spills or uses scratch, VGPRs 8-40, 24-32 waves a SIMD; glslang has no optimiser
passes in this build and NIR scalarises the decompiler's `r[48] / h[48]` completely: the emitted form is not a lead. f384 (1.03
ms) is ALU-bound: 337 vector instructions and 33 transcendentals a pixel, 26 of them the 13 `pow` of the texture gamma decode
and the sRGB output (stubbing the decode's pow out: -0.16 ms, inexact, diag only). 32bc / 5931 and the G-buffer programs
(DXT1 / DXT5, trilinear, 3 targets) are texture / bandwidth-bound; d19b (a 922-vertex decal mesh) and c18a are ALU-heavy on
~1/4 of the screen.

*2. Kept: `PS3RECOMP_VK_PS_WAVE32` (on)* (GPU_PASSES.md sections 10-11). The forward composite f384 runs as 32-wide waves
(VK_EXT_subgroup_size_control, per program: the decompiled program carries a mark into its SPIR-V, so the prewarm builds
the same pipeline); RADV runs fragment shaders 64-wide by default, which an RDNA2 SIMD issues twice. Same bytes: the new
dual-check kind pso (the same draw with the other pipeline) 0 px differ on the street (1,535 f384 draws), the plaza (7,091),
the player's settings copy (1,795) and the opening (15,520); pso0 0; psot (a test pipeline) caught 1,470 of 1,470. GPU time:
f384 0.795 -> 0.707 ms at a fixed 1000 MHz (-11 %; nothing else moves; busy 12.42 -> 12.34), 0.990 -> 0.903 at GPU auto.
32-wide for every program is not a gain (the blur / DOF / sun-mask programs and the backend's passes get slower; section 5).

*3. Built, OFF by default: `PS3RECOMP_ENG_FBF_RACE`* (GPU_PASSES.md section 12). The pier's stripe decal (d85c140c710de801)
races under framebuffer fetch (its own triangles overlap); with =1 it takes the per-draw target copies: fbf0 on the opening
0 of 15,243 draws differ (d85c's 1,460 included). The cost on the pier: ~+1.2 ms of GPU work a frame (a render-pass break and
three 1280x720 copies per d85c draw, ~1.6 draws a frame; under auto the GPU clock 696 -> 985 MHz, GFX +0.78 W). A measurable
cost: the player decides. Found on the way: the per-draw copies path (what =1 uses) misses the "PIER13" sign decal
(253fa4c8bfc0f2ad) in 2 of 1,685 draws on the opening (fetch draws it every time, and does not race: 0 of 1,704): to be
explained before =1 is offered.

*4. The candidate gp2c* (work/port/gp2c: commit 3f7bc2e, engine 51b34493..., module se3h's; vs hd14 = se3h, GPU auto, the
async present, a 1280x800 window). The sitting (quick street, the Deck preset 800p, 6 rounds alternating): hd14 57.36 fps (SE
0.39), gp2c 57.66 (SE 0.25), +0.56 % by round (SE 1.03): within the noise; p99 32.7 / 31.7 ms, frames > 33 ms 4.2 / 3.7 a
run; GPU 756 / 757 MHz, cores 3,082 / 3,075 MHz, socket 14.92 / 14.97 W (CPU 9.34 / 9.35, GFX 2.26 / 2.29). The 1080p 16:10
copy (3 rounds): 48.34 (SE 0.22) / 48.58 (SE 0.11), +0.51 % (SE 0.48); GPU 1,250 / 1,256 MHz. The sound (px2 at 2.0x, the player's
settings copy, one run each): silent ms a minute se3h 8.1 (2 short runs, the longest 5.3 ms) / gp2c 0, xruns 0 / 0: no
regression.
The f384 saving (~0.09 ms of a 15-16 ms GPU frame at ~750 MHz) is too small for the fps to show it; it is kept because it is
exact (the player's rule).

*What is next for the GPU:* the programs examined have no more exact savings of size (GPU_PASSES.md section 13): f384's
remaining cost is the gamma decode and sRGB output (an exact table only for its two point-sampled 8-bit inputs, ~0.06 ms at
most; inexact sRGB views up to ~0.16 ms), the G-buffer and the other composites are texture / bandwidth-bound. Unexamined:
the full-screen blur / DOF / glow / sun-mask programs (1.45 ms at 1000 MHz) and the backend's light (0.96), AA / CAS (0.86),
SSAO (0.69) and depth decodes (0.65); the 32-wide test says they are texture-bound as well. The GPU frame has no further
exact saving of size in sight: move on to the main thread's job waits.

**Main's job waits (agent jw1, 2026-12-01; branch `edge-gpu` 76be7dc, 12177c2 + docs, not pushed, nothing installed; NOTES.md
"2026-12-01 Main's job waits (agent jw1)", docs/SPU_DMA_PATH.md section 11, docs/SPU_GROUP_ENTRY.md section 5).** Every run
GPU auto, PS3RECOMP_DECK_PRESET=0, the Deck preset ini, a 1280x800 window (KWin: 1280x718), HUD on, the async present;
timelines on -DSZ1_DIAG builds of the same code; the engine profile hd14's (mg19r), the module's mg20r, no retrain.

*1. Where main waits now (gp2c's code; timeline 3 runs street, 2 plaza).* Main's job waits **2.84 ms a frame on the quick
street** (main runs jobs in 0.87 of it): the 204 drain at the frame end 0.75, 213 tokens 0.67 (26.8 waits of 25 us: each
the length of the 213 job that started as main began to wait), a 204 token mid-frame 0.52, 216 0.12, job 200's long job
0.11, 218 0.11, 208 / 212 / 210 ~0.3. Plaza 3.58 (drain 0.92, 213 0.83, 204 token 0.51, 216 0.27). Main's frame 17.6-17.8
ms: own code ~12.3, waits 2.8, jobs outside them 0.74, usleep polls ~1.0 (the frame-end RSX poll is down to 0.22-0.28 with
the third frame in flight). The render burst: 204 11.2 ms of pool a frame (515 jobs); the frame-end drain (main's last
kick -> the last render job) 1.05 ms with the pool 76 % busy and ~185 204 jobs in it; a pool thread goes from one job to
the next queued one in 0.55 us (the pick is not a cost).

*Per job (perf placed in the timeline's job runs; new: the ftrace header's clock zero + `perf record -k CLOCK_MONOTONIC`,
work/bench/jw1/tlattr.py).* 204 21.3 us = native 10.6 + lifted 3.6 (its 4.7 % declined jobs, ~76 us each: ~1.8 ms of pool a
frame) + DMA path 3.2 + the runner 2.1 + indirect branches 0.75; 213 27.9 us = lifted 19.0 + DMA path 6.4 (spu_wrch_cmd_fast
5.0) + the runner 2.3 + indirect branches 1.1. About 61 % of the runner's wws_native_run was four page-mask helpers walking
the local store's 256 pages a page or a byte at a time.

*2. Kept: `PS3_WWS_PGMASK_LEAN` (engine, on; SPU_DMA_PATH.md section 11).* The page masks a word at a time. Exact: unit test
against the byte loops 394,800 + 6 M cases 0 differ; live `PS3_NATIVE_JOBS_VERIFY=1` 294,179 jobs staged by both 0 differ.
Same build, the switch 0 vs 1 (timeline, 3 + 3 rounds): **-1.1 to -1.5 us of every lifted job** (204 -1.27 / -1.11, 213
-1.38 / -0.91, 212 -1.5 / -0.9, 218 -1.8 / -2.5: ~1 ms of pool a frame), main's waits -0.22 / -0.16 ms a frame.

*3. Built, measured, taken out: a prefetch in job 204's native item loop (`PS3_J204_PREFETCH`; section 5).* Exact (replays,
live check 685,056 jobs 0 differ), but an A/B inside one run gave no gain (29.15 / 29.16 kcycles a call) and it cost run()
its PGO profile.

*4. Job 213: no further exact piece of size.* Its GET helper and tag update are 0.46 us of 27.9; the rest of its DMA time is
the source data's first touch (pointer chasing); its lifted code (19 us) runs at the pool's IPC ~1.5 with most stalls in
instruction fetch (cq1). The 32 indirect branches left (~1.1 us): 32.7 a job by a census (CP1_DIAG, PS3_CP1_IBSTAT): 14.0 at 0x6848 (a
`bie` window right after a DMA command whose const-bi guard fails at run time: an event pending under the job's event mask
or a hint-table byte, to be explained), 11 into the policy module's region (the job API's natives, reached through the
drain), 3 at 0x2EB0, ~4 one-offs.

*5. Kept: job 216 without group entries (`SPU_LIFT_GROUP_ENTRY_SKIP`, lift; SPU_GROUP_ENTRY.md section 5).* Its lift is the
no-entry lift byte for byte; replays 400 / 400. A job of 216 measured 564.6 -> 563.8 us (3 / 9 runs) and 568.0 -> 557.2
(3 + 3, SE 7): within the noise, with all its 307 lifted functions now without a PGO profile; cp1's 18 us should come back
with the retrain.

*6. The candidate jw1z* (work/port/jw1z = gp2c + 2 + 5; engine 222a7b8a..., module 1f8c4d7b...; mg19r / mg20r; functions
without profile until the retrain: wws_native_run, job 216's lifted functions; cold: vk_pw_module, vk_eng_variant_build,
rsx_vulkan_backend_init, rsx_hlsl_to_spirv, main). On the timeline (3 rounds, against gp2c's code): main's job waits **2.73
-> 2.55 ms a frame (SE 0.11)**, the drain 0.76 -> 0.63; 204 -1.29 us a job (SE 0.20), 213 -1.08, 218 -3.9; main's frame
17.84 -> 17.48 ms, its CPU 16.16 -> 15.79; render burst CPU 19.1 -> 18.3, anim 26.1 -> 25.2 ms a frame.
The sitting (quick street, the Deck preset 800p, GPU auto, 6 rounds, three arms rotated): gp2c 57.15 fps (SE 0.53), jw1z
57.69 (SE 0.54), se3h (= hd14) 56.66 (SE 0.24); **jw1z vs gp2c +0.98 % (SE 1.29)**, main -0.20 ms (SE 0.25), p99 34.2 -> 32.8
ms, frames > 33 ms 5.3 -> 4.2 a run; **jw1z vs se3h +1.81 % (SE 0.92)**, main -0.28 (0.17), pool -1.07 (0.39). GFX 741 / 755
/ 746 MHz, cores 3,091 / 3,078 / 3,078 MHz, socket 14.94 / 14.93 / 14.96 W (CPU 9.37 / 9.32 / 9.44, GFX 2.26 / 2.28 /
2.22). Within the noise for fps.
The plaza (3 rounds alternating, every run in the route's high-draw state, 7,972-8,228 draws): gp2c 63.65 (SE 0.21), jw1z
63.64 (SE 0.23), -0.02 % (SE 0.47); main -0.06 ms, p99 18.8 / 19.1 ms.
The sound: px2 at 2.0x, the player's settings copy, GPU auto, 2 runs each: 0 / 0 silent ms a minute on both, pads 0,
xruns 0, the delay 86.6 / 83.6 ms; the labelled 10 W stand-in (manual 1600 MHz, one run each, both in the reverb's full
mode): gp2c 3,913 / jw1z 640 ms of silence a minute (the stand-in's run-to-run spread is large): no regression.

*What is next, ranked (sizes measured, gains estimated):* main's job waits are ~2.55 ms a frame on the street (the 204 drain
~0.63, 213 tokens ~0.66, a 204 token ~0.46); every job a frame costs main through the bursts, not one to one.
1. **Job 204's declines** (4.7 % of its calls run the lifted job after the native gives up: ~76 us each, ~1.8 ms of pool a
   frame, 16 % of 204's CPU): STALE (the stale local-store material the lifted code reads: the bytes are in the context's
   local store when the native runs) ~38 % of them, type 4 (a ~6,000-instruction handler) ~30 %, FPUPLOAD ~25 %, OP11B
   ~17 %, SIDE ~13 %, CONST ~8 % (a job can have several). Exact natives need the replays per kind; the stale-LS reads first.
   Up to ~0.1 ms of the drain.
2. **The install's retrain** (mg21): wws_native_run (the hottest runner function) and job 216's 307 lifted functions compile
   without a profile now; cp1's ~18 us a 216 job should come back.
3. **Job 213's indirect branches** (~1.1 us a job, 120 jobs a frame: ~0.13 ms of pool, a few hundredths of main): 0x6848's failing guard first (14 a job, ~0.4 us); the job
   API's 9-11 calls a job through the drain (204 and 213 alike) could be direct calls.
4. **Job 213's lifted code** (19 us a job): instruction-fetch bound (the pool's IPC ~1.5, cq1); code size and layout, not
   one hot spot.
5. **The runner's remaining staging** (~0.7 us a job after this round: byte-wise big-endian loads / stores, the memsets of
   the slot tables): small.

**Job 204's declines and 213's branches (agent jw2, 2026-12-01; branch `edge-gpu` 0d78f70 + docs, not pushed, nothing
installed; NOTES.md "2026-12-01 Job 204's declines and 213's branches (agent jw2)", docs/SPU_GROUP_ENTRY.md section 6).**
Every run GPU auto, PS3RECOMP_DECK_PRESET=0, the Deck preset ini, a 1280x800 window (1280x718), HUD on, the async present;
the engine profile hd14's (mg19r), the module's mg20r, no retrain. Candidate work/port/jw2z = jw1z + the two pieces.

*1. `PS3_J204_STALE` (module, on).* Job 204's main fetches each material into one of three LS buffers (r7+0xE80, 0x300 bytes
each, the lowest one its last fetch and its last processed material do not hold), always matsz bytes at the buffer's start;
its reads past the material read the buffer's older bytes. The native now follows that rotation, leaves the buffers as the
lifted job leaves them, and builds a job it declined only for such a read again, reading through views of the buffers.
Live: every STALE decline was 0x15E78's constants read past matsz but inside the buffer; all of them are now accepted
(204's declines 4.46 -> 3.05 % of its calls, same build and sitting). **Every build so far (=0, hd14 included) left those
0x900 LS bytes unlike the lifted path** in 20-27 % of 204's jobs (J204_MATCHECK: 99 / 500, 133 / 500, 2,070 / 8,000 replayed
jobs); what reads them is a later 204 job that reads past its material (~1.6 % of the calls), which put those words into
vertex / fragment program constants of its draws; any visible effect would need a shader that reads such a slot (not
measured). =1 fixes it. Exact: FULLPUT replays (now comparing the buffers) 499 + 1 known racy / 500 twice and 8,000 / 8,000
(9 / 10 / 178 STALE jobs in them); live check 697,344 jobs 0 differ (8,656 STALE jobs rebuilt). Only j204_main loses its PGO
profile. Timeline (same build, switch 1 vs 0): -0.42 us a 204 job (SE 0.15), 204's CPU -0.21 ms a frame, the drain -0.03 ms.

*2. `PS3_SPU_HINT_WIDE` (engine, on): 213's 0x6848.* The const-bi guard of 213's `bie` window 0x6848 failed every time
because its stack-reset hint slot ((pc >> 2) & 1023 = 0x212) is also that of the SPURS kernel's stack-reset entry 0x848: the
drain ran the full check and dispatched. The hint table now has 4096 slots (=0: the old 1024-slot hits). Exact by
construction (a hint only sends a PC to the full check; the new hits are a subset of the old); the lifted code does not
change, so no profile is lost. Indirect branches a 213 job 32.7 -> 18.5; **-1.6 us a 213 job** (SE 0.5), 213's CPU -0.16 ms
a frame, main's 213-token waits -0.06 ms.

*3. Combined.* Main's job waits a frame (timeline, 3 rounds): 2.78 -> 2.48 ms (by round -0.30, SE 0.07; without job 200's
one long job, which lands in single runs: 2.55 -> 2.38, -0.17, SE 0.09). The sitting (6 rounds, quick street): **jw2z
57.94 fps vs jw1z 57.16: +1.36 % (SE 0.40), every round up**; vs se3h (= hd14) +0.97 % (SE 0.71); main -0.18 ms (SE 0.07),
pool -0.60 ms; p99 33.1 / 32.6 / 35.9 ms, frames > 33 ms 4.67 / 4.83 / 4.83 a run (jw2z / jw1z / se3h); GFX 763 / 746 / 759 MHz,
socket 14.95 / 14.96 / 14.94 W. The plaza: +0.03 % (SE 0.46) over the rounds where both runs reached the route's high-draw
end state (one low-draw run of each build left out, raw numbers in NOTES). The sound at px2 2.0x under auto: silent ms a
minute jw1z 0 / 0 / 0 / 0, jw2z 0 / 40.5 / 0 / 0 (one run with 7 runs of <= 16 ms; a jw2z =0 run of a second sitting had
12.2), xruns 0; the px2 scene's draw count moves with timing for every arm (the lifted 204 and =0 drew as much as jw2z's
heavy runs). The labelled 10 W stand-in, one run each, not like for like (the reverb's mode differed): jw1z 907 / jw2z 36 ms
of silence a minute.

*4. Route drift (checked, not caused by the pieces).* The frame-stepped quick street does not end at the same spot across
sittings for any build: jw1z twice in one sitting -> one spot, jw1z an hour earlier -> another; jw2z's =0 / =1 / =3 -> one
spot, =2 another. The 204 job mix follows the spot, so census and kcycle comparisons are made inside one sitting.

*Not done:* the job API's calls (14 a 213 job, 9 a 204 job) as direct calls; 204's other decline reasons (below).

*What is next, ranked (sizes measured, gains estimated):* main's job waits ~2.4-2.5 ms a frame on the street (the 204 drain
~0.59, 213 tokens ~0.61, a 204 token ~0.44).
1. **The install's retrain** (mg21): j204_main (this round), wws_native_run and job 216's lifted functions have no profile.
2. **The job API's calls as direct calls** (14 a 213 job, 9 a 204 job, each through spu_indirect_branch and spu_drain_call):
   0x6848's 14 drain dispatches were worth 1.6 us a 213 job; at half that rate ~0.35 ms of pool a frame. Exact options: a
   fast path for the six API PCs at the resolver's top keeping its checks (engine only), or a lift change after the retrain.
3. **Job 204's remaining declines** (3.05 % of its calls, ~1 ms of pool a frame; ~0.33 ms per 1 % of the calls): FPUPLOAD
   1.5 % (0x62F0, ~340 instructions, the module's LCG state and a GET), type 4 1.3 % (~6,000 instructions), OP11B 1.0 %
   (0x15310, ~380 instructions), SIDE 0.7 %, CONST 0.4 % (overlapping).
4. **Job 213's lifted code** (19 us a job, instruction-fetch bound) and **the runner's** ~0.7 us a job: as jw1 left them.

**The job API's calls and 204's fragment program (agent jw3, 2026-12-01; branch `edge-gpu` 84d66af + docs, not pushed,
nothing installed; NOTES.md "2026-12-01 The job API calls and 204's FPUPLOAD / OP11B declines (agent jw3)",
docs/SPU_GROUP_ENTRY.md section 7, docs/SPU_DMA_PATH.md section 12).** Every run GPU auto, PS3RECOMP_DECK_PRESET=0, the Deck
preset ini, a 1280x800 window (1280x718), HUD on, the async present; the engine profile hd14's (mg19r), the module's mg20r, no
retrain. Candidate work/port/jw3z = jw2z + the three pieces.

*1. `PS3_SPU_API_DIRECT` (engine + lift, on).* A job's calls of the job-manager API (GetBufferInfo / AllocTag / FreeTag /
LoadNextJob through the table at its context; 14 a 213 job, 10 a 204 job) went through spu_indirect_branch, whose inline
cache keys them on the resident overlay (every job of another module misses it and walks the registry). A job module's `bisl`
now calls the engine's spu_bisl_ib (the lift only renames the callee: the lifted code keeps its profile), which serves the five
API addresses from a per-context memo of the resolver's own answer, keyed by a registry / toggle epoch, a new slot_gen, the
image and the overlay, with the resolver's run-time checks repeated each call. Exact: live =2 (the resolver runs every call
and its cache entry is compared with the memo) 16,776,945 calls, 0 differ; replays of 204 / 213 / 216 / 218 / 220 with =1 / 0
/ 2. Indirect branches a job: 213 18.6 -> 4.5, 204 21.6 -> 11.9, 220 42 -> 28, 218 70.8 -> 67.8.

*2. `PS3_J204_FPU` + `PS3_J204_OP11B` (module, on).* Job 204's native now does main's fragment program: op 11's second slot
patches the program's own constants (0x15310), and 0x62F0 uploads the patched program to the allocator's ring (the 0x19138
atomic), binds it (SET_SHADER_PROGRAM) and caches it by key -- the dry build assumes the allocations come, the committing build
takes them in the job's order. In every recording the FPUPLOAD jobs also had OP11B or SIDE + CONST, so the two pieces pay only
together. Exact: FULLPUT replays (103 such jobs compared, 469 uploads; the patched program in the LS compared), BREAK=4 fails
exactly those; live =2 704,512 jobs 0 differ (the check now covers jobs with uploads: addresses as wildcards, the patched
code compared), >= 6,656 of them with patches / uploads. 204's declines ~2.8 -> ~2.0 % of its calls (same sitting); a job's
33rd upload still declines (0.014 %; the module's PRNG picks the cache slot).

*3. `PS3_SPU_PUT_DESC16` (engine + module, on).* Every PUT into RSX memory (204's command blocks among them) copied top-down
in aligned 16-byte stores instead of doublewords: the same bytes, the FIFO walker's guarantee kept (single-copy atomic aligned
16-byte stores; the copy-order test 0 half-written of 400,000), ~0.2 us less a cold 4 KB block.

*4. Combined.* The job timeline (3 rounds; the same build with all three switches 0 vs 1): -0.73 us a 204 job (SE 0.27),
-0.93 a 213 job (SE 0.65), the render burst's 204 CPU -0.38 ms a frame (SE 0.14), the frame-end drain -0.10 ms (SE 0.02, 17
fewer 204 jobs in it); main's job waits 2.62 -> 2.52 ms a frame (-0.10, SE 0.11; -0.12 without job 200's one-off): within
the noise. By piece not resolved with 3 rounds (each 0.1-0.5 us a job). The sitting (6 rounds, quick street): **jw3z 58.36
fps vs jw2z 57.79: +0.99 % (SE 0.78)**, main -0.18 ms (SE 0.12), pool -0.30 ms, p99 33.9 -> 31.9 ms, frames > 33 ms 4.83 ->
4.33 a run; **vs se3h (= hd14) +1.40 % (SE 0.90)**, main -0.31 (SE 0.13), pool -1.27 (SE 0.44); GFX 770 / 766 / 765 MHz,
socket 14.94 / 14.91 / 14.91 W (jw2z / jw3z / se3h). The plaza: rounds 1-3 had no pair in the route's high-draw end state
(both builds drifted elsewhere in some runs: raw numbers in NOTES); three more rounds, every run in it: **-0.53 % (SE 0.49)**,
main +0.06 ms (SE 0.11), the GFX clock 13 MHz lower in each round under auto. The sound at px2 2.0x under auto: silent ms a
minute 0 / 0 / 0 / 0, xruns 0 (the sound path's code is jw2z's byte for byte). The labelled 10 W stand-in, two runs each: jw2z
48.6 / 2,130.6, jw3z 3,601.0 / 230.9 ms of silence a minute (each build one bad and one good run; full-mode pad ms a 10 s window
285 / 243): no regression.

*PGO this round (no retrain):* module j204_main, put_ls and the natives' spu_put_copy, engine spu_put_copy lose their profile;
run(), f_7C18, every lifted job module and spu_indirect_branch keep theirs (the 204 code kept out of run()'s pre-inlined
callees; the lift only renames the `bisl` callee).

*What is next, ranked (sizes measured, gains estimated):* main's job waits ~2.5 ms a frame on the street (the 204 drain
~0.6, 213 tokens ~0.7, a 204 token ~0.5).
1. **The install's retrain** (mg21) on this tree.
2. **Job 204's type 4** (~1.2-1.3 % of its calls, the largest remaining decline; 0xC368, ~3,650 instructions + 18 callees, and
   it calls 0x62F0 too, now modelled): ~0.4 ms of pool a frame.
3. **204's SIDE / CONST** (~0.2 % SIDE alone, ~0.3 % SIDE + CONST + the program flag): 0xA4A8 (~425 instructions, with 0x69B0's
   sub-draw lists and 0xB090) and the material constants of types 5..11. Modelling them would also put type 1's 0x62F0 path
   (in place, never run accepted so far) in play: check it then.
4. **The remaining indirect branches**: 204 11.9 a job (its crt0, 0x13E90, 0x13220 / 0x13238, 0x136A8 / 0x13690), 213 4.5, 218
   67.8, 220 28.
5. **213's lifted code** (~19 us a job) and its ~5 us of GETs; the runner's ~0.7 us a job; 204's run() load stalls.

**The v0.6.4 merge (agent mg64, 2026-12-09; branch `deck-v064`, not pushed, nothing installed; NOTES.md "The v0.6.4
merge (agent mg64)", work/bench/mg64)**

- **What:** one branch with edge-gpu (hd15, 7f26fdd) on top of upstream main bae14f4 (v0.6.4 + refreshes). deck-perf
  (PR #119) is recorded as merged first (1ae21a8: upstream folded it in by hand), then edge-gpu's commits (69f9b0b; 25
  files in conflict, 88 hunks), then the fix-ups a6f4aed, 715e36d, 9d927eb, 793f515, f8ad47f (reverted by 54671b3),
  54671b3, 279f381. Decisions file by file: work/bench/mg64/merge-notes.txt.
- **Silent breakages the merge would have shipped** (found by the checks, all fixed):
  1. the RSX split came back on for the Deck (v0.6.4's #165): off on a Steam Deck again;
  2. PS3_AUDIO_PRIO's RealtimeKit calls sat under an SDL2 macro v0.6.4 renamed (compiled to nothing): SDL3's calls;
  3. v0.6.4's Linux build left our job 204 out for its own (lists) one, which is not exact (4.6-5.6 % of jobs' command
     blocks differ from the lifted job, in v0.6.4 itself too): both are built, PS3_J204_IMPL picks (the Deck: ours);
  4. v0.6.4's GPU-skinning stand-in and our GPU Edge both took Edge's segments: exclusive (GPU Edge wins when on);
  5. a positional struct initializer (gp2's w32 landed in v0.6.4's new vi_dyn): RADV crashed with PS3_PC_RENDER=0;
  6. GPU Edge draws through v0.6.4's raw draws / texture short tail, and **its mid-frame submits drew Edge vertices
     before Edge's per-frame compute pass made them (characters missing)**: GPU Edge draws stay off those paths, and
     mid-frame submits are off while GPU Edge is on;
  7. v0.6.4 reads PS3RECOMP_EDGE_GPU as "no CPU culling" in its Edge native: that fallback cut.
- **Steam Deck exceptions** (ps3_host_is_steam_deck / natives/spu/deck_host.h: DMI Valve Jupiter / Galileo,
  PS3RECOMP_DECK=0|1): RSX split off; far work off unless PS3_FAR_WORK=1; Detail distance left to the game unless the
  player picks one; job 204 = ours; J216L_9DF8_EXACT=1 and PS3_NATIVE_J217_VEC=0 (v0.6.4's inexact defaults changed
  395/400 and 260/300 replayed jobs; the exact forms are still faster than the lifted code: 216 311 vs 364 us, 217 39 vs
  47 us a job, replay).
- **Sound on SDL3:** v0.6.4's SDL3 stream; PS3_AUDIO_FRAMES sets SDL3's device sample frames (256 = before); the
  priorities on SDL3's calls; the Sound buffer row, the writer's chain priority, hold / pad / stretch unchanged (the
  mixer's own code). hd15 already ran SDL3 underneath (SteamOS sdl2-compat 2.32.70). Not ported: bx1's "Steam Deck"
  preset pill (v0.6.4 replaced the pills by its Quality preset row; the Deck preset still applies at start).
- **Checks (exe dir work/port/mg64a, mg21r profiles as a stand-in):** live PS3_NATIVE_JOBS_VERIFY 260,663 jobs,
  PS3RECOMP_NATIVE_J204=2 338,944 jobs, PS3_SPU_API_DIRECT=2 12.2 M calls, PS3RECOMP_EDGE_GPU=2 13,645 segments: 0 differ;
  replays = hd15c's (valP2) + v0.6.4's 216 / 213 / 217 natives exact with the Deck defaults; PS3_SPU_NATIVE_CHECK 4.7 M
  calls 0 differ; same-frame pictures (PS3RECOMP_SHOT_SEQ): the same scene as hd15c (25.7 dB vs 29-41 dB hd15c run to run;
  the difference is where Cole and the walkers stand: the simulation differs, cause not isolated); sound: routing to the
  null sink verified in every run, px2 2.0x auto 0 ms of silence in both builds, the 10 W stand-in 161 ms/min (SE 84) vs
  hd15c's 580 (SE 216), the Sound buffer row Off / Small / Large at start and live.
- **Speed (Deck preset 800p, GPU auto; stale profile, not the verdict):** quick street mg64a vs hd15c -0.52 % (SE 0.87, 4
  rounds), plaza -3.40 % (SE 0.62, 3 rounds; RSX +0.78 ms). In-build A/Bs (3 rounds): PC renderer off -0.41 % (SE 0.36),
  v0.6.4's 204 with lists -0.91 % (SE 0.45), v0.6.4's 216 natives off -0.16 % (SE 0.24), RSX split on -7.45 % (SE 0.16),
  GPU Edge off (CPU Edge) -12.5 %, mid-frame submits with GPU Edge off ~0 (estimate) -> nothing given up by keeping them
  off while GPU Edge is on.
- **Next (the retrain round):** a fresh PGO training of both halves on deck-v064 (4,923 module and 96+ engine functions
  have no counts now), then the plaza again; if the gap stays, a no-PGO pair and a leave-one-out of v0.6.4's RSX-side
  defaults; then hd16. For the upstream PR: the Steam Deck exceptions above, the exactness findings (204 lists, 0x9DF8,
  217 plain C, GPUSKIN=4 = float skinning), the struct-initializer and mid-frame-submit interactions.

**The switches after the merge (deck-v064, agent mg64; the full list: work/bench/mg64/switches.tsv)**

| switch | default on a Steam Deck | default elsewhere | owner | where / note |
|---|---|---|---|---|
| PS3RECOMP_RSX_SPLIT / PS3_RSX_SPLIT | off | on (Linux and Windows, #165) | upstream (Deck: ours) | rsx_tc.c, ps3_host_is_steam_deck |
| PS3_FAR_WORK | off (=1 turns it on) | on with a "small CPU" | upstream (Deck: ours) | inf2_farwork.c cfg |
| PS3RECOMP_DETAIL_DISTANCE (automatic Low) | the game's (100 %) unless the player picks one | Low on integrated graphics | upstream (Deck: ours) | vk_overlay_lowend.inc [lod] |
| PS3_J204_IMPL | deck (job204_native.c, exact) | lists (job204_native_win.c) | both: ours (deck) / upstream (lists) | natives/spu/j204_impl.h; PORT_J204_DECK=1/0 builds one |
| J216L_9DF8_EXACT | 1 (exact) | 0 ("equivalent", a last bit apart) | upstream (Deck: ours) | job216_lift_native.c |
| PS3_NATIVE_J216L (216 / 213 natives) | 1 | 1 | upstream | 0x103B8 / 0x10C88 off unless =1 (slower) |
| PS3_NATIVE_J217_VEC | 0 (the exact natives) | 1 (plain C, inexact) | upstream (Deck: ours) | job217_lift_native.c |
| PS3_NATIVE_J217 | 1 | 1 | upstream | |
| PS3RECOMP_EDGE_GPU | 1 (play.sh) | 0 (engine) | ours | with it on: mid-frame submits off, GPUSKIN stand-in off |
| PS3RECOMP_VK_MIDSUBMIT | off (while PS3RECOMP_EDGE_GPU is on) | 256 draws (threaded recorder) | upstream (Deck: ours) | rsx_vulkan_backend.c vk_ms_split; a value set by hand wins |
| PS3_PC_GPUSKIN | 4 (0 while PS3RECOMP_EDGE_GPU is on) | 4 with the lists | upstream | edge223_lists_native.c edge_gskin_default |
| PS3_PC_EDGE_NOCULL | 0 (no fallback to PS3RECOMP_EDGE_GPU) | 0 | upstream | edge223_native.c; edge-gpu's old name PS3RECOMP_EDGE_GPU_CULL kept |
| PS3_PC_RENDER | 44 | 44 | upstream | lists + executor + GPU vertex conversion |
| PS3_PC_EDGE_LISTS | 1 | 1 | upstream | |
| PS3RECOMP_ENG_PREDICT2 | 1 (v0.6.4's per-way prediction) | 1 | upstream (edge-gpu's R3 under this name dropped) | |
| PS3RECOMP_VK_ARENA_FLOOR_MB / PS3_PC_ARENA_SPOON | larger of both: 64 / 16 / 64 MB | larger of both | both | vk_arena_floor_m |
| PS3RECOMP_VK_ARENA_PREGROW | 1 | 1 | ours | |
| PS3RECOMP_VK_PS_WAVE32 | 1 (f384f111ad5956ba) | 1 | ours | shares FSR's subgroup-size-control extension when on |
| PS3RECOMP_VK_FRAMES | 3 | 3 | ours | |
| PS3_RSX_FBF1X_RADV | 1 | 1 (RADV only) | ours | |
| PS3RECOMP_VK_SCALAR_LAYOUT | on (AMD) | on on AMD | upstream | |
| PS3_AUDIO_FRAMES | 256 (= SDL3 device sample frames) | 256 | ours (upstream fixed 256) | cellAudio.c hint |
| PS3_AUDIO_PRIO | 2 from play.sh (engine 1) | engine 1 | ours | SDL3 SDL_SetLinuxThreadPriority[AndPolicy] |
| PS3_AUDIO_CHAIN_PRIO / _NICE | 1 / -10 | 1 / -10 | ours | |
| PS3_AUDIO_HOLD (Sound buffer row) | 4 (Small) | 4 | ours | Linux mixer; row off on Windows |
| PS3_AUDIO_HOLD_PAD | 1 | 1 | ours | |
| PS3_AUDIO_HOLD_STRETCH | 0 | 0 | ours | |
| PS3_NATIVE_REVERB / BIQUAD / DEQUANT / TWIDDLE / RADIX2 / BITREV / POST / PCM / SCATTER | 1 | 1 | ours | |
| PS3RECOMP_NATIVE_J220 | 1 | 1 | ours (v0.6.4: 0; its J220_FAST not carried) | |
| PS3RECOMP_NATIVE_J204 | 1 | 1 | ours / upstream | |
| PS3_SPU_OVL_LEAN | 1 | 1 | ours | now honours v0.6.4's per-image lift rule |
| PS3_NATIVE_JOBS_PRIO / PS3RECOMP_ENG_R8 / VK_THREADED | 1 / 3 / 1 (play.sh Deck block) | engine defaults | both | |
| PS3_GCLOCK_CARRY / PS3_INPUT_PACE / PS3_CAP_SMOOTH / PS3_LIGHTS_NEAR48 | 1 / 2 / on / 1 | same | upstream | v0.6.4's defaults |
| PS3RECOMP_DECK_PRESET | 1 (applied at start; (ui1) the menu choice is back as the Quality preset row's Steam Deck / Steam Deck Quality) | n/a | ours | |
| PS3RECOMP_UPSCALE_BASE | internal (ui1) | (window: upstream's way) | ours | Upscaler quality = a share of the Internal resolution; window = before |
| PS3RECOMP_UP_WIDE_SPLIT | 1 (ui1) | (0: no split with a wide picture) | ours | the upscalers at 16:10 / wide; 0 = before |
| PS3_DISCORD | off unless set to 1 (ui1) | on unless 0 | ours | the Interface page's "Show on Discord" saves 1 / 0 |
| PS3_PC_PREP_AHEAD / PS3RECOMP_VK_TEXPOOL_MB / PS3RECOMP_VK_TEXSUB_SPARE | 1 / 256 / on | same | upstream (#171, merged by ui1) | |
| PS3_GCM_FLIP_HOLD_MS | 24 (hx1) | 24 | ours | a FIFO flip's present waits for the next frame's words, at most that long; 0 = before (present when the drain reaches the flip) |
| PS3_SPU_NATIVE_ORDER | 1 (j211) | 1 | ours | an image's own SPU native before an any-image one at the same address (job 211's 0x45F8 vs the audio output loop); 0 = before (registration order) |
| PS3RECOMP_FSR_DEPTH_FIX | 1 (fx1, branch fsr-v064) | 1 | ours | the temporal FSRs' shared camera / depth inputs: 0.01 m a unit, the vectors' y flip, the wall-clock frame time; 0 = before |
| PS3RECOMP_FSR_PROBE / PS3RECOMP_FSR_METERS | unset (fx1, checks) | unset | ours | dump FSR's inputs of a few frames / override the metres a unit |
| PS3RECOMP_UPSCALER = fsr22 / fsr31 / fsr4 | new values (fx2, branch fsr-v064) | fsr3 (Steam Deck Quality) | ours | F2 > Quality > Upscaler by name: FSR 2.2 / AMD FSR 3.1 / AMD's newest (FSR 4 where AMD's Windows DLL offers it); fsr3 and Auto keep their meaning (Linux FSR 2.2, Windows AMD's newest) |
| PS3RECOMP_FFX / PS3RECOMP_FFX_LINUX | unset (fx2: FSR 3.1 used when libffx_fsr3_vk.so is beside the exe) | unset | ours | =0: no FSR 3.1 library, no device features for it (the device as before fx2); PS3RECOMP_FFX_LINUX=1 (fsr1's) also makes fsr3 / Auto run FSR 3.1 |
| PS3RECOMP_FFX_FP16 | unset (fx2, a comparison switch, read by the library) | unset | ours | =0: FSR 3.1's FP32 passes instead of AMD's FP16 choice |
| PS3RECOMP_FFX_LINUX_BUILD (CMake) / PS3RECOMP_DXC | ON / newest deps/dxc-*/bin/dxc (fx2) | ON | ours | the engine's build makes libffx_fsr3_vk.so beside the game (optional); OFF = not made |
| PS3RECOMP_FRAMEGEN | 0 (fx3, branch fsr-v064) | 0 | ours | F2 > Quality > Frame generation: 1 = AMD FSR 3 frame generation on (live); any upscaler or none |
| PS3RECOMP_FG_LIB | unset (fx3: frame generation loadable when libffx_fg_vk.so is beside the exe) | unset | ours | =0: the library never loaded (no queue lock, no extra swapchain images: the device and present as fx2a) |
| PS3RECOMP_FG_PACE / _TRACE / _SEQ / _DEBUG_VIEW / _DEBUG_TEAR / _PASSPROF | unset (fx3, checks) | unset | ours | 0: both presents at once / a file of each present's time / PS3RECOMP_SHOT_SEQ of the generated (gen), shown (real) or both / AMD's debug drawing / per-pass GPU times |
| PS3RECOMP_FG_TEST_FS / _TEST_UP | unset (fx3, tests) | unset | ours | every N s a fullscreen flip / an upscaler change through the menu's appliers |
| PS3RECOMP_FFX_MEMFIX | 1 (fx3, read by both FFX libraries) | 1 | ours | AMD's backend never allocates RADV's DEVICE_COHERENT / UNCACHED memory type; 0 = AMD's pick (FSR 3.1 pass 7.3 ms instead of 3.6, frame generation 20-26 ms instead of ~4.5) |
| PS3RECOMP_FFX_HISTFIX | 1 (fs3, branch fsr-v064, read by the Linux FSR 3.1 library) | 1 | ours | FSR 3.1's history where the motion vector is exactly 0: the texel itself (at rest the picture stays as sharp as FSR 2.2's); 0 = AMD's 4x4 Lanczos resampling there, which blurred the picture a little more every still frame (the accumulate pass is built both ways) |
| PS3RECOMP_FFX_CFG / _MVSCALE | unset (fs3, test switches) | unset | ours | AMD's upscaler tuning keys `<key>=<value>,...` (0 velocity, 1 reactiveness, 2 shading change, 3 accumulation a frame, 4 least disocclusion accumulation) / the motion vectors' scale for FSR 3.1 |
| PS3_LIVEAB switch PS3RECOMP_FRAMEGEN | (fx3) | | ours | the in-run A/B can flip frame generation |
| PS3RECOMP_FG_RESETFIX | 1 (fg2, branch fsr-v064) | 1 | ours | frame generation's own once-only reset (a camera cut, a resolution / upscaler change); 0 = the temporal upscaler's flag, never cleared without one: every generated frame a copy of the real one |
| PS3RECOMP_FG_HUDLESS | 1 (fg2) | 1 | ours | the game's HUD kept out of interpolation: the picture before the HUD, through the same post chain, is AMD's HUD-less input; 0 = the HUD interpolated with the scene (a ghosted minimap) |
| PS3RECOMP_FG_FIFO | 1 (fg2) | 1 | ours | frame generation on: the swapchain FIFO (each shown frame its own refresh) with 4 more images; 0 = the V-Sync row's mode and 2 more |
| PS3RECOMP_FG_PACE2 | 1 (fg2) | 1 | ours | the pacing: this frame's own interval, the display's refresh as the least spacing, a bounded slack; 0 = fx3's (an average interval, a 1 ms a frame pull) |
| PS3RECOMP_FG_HOLD | 1 (fg2) | 1 | ours | frame generation on: the frame cap at least two refreshes + 0.5 % (44.7 a second at 89.9 Hz); a lower cap stays; 0 = none |
| PS3RECOMP_FG_FIF2 | 1 (fg2) | 1 | ours | frame generation on with 3 frame slots: the frame before done before the next is recorded (as PS3RECOMP_VK_FRAMES=2) |
| PS3RECOMP_FG_REFRESH / _SCX | unset (fg2) | unset | ours | the display's refresh in Hz (else VK_GOOGLE_display_timing under gamescope, else SDL) / the swapchain images frame generation adds |
| PS3RECOMP_FG_PLOG / _PWAIT / _CAP | unset (fg2, diagnostics) | unset | ours | a line per present (+ present wait, VK_GOOGLE_display_timing's actual times) / the presented images themselves (tools in work/bench/fg2/tools) |

**hd16 candidate (agent cz4, 2026-12-09; branch `deck-v064` 7e5fd10's code + docs, not pushed, nothing installed; NOTES.md
"The hd16 install candidate (agent cz4)")**
- **What:** the v0.6.4 merge (mg64) on a fresh PGO retrain, no new code. Exe dir **work/port/hd16c** (build dirs build-hd16c /
  build-hd16c-eng): Infamous2Recomp b74954c8...7c97, libInfamous2Game.so 519c4967...dddd, and next to them **libSDL3.so.0**
  4a6d7eba...3630 (SDL 3.4.22 with PipeWire; the engine's RUNPATH is $ORIGIN first, then the dev tree's deps).
- **The retrain mg22** (work/pgo-edge16; cz3's recipe and scripts with paths redone: spin, spot 1, video A, video B, the plaza,
  the street; no network and its own sandbox for a v0.6.4 build): mg22r = training x5 + the player's deck.profdata x2 on both
  halves. Module: every compiled function matched its profile; engine: only `main` (as every install). Counted: v0.6.4's exact
  216 natives (0x9DF8 3.3e8 entries), the exact 217 inline-lift natives, the Deck's job 204 (job204_native.c), the PC
  renderer (30 of 49 functions), SDL3 audio (43 of 67), GPU Edge (14 of 14); v0.6.4's plain-C 217 versions none (off on a Deck).
- **The engine-profile decision:** the plaza, 6 rounds, mg22r vs a merge weighted x3 toward the street / plaza runs (mg22w) vs
  hd15c. The plaza comes in two scene variants (~6,500 vs ~8,100 draws, ~15 % apart): pairs only within a round and a variant.
  mg22r vs hd15c +3.26 % (SE 0.81, n 4), RSX -0.34 ms a frame (SE 0.05), main -0.45 (0.17): mg64a's +0.78 ms RSX on hd15's
  stale profile is gone. mg22w vs mg22r +2.33 % (SE 1.41): noise -> mg22r (the recipe of every install).
- **Speed (Deck preset 800p + detail normal, GPU auto, window, async present):**

  | | quick street, 8 rounds | plaza, 6 rounds (like for like, n 5) | 1080p 16:10 copy, 3 rounds |
  |---|---|---|---|
  | fps hd16c vs hd15c | 59.43 vs 58.52, **+1.55 %** (SE 0.50) | 65.61 vs 64.63, **+1.49 %** (SE 0.65) | 49.10 vs 48.89, +0.43 % (SE 0.22) |
  | main / RSX / pool ms | -0.26 / -0.17 / -1.64 | -0.17 / -0.24 / -1.06 | -0.19 / +0.10 / -2.36 |
  | p99 ms, > 50 ms a run | 35.2 vs 32.6; 1.75 vs 0.88 | 19.1 vs 19.1; 0 vs 0 | 43.2 vs 41.6; 4.0 vs 2.3 |
  | socket W | 14.95 vs 14.93 | 14.92 vs 14.94 | 14.85 vs 15.04 |

- **Open: one longer frame in the quick street.** Every hd16c run has a 54-61 ms frame at guest 10.63 s where hd15c has 39 +
  26 ms (or 42): RSX side, ~9,200 draws against ~8,200 around it, 82 textures created, FIFO drains 26 ms, no pipeline built.
  v0.6.4 itself has it (u64: 75 ms); none of 13 of its RSX / texture / draw switches turned off removes it (texture LRU
  list, texfast, progfast, scalar layout, view list, set reuse, pub-lite, walker mask, the PC renderer, drawfast
  prediction, game-clock carry + input pace, pass deps, mesh fast). Next: a GPU timeline of that frame.
- **Exactness:** live, one quick-street run each, 0 differ: PS3_NATIVE_JOBS_VERIFY 251,869 jobs; PS3RECOMP_NATIVE_J204=2
  291,840 jobs; PS3_SPU_API_DIRECT=2 13.08 M calls; PS3RECOMP_EDGE_GPU=2 13,770 segments, every word equal, max ulp 0;
  PS3_SPU_NATIVE_CHECK=1 in px2 2.0x: 17 natives, 5.27 M calls. Replays: valP2 = hd15c's (204 FULLPUT 1,960 / 1,960; only
  208's known replay limit), m13rec-216 / -213 and mg64rec-217L all pass with the defaults and lifted.
- **Pictures:** street and plaza, the same guest frames (PS3RECOMP_SHOT_SEQ): the same scene, characters, lighting and HUD;
  the merge's small simulation difference (poses, pedestrians) as mg64 found; best match within +-8 frames 26-29 dB.
- **Sound** (null sink, verified in all 23 runs): px2 2.0x GPU auto, 3 rounds: 0.0 ms a minute of silence and 0 xruns in
  both. LABELLED 10 W stand-in (GPU manual 1600), 6 rounds: silence 354 (SE 197) vs hd15c 1,178 (SE 501) ms a minute,
  pairs -824 (SE 381), lower in 4 of 6; runs >= 20 ms 1.8 vs 11.8 a run; xruns 0 / 0. Start test with the player's
  settings copy: Sound buffer Off / Small / Large start and play (silence 4.1 / 0 / 0 ms a minute, 0 xruns).
  The menu (its own script, the player's settings copy): every page opens and closes (Quality, Audio and language,
  Controls, Interface, Lighting and effects, Mods, Updates and About, v0.6.4's Trophies, Cheats); the Sound buffer row
  switched live Small -> Large (4 -> 8 blocks; the settings copy followed). Not run: the row's other two changes and the
  Decal rendering row (the script takes 16 entries; the second run was dropped when the player wanted to install).
- **Long run:** 20 min on the real clock (the street loop, the player's settings copy, cap 60): hd16c exited by
  itself, no crash; frames over 100 ms only in the start-up load (t 21 s 132 ms, t 33 s 459 ms); after the first 5 minutes
  60.00 fps, worst frame 29-32 ms, none over 50 ms; RSS 870 -> 907 MB from minute 3 to minute 20. hd15c's reference run (its numbers thrown out by the rule: the
  game lock was set for the install in its last ~4 minutes; only our game ran) had its frames over 100 ms at the same two
  load points (113 / 375 ms), 60 fps after 5 minutes, worst 24-32 ms, and RSS 812 -> 841 MB over the same span: hd16c's
  load hitch is ~85 ms longer, play the same, and the slow memory creep is hd15's too.
- **Install readiness (read only):** `git switch -C installed` meets no untracked or ignored file (none of the 173 new
  tracked paths exists in the player's folder); libSDL3.so.0 must be copied next to the binaries; nothing is migrated on
  the first start (settings.ini, input.toml, saves and shader cache keep their place and format; the after-update rules need a
  tools-cache Python the player's folder does not have); Discord Rich Presence is on by default in v0.6.4 but only talks to a
  local Discord socket (none on this Deck); the update check is Windows-only. A start through the real play.sh from a copy of
  the player's layout read all 36 keys of the player's settings as before. Scripts (not run): work/bench/briefs/hd16-install.sh,
  hd16-smoke.sh.
- **Verdict:** hd16c is at least as fast as hd15c everywhere measured (street +1.55 %, plaza +1.49 %, 1080p +0.43 %;
  the RSX thread and the pool lighter), exact in every check, its pictures right, its sound the same at full power and
  better at 10 W, and the player's settings read as before. The one open point: v0.6.4's longer frame at guest 10.6 s of
  the quick street (~56 ms where hd15 has ~40).

**Menu and upscaler fixes (agent ui1, 2026-12-09; branch `deck-v064`, test build work/port/ui1t, not installed; NOTES.md
"Menu and upscaler fixes (agent ui1)")**
- **Merge of upstream's three newest commits** (origin/main e6876ab: #171 work prepared ahead, #124 the PSN installer, #98 the
  finisher mouse): one conflict (rsx_draw_engine.c, both sides kept); GPU Edge's mid-frame-submit fix unchanged; every Steam
  Deck setup piece kept (Valve board check, Deck engine flags, engine_profile, only_on, 1,024-character profile names);
  .port-files = the tree. #171's switches have no Deck default of their own (PS3_PC_PREP_AHEAD=1, PS3RECOMP_VK_TEXPOOL_MB=256,
  PS3RECOMP_VK_TEXSUB_SPARE on); on the Deck's path (our job 204, GPU Edge) its index-list preparation is nearly idle (~3
  lists a frame), its longer cache keep and texture pool apply to every draw.
- **Discord Rich Presence off by default** (PS3_DISCORD unset = off; the Interface page's "Show on Discord" or PS3_DISCORD=1
  turns it on).
- **The player's four reports and their causes:**
  1. no Steam Deck profile: bx1's pill was lost in the v0.6.4 merge (the Quality preset row replaced the pills);
  2. "DLAA / native (100%)" was the row's name on every PC;
  3. Upscaler quality ignored the Internal resolution: it drew a share of the window's 16:9 rectangle (720 high on the Deck),
     so 1080p / 1440p / 4K + Quality all drew 768x480 and Native drew 1152x720;
  4. switching FSR did nothing: the player's Upscaler quality was Off (the row idle), and a 16:10 picture (the Deck preset's
     and the player's shape) never split, so no temporal upscaler could run there; two rows were called "FSR 1"
     (the Upscaler and the old Upscaling filter).
- **What changed** (one commit each):
  - Upscaler quality = a share of the **Internal resolution** (PS3RECOMP_UPSCALE_BASE=internal, default; =window = before):
    Native (100%) draws the Internal resolution and the temporal upscaler only anti-aliases; the output is the Internal
    resolution's picture (or the window's when larger: the HUD at the window's size), fitted to the screen by the present
    (above the screen = supersampled). The split now works with a **wide picture** (PS3RECOMP_UP_WIDE_SPLIT=1, default; 0 =
    before): FSR 2.2 runs at 16:10, the HUD keeps its 16:9 place.
  - Names: Upscaler quality Off / Native (100%) / Ultra Quality (77%) / Quality (67%) / Balanced (59%) / Performance (50%);
    Upscaler Auto / FSR 1 (spatial: one frame) / FSR 2.2 (temporal: uses earlier frames) (Windows: AMD's FSR version) /
    DLSS (NVIDIA RTX, or "not on this graphics card": FSR 1 then); every row says what is drawn now ("Now: drawn at 1152x720,
    shown as 1728x1080"); the old "Upscaling" row is "Scaling filter".
  - The Quality preset row lists **Steam Deck** and **Steam Deck Quality** on a Steam Deck (one place: the old pill's
    script verb is the row's choice). Steam Deck = the Deck preset, no upscaler; **Steam Deck Quality = the same + Upscaler
    quality Native (100%) + FSR 2.2** (drawn at 1152x720, FSR 2.2 up to the screen's 1280x800), picked by measurement:

    | vs Steam Deck (2 rounds each) | quick street | plaza |
    |---|---|---|
    | Steam Deck (fps) | 61.91 (SE 0.26) | 68.65 (SE 0.32) |
    | 720p + Native + FSR 2.2 (the pick) | -7.08 % (SE 0.59) | -6.97 % (SE 0.70) |
    | 1080p + Quality 67 % + FSR 2.2 (to 1728x1080) | -11.74 % (SE 1.05) | -10.93 % (SE 0.23) |
    | 1080p + Ultra Quality 77 % + FSR 2.2 | -19.51 % (SE 0.43) | -20.19 % (SE 0.11) |

    Standing at spot 2 the first two are equally sharper than Steam Deck; the cost is the shared 15 W (the GPU clock rises,
    the CPU threads slow).
- **Drawing sizes now** (from the game's own log lines, every Internal resolution x every level x FSR 1 / FSR 2.2; NOTES.md
  has the whole table): on the Deck's screen at 16:10, 720p: Off 1152x720; Native 1152x720 -> 1280x800; Quality 768x480 ->
  1280x800. 1080p: Off 1728x1080; Native 1728x1080; Ultra Quality 1344x840, Quality 1152x720, Balanced 1056x660, Performance
  864x540 -> 1728x1080 (fitted to the screen). Docked at 1920x1080 (16:9): 1080p Quality 1280x720 -> 1920x1080. hd16 drew
  768x480 at Quality whatever the Internal resolution. FSR 2.2 runs at every level at 16:10 now; FSR 1 when chosen.
- **The player's own settings** (Upscaler quality Off, FSR 1, 720p, 16:10, fullscreen): before and now the same: drawn at
  1152x720, no upscaler, fitted to 1280x800 by the Scaling filter (FSR 1 EASU); every key reads as before.
- **Checks (test build ui1t = c4d7bad on mg22r as a stand-in, no retrain; module every function profiled, engine 24 functions
  without a profile, the hottest changed by #171):** exact everywhere (jobs verify, job 204, SPU API, GPU Edge, the replays
  and valP2 = hd16's; SPU natives in px2 0 differ); pictures with Upscaler quality Off within the run-to-run noise of hd16
  (16:9 and 16:10); Decal rendering Auto / Faster / Safe start and draw alike; Sound buffer Off / Small / Large start and
  switch live (null sink verified, 0 silence, 0 xruns); Discord: no socket or connection in a default run (strace).
- **Speed vs hd16c** (the bench's Deck preset 800p, Upscaler quality Off): quick street 58.93 vs 59.00 fps, by round
  -0.13 % (SE 1.19, 4 rounds); worst frame 58-60 ms on both (the guest 10.6 s hitch: #171 does not shorten it).
  Plaza (3 rounds, then 3 more with PS3_PC_PREP_AHEAD=0 as a third arm; the plaza's two scene variants compared only
  like for like): ui1t ~1.5-2 % behind hd16c in the heavy variant (64.57 vs ~65.9 fps), and the same with #171's prep-ahead
  off (-1.6 %, n 3): not that switch; most likely the stand-in profile (#171 changed the two hottest RSX functions, which
  now run without counts; the RSX thread +0.7 ms on the street). The next install round's retrain decides. Worst plaza
  frames 22-25 ms on both.
- **Test build** work/port/ui1t (not installed): Infamous2Recomp 98de4f2a...e9e, libInfamous2Game.so 94d75e79...e74,
  libSDL3.so.0 = hd16c's. play-test.sh runs it from its own sandbox (copies of the player's settings, saves, shader cache;
  its own logs and XDG folders); an strace -f of a 60 s start shows every write in the sandbox (or /dev, trace markers,
  thread names), none in the install, the player's config or cache folders; failed mkdir -p walks only elsewhere.

**The street hitch: the flip hold (agent hx1, 2026-12-10; branch `deck-v064` bfab6de, test build work/port/hx1t, not
installed; NOTES.md "The street hitch (agent hx1)")**
- **What the frame was:** at the quick street's streaming moment (guest 10.6 s) main's frame runs long (~45-50 ms of its own
  CPU work) and the drain of that frame is heavy (~28 ms instead of ~15: 84 new textures, 7 programs, +1,000 draws). Since
  v0.6.4 (6958eb6, "glitch064") inFAMOUS 2's flips go into the FIFO as a marker and the present comes when the drain reaches
  it; the drain of frame K starts at the guest's flip request K, so the present lands at "main's frame K + its drain" and
  both costs stack in one 55-65 ms frame (v0.6.4 itself: 70-75 ms). v0.6.3 / hd15 presented at the flip request (the import
  way, which could show the next frame's half-drawn target): the same work, split into ~41 + 26 ms. ui1t with
  PS3_GCM_FLIP_SMALLCTX=0 (the import way back; not exact, a diagnostic) shows hd15's split, 2 of 2. The GPU is not part of
  that frame (the RSX thread never waited for it there).
- **The fix, PS3_GCM_FLIP_HOLD_MS (default 24; 0 = before; cellGcmSys.c):** the present of a FIFO flip waits until the next
  frame's words arrive (put moves, the park is patched, a blocked label comes), at most 24 ms; nothing behind the flip is
  walked before it. libgcm's 20-word state tail behind inFAMOUS 2's flip (colour target and masks, front face, report DMA,
  cache invalidations: no draw, label or jump) may wait behind a hold; anything else there ends it. Frames whose drain took
  less than 4 ms (movies, menus, loading) are not held. The guest's flip still completes on the vblank tick and every word
  runs in the same order, so the guest sees nothing new; the walker itself is untouched (it keeps its PGO profile).
- **Results (frame-stepped quick street, the bench's Deck preset 800p, GPU auto):**
  - the frame at guest 10.6 s: 37 + 33-36 ms (4 of 4) instead of 55-58 ms (ui1t, 4 of 4); main's own long frame at guest
    16.6 s (in hd15 too) 36-41 ms instead of 50-53; frames over 50 ms 0.00 a run instead of 1.75;
  - speed: vs ui1t -0.50 % (SE 0.53, 4 rounds); the switch alone in the same binary (=0 as the other arm) +0.16 % (SE 0.86,
    4 rounds); plaza vs ui1t +1.85 / +10.14 / -0.21 % by round (the +10 % run an outlier at the same draw count; without it
    +0.82 %, n 2); plaza p99 and frames over 33 ms unchanged (none);
  - cost: each frame is shown later by the RSX thread's wait for the next frame's words: 2.3-2.5 ms on average at the street
    (p50 0.7-1.0, p90 6.4-6.9, at most the 24 ms bound). With a 30 fps cap that wait (and the delay) would be ~20 ms a
    frame (estimated, not measured): PS3_GCM_FLIP_HOLD_MS=0 there if it matters.
- **Checks:** the live checks on hx1t all 0 differ (jobs verify 263,372 jobs, job 204 319,488 jobs, SPU API 12,649,119
  calls, GPU Edge 19,225 segments / 4,696,611 vertices, max ulp 0); pictures f100 / 200 / 300 vs ui1t 30.3-32.9 dB where
  ui1t vs ui1t gives 28.5-30.7 (301 frames shot in each run: none lost or doubled); the luma log's one-frame jumps are the
  same 10 in every run (the game's own fades while loading). Real clock with the 60 fps cap (the player's way; 2 rounds, a
  labelled extra): the longest frame 36.9 / 37.5 ms vs ui1t's 48.9 / 58.9 at the same spot, fps 57.86 / 57.25 vs 57.91 /
  57.93, holds 2.74 / 3.03 ms on average.
- **Test build** work/port/hx1t (not installed): Infamous2Recomp fcd62667...87e (engine on mg22r, --only engine: as ui1t +
  three small functions without a profile), libInfamous2Game.so and libSDL3.so.0 = ui1t's.

**Job 211's doubled cost: an image's own native first (agent j211, 2026-12-10; branch `deck-v064` 4e3794e, test build
work/port/j211t, not installed; NOTES.md "Job 211's doubled cost (agent j211)")**
- **What it was:** job 211 (the water's 64 x 64 wave grid and its normal map, ~1.75 jobs a frame) took 846-878 us a job on the
  quick street in hd15c / hd16c / hx1t against 407-436 in wide4 (hd7) and v0.6.4. Its hot part, the normal-map stage 0x45F8,
  has had a native since hd7 (nx_job211_native.c), but the engine hands a lifted function to the FIRST registered native whose
  address and image match, and since the sound engine speed-up S3 (7bd3d4d, 2026-12-01) the audio output loop
  "relocmod_008f7300:0x45F8" (registered for any image, audio_xform_native.c) sat in front of it at the same address: it
  declined every job-211 call (not its code) and the lifted stage ran. Every log since reads "[j211] 0 calls" (its six hooked
  passes stayed native, so it went unseen); se3's own sitting already had 211 at 864-898 us vs 392-419 just before.
- **Not scheduling:** perf (user CPU) against the runner's per-job spans: hx1t 864-880 us wall, 838-857 of it the job's own CPU
  (97 %), 79 % of that in the lifted stage; the pool's run-queue wait is no higher than wide4's.
- **The fix, PS3_SPU_NATIVE_ORDER (default 1; 0 = before; spu_channels.c):** at the first lookup, once, an any-image native
  with an image's own native at the same address registered after it moves behind it (array and hash chains rebuilt,
  registration order otherwise): in that image the own native runs, everywhere else the any-image one runs as before. A
  declined native changes nothing, so the order only picks which native runs. A log line names each moved entry (today only
  0x45F8). The lookup function itself is untouched (keeps its PGO profile).
- **Results (frame-stepped, the bench's Deck preset 800p, GPU auto):**
  - job 211: street 399 us a job (394-409) vs hx1t 847 (844-852), plaza 413 vs 888: -47 ms (street) / -64 ms (plaza) of pool
    time a second, ~1.4 ms of pool CPU a frame;
  - street fps vs hx1t +0.84 % (SE 0.22, 4 rounds; a 5th, disturbed by my own analysis, left out: -13.1 % there); the switch
    alone in one binary -0.30 % (SE 1.26, 4 rounds) = noise; plaza no measurable change (3 rounds, one light run in each arm:
    +1.0 %, SE 8.6). The pool does not limit these scenes: free pool time, kept as an exact gain.
- **Checks:** job 211's own check run (PS3_NATIVE_J211=2: the native against the lifted function on every call) 2,158 calls,
  0 differ; jobs verify 257,161 jobs, job 204 326,656 jobs, SPU API 12,922,603 calls, GPU Edge 17,607 segments / 4,779,265
  vertices (max ulp 0): all 0 differ; the replays as before (rec-220-211-208: 211 100 / 100 with the native now running in it);
  pictures f100 / 200 / 300 within the run-to-run noise (one j211t run came out shifted along the street: as far from the other
  j211t run as from hx1t).
- **Test build** work/port/j211t (not installed): Infamous2Recomp d7304f9b...2d6 (engine on mg22r, --only engine, the same 27
  functions without a profile as hx1t), libInfamous2Game.so and libSDL3.so.0 = hx1t's. The module's stand-in profile never saw
  the native run (zero counts for it): the next install's retrain gives it counts.

**hd17 test build (agent cz5, 2026-12-10; branch `deck-v064` b64c3b9's code, fresh PGO retrain mg23r; stopped early for the
install; NOTES.md "hd17 candidate (agent cz5), stopped early for the install")**
- **What it is:** everything since hd16 (ui1's merge of upstream e6876ab with prep-ahead #171, Discord off by default, the upscaler
  fixes and the Steam Deck / Steam Deck Quality presets; hx1's flip hold; j211's native order) on a fresh Deck training of this
  exact code. mg23r = the mg22 recipe (spin, spot 1, video A, video B, the plaza, the street, x5) + `deck.profdata` x2.
- **The retrain fixes the stand-in builds' gaps:** job 211's native now has counts (j211_run 1.6e8, texel_fast 1.5e8 in the
  training; 0 in mg22r), and so do 480f37f's sink_end_body / dc_fetch / prep thread and the flip-hold code. Functions compiled
  without a profile: engine 1 (main, as every install), module 0 (ui1t / hx1t / j211t on mg22r: 24-27).
- **Engine arm:** mg23w (plaza / street weighted x3) vs mg23r, plaza, 6 rounds rotating with hd16c: like for like (same round,
  heavy scene band) mg23r +0.48 % (SE 0.59, n 3), mg23w +0.33 % (SE 0.66, n 3) vs hd16c; main / RSX within 0.11 ms a frame:
  the standard recipe mg23r on both halves taken.
- **Street vs hd16c** (quick street, Deck preset 800p, GPU auto, 6 rounds alternating): 59.06 (SE 0.47) vs 58.86 (SE 0.23) fps,
  by round +0.35 % (SE 0.99); main / RSX / pool -0.01 / -0.07 / -0.73 ms a frame; p99 34.9 vs 34.5 ms; frames > 33 ms 6.0 vs 5.2
  a run, **> 50 ms 0.0 vs 1.8**; the longest frame in guest 4-20 s 42-43 ms (2 runs of 6, none over 40 in the others) vs 57-63 ms
  at g10.63 in every hd16c run. Job 211 404 vs 857 us a job.
- **Plaza vs hd16c** (4 rounds alternating): like for like (heavy band, 3 rounds) -1.56 % (SE 1.28; -2.36 -3.27 +0.94; hd17c drew
  5.5 / 9.8 % more draws in the two lower rounds); round 4 left out (hd16c drew the light scene: 7,066 vs 8,015 draws, raw
  -9.18 %); with step 2's same binary the six heavy-band pairs give -0.54 % (SE 0.78). Within the noise: no switch leave-one-out.
  Job 211 418 vs 885 us a job.
- **Not run (stopped for the install):** the live checks, the replays, the pictures, the px2 sound series, the 10 W sound series,
  the 1080p 16:10 copy, the long run, the menu start test and the sandbox test launcher. The code is j211t's, which passed every
  live check and replay (a profile changes no results).
- **Build** work/port/hd17c (build-hd17c / build-hd17c-eng, profiles D/work/pgo-edge17/mg23r-{engine,module}.profdata):
  Infamous2Recomp ede67f69...2823, libInfamous2Game.so 48e26bdc...f6c6, libSDL3.so.0 4a6d7eba...3630 (= hd16c's).

**v0.6.4-deck2 comparison video and post-install checks (agent rv1, 2026-12-10; hd17 = the installed build work/port/hd17c vs
upstream main e6876ab built as its setup builds it on a Deck, work/port/u64e; NOTES.md "v0.6.4-deck2 comparison video and
post-install checks (agent rv1)"; media and RESULTS.md in work/pr/compare-v064, not committed)**
- **Upstream as a Deck player gets it:** setup's default Linux path: module PGO from the release's shipped profile (trained on
  Windows; 1,064 functions without counts), engine without PGO (-O2 -msse4.1), the same SDL3 3.4.22.
- **Video (real clock, the "Steam Deck" preset on both, 1280x800 fullscreen, GPU auto, recorded the same way):** uncapped,
  street route 2-17 s 49.5 / 48.4 vs **64.7 / 62.7 fps (+30.7 / +29.5 %)**, plaza (route-videoA) 4-20 s 55.7 / 55.3 vs **69.1 /
  69.4 (+24.1 / +25.5 %)**, p99 25-26 vs 33-34 ms (street), 20 vs 27-31 ms (plaza); with the 60 cap 47.7 / 48.0 vs 57.2 / 57.9
  (+20 %, the fork at the cap). Upstream as shipped (Detail Low, far work on, 16:9, 60 cap): 50.7 / 51.4. Two takes a side, no SE.
- **Frame-stepped, like for like** (bench Deck preset 800p): street **+32.4 % (SE 1.33, 4 rounds)** 59.72 vs 45.12 fps, vs
  upstream as shipped +22.3 % (SE 1.18); plaza **+34.1 % (SE 1.16, 3 rounds)** 65.01 vs 48.50; upstream's main +4.3..4.7 ms a
  frame, RSX (ps3-rsx + rsx_exec) +5.9..7.2, pool +17..19.
- **Post-install checks on hd17c:** live checks 0 differ (jobs verify, J204=2, SPU API direct=2, EDGE_GPU=2, J211=2, SPU native
  check in px2: 4.4 M calls); replays = hd16c's pattern; pictures inside the noise; px2 sound on GPU auto 0 ms silence, 0 xruns;
  10 W stand-in within noise (1,414 vs 1,203 ms/min, SE 1,121 / 471; xruns 3 vs 0 over 3 runs). **Not run (stopped for the
  player):** the 1080p 16:10 copy beyond round 1 (raw 50.38 vs 49.30 fps), the 20-minute long run, the start / menu test.

**FSR depth / camera inputs for FSR 2.2 and FSR 3.1 (agent fx1, 2026-12-10 night; branch fsr-v064 = deck-v064 513f193 + fsr-linux
45ad650 merged (8b5b128, no conflicts) + 2d52bcb; NOTES.md "FSR depth / camera inputs for FSR 2.2 and FSR 3.1 (agent fx1)"; test
exes work/port/fx1a (the merge) / fx1b (2d52bcb), mg23r profiles as a stand-in)**
- **The skipped hd17 checks (hd17c = installed):** 1080p 16:10 copy +1.21 % fps vs hd16c (SE 0.34, 3 rounds; 48.77 vs 48.19), p99
  -10.6 ms; 20-minute long run exit 0, no error, no hitch growth (frames > 100 ms only during the load; after it worst 39-56 ms vs
  hd16c's 29-32 in heavier views: the real-clock loop drifted, draws 1.7-3.4 k vs 1.5 k), RSS 776 -> 1,000 MB (hd16c 799 -> 907);
  menu: Sound buffer row 4 -> 8 -> 0 -> 4 live and saved, Quality preset "Steam Deck Quality" -> FSR 2.2 temporal, "Steam Deck"
  -> off (with the Deck preset on; the bench's PS3RECOMP_DECK_PRESET=0 hides those two choices).
- **Measured inputs** (new check switch PS3RECOMP_FSR_PROBE: FSR's own colour / depth / vectors / camera of a few frames;
  work/bench/fx1/probe.py, height.py, jitshift.py): the game's unit is a **centimetre** (walkers 173 / 176 units tall, the camera
  164-175 units over the ground, near plane 10, far 1e6); depth D3D-style [0, 1] (GL z x 0.5 + 0.5), not inverted, finite; tan x /
  tan y = the render's 1.6; **the jitter's sign (+x, -y) is right** (the picture's own shift between still frames follows it).
  **The motion vectors were wrong in y**: the vertex stage flips y (setInvertY) and the vector pass read pixel y as clip y:
  median 0.72 / p90 2.5 px off on the street walk; the previous frame moved by the vectors misses the current one by 6.9 / 6.3
  (luma) with the old vectors, 5.4 / 4.4 with the fixed ones (-22..-29 %).
- **The fix (2d52bcb), PS3RECOMP_FSR_DEPTH_FIX (default 1; 0 = exactly before):** one helper (vk_fsr_cam_make) makes the inputs
  once a frame for both FSR 2.2 and FSR 3.1; viewSpaceToMetersFactor 0.01 (was 1: matters to FSR 3.1's clamp / disocclusion
  rules; FSR 2.2.1 only uses it in a ratio); the flip-aware vector pass (the same vectors feed FSR 2.2, FSR 3.1, DLSS); the frame
  time from the wall clock (was the process's CPU time; only the unused auto exposure reads it).
- **Pictures** (work/bench/fx1/shots, the same frame-stepped guest frames, each "fix off" arm repeated for the run noise):
  FSR 3.1's debug view's depth pane goes from flat "25 m or more" to a real 0-25 m ramp; FSR 3.1 changes beyond its run noise
  (off vs off again 30.6-35.5 dB, off vs on 24.8-28.9), with +28..44 % detail on the grass 3-8 m from the camera in the plaza
  (the metre rules: the history clamp near the camera) and mixed -13..+36 % on the street ground in fast motion; it stays far
  softer than FSR 2.2 (its softness is not the inputs: fx2). FSR 2.2: single frames differ no more than two fix-off runs; over
  61 frames x 2 runs the moving sidewalk loses 1.6 / 3.5 % of its horizontal / vertical neighbour contrast, the facade nothing:
  not a visible change. Walkers and cars still carry the camera's vector (no per-object motion), so upstream #158's main part
  (smearing characters / effects) is not fixed; what this round fixes is the camera's own vectors (measurably right now, for
  every temporal upscaler) and FSR 3.1's smear near the camera. Not posted.
- **Cost:** GPU pass time FSR 2.2 -0.08 ms (SE 0.11, 2 rounds), FSR 3.1 +0.55 ms (SE 1.22: its windows jump between ~6 and ~10
  ms); the fix adds no GPU work. fps (3 rounds): Steam Deck Quality (FSR 2.2) +0.36 % (SE 0.59), Steam Deck (no
  upscaler) -0.82 % (SE 1.23): no cost; with the upscaler off none of this code runs (no "[up] FSR inputs" / vector line in
  the logs).

**FSR 3.1 on Linux as a real option, the Upscaler row FSR 1 / FSR 2.2 / FSR 3.1 (agent fx2, 2026-12-11 night; branch fsr-v064
4db6586 + 78db056 (code) + the docs commit; NOTES.md "FSR 3.1 on Linux as a real option (agent fx2)"; test exe work/port/fx2a,
mg23r profiles as a stand-in; measured on work/port/fx2t = the same FSR code, fx1a's module)**
- **FP16 through DXC:** Microsoft's DXC v1.10.2611 (the official Linux release; sha256 = the release page's digest; the
  permission system let it run). AMD's FP16 variants (the 16-bit tables its backend picks on a GPU with shaderFloat16) are
  built with FFX_HALF 1 / SM 6.2, the rest FP32; in FSR 3.1.6 only the two pyramid passes have half floats. The device now
  also turns on shaderInt16 and VK_KHR_compute_shader_derivatives (DXC's pyramid passes) when FSR may run.
  **FP16 brings nothing measurable:** FSR pass 7.45 ms (FP16, SE 0.36) / 6.91 (DXC FP32, SE 0.06) / 8.49 (fsr1's glslang FP32,
  SE 0.48) a frame, 3 runs each -- ruled by FSR 3.1's two states (5 s windows at ~5.8-6.0 or ~9.3-10.6 ms in every build);
  in the windows that match the three are equal (9.32 / 9.31 / 9.29 ms). Pictures: FP16 vs FP32 like two runs of one build;
  the three builds' detail within a few per cent of each other. **FSR 3.1's softness is not the shader build** (nor the
  inputs: fx1).
- **Built by the normal build:** engine/CMakeLists.txt makes libffx_fsr3_vk.so + AMD's licence beside the game in every Linux
  build with the SDK (optional: a failure is a note and FSR 2.2); tools/setup.sh fetches the 72 SDK files it needs (1.4 MB,
  SHA-256 each, at the v2.4.0 commit, all or nothing; a full clone is 559 MB) and DXC (SHA-256 checked); neither can stop
  setup. The library built from the fetched files is byte-identical to the one from the full SDK (fccd58db).
- **Fallback:** without the library, switched off (PS3RECOMP_FFX=0), without compute derivatives or when AMD's context fails,
  "FSR 3.1" runs FSR 2.2 with one line "[up] AMD FSR 3.1 was picked, but <why>: FSR 2.2 runs instead".
- **Menu:** F2 > Quality > Upscaler: Auto / FSR 1 / FSR 2.2 / FSR 3.1 [/ FSR 4 where AMD's Windows DLL offers it] / DLSS, live
  (no restart; the switch resets the new one's history); saved as fsr22 / fsr31 / fsr4; fsr3 (Steam Deck Quality's) and Auto
  unchanged (FSR 2.2 on Linux); the Now lines name what runs ("AMD FSR 3.1.6 (temporal)"). Menu shots in work/bench/fx2/shots.
- **FSR 3.1 vs FSR 2.2 at Steam Deck Quality** (3 rounds, 15 runs): 48.67 fps (SE 0.15) vs 57.55 (SE 0.48): **-15.42 % (SE
  0.50; -14.60 -16.33 -15.34)**; GFX 1,404 vs 982 MHz, CPU 6.1 vs 8.0 W in the same 15 W, main thread +2.3 ms. FSR pass 7.45 vs
  3.26 ms. Detail (mean neighbour luma step in fixed regions): running down the street FSR 3.1 keeps 70-80 % of FSR 2.2's, at
  rest in the plaza about 30 % (far facade H 3.1-3.4 vs 9.2-10.5). **Steam Deck Quality keeps FSR 2.2.** *(fx4, 2026-12-11:
  re-measured with fx3's memory fix, the same sitting and copies: FSR 3.1 vs FSR 2.2 **+0.86 % (SE 1.24)**, pass 3.59 vs 3.32 ms;
  FSR 3.1 with PS3RECOMP_FFX_MEMFIX=0 -15.13 % (SE 0.77): the -15 % above was AMD's memory pick. Just as soft as here.)*
- **Nothing changes with FSR 3.1 not picked:** no FSR 3.1 context or dispatch in any FSR 2.2 / no-upscaler run (only the library
  loaded and its device features on). fps, fx2a, 4 rounds: Steam Deck Quality (FSR 2.2) 57.90 (SE 0.22) vs the same with
  PS3RECOMP_FFX=0 58.10 (SE 0.34): -0.35 % (SE 0.32); fx1b 58.21 (SE 0.27); first sitting fx1b vs fx2t +1.81 % (SE 1.51) with FSR
  2.2, +0.77 % (SE 1.11) with no upscaler: within the noise (main thread +0.14 ms, SE 0.03, written down). Pictures fx1b vs
  fx2t inside each build's own run-to-run spread (no upscaler 25.9 / 41.0 / 31.8 dB; FSR 2.2 27.9 / 24.5 / 22.4 dB vs 23.1 /
  21.4 / 20.0 between two fx2t runs).
- **Open:** why FSR 3.1 is this soft here (not the inputs, not the build: next the reactive mask, a zero-jitter run, AMD's
  own DLL on Windows); its two pass-time states; the Windows FSR 3.1 / FSR 4 split (untested here); setup.sh's new step run
  as a whole and the sysroot toolchain (its parts were run by hand); the launchers' tables (still Auto / FSR 1 / FSR / DLSS).

**FSR 3 frame generation as a separate option (agent fx3, 2026-12-11 night; branch fsr-v064, the code + docs commits after
9d03763; NOTES.md "FSR 3 frame generation as a separate option (agent fx3)"; test exe work/port/fx3a, mg23r profiles as a
stand-in; measured on work/port/fx3t (the same code before its last pacing step, fx2a's module: the cap / pacing / pictures /
toggle runs) and on fx3a (latency, GPU cost, nothing changes, the long run))**
- **What:** F2 > Quality > **Frame generation: Off / On (AMD FSR 3)** (settings.ini PS3RECOMP_FRAMEGEN, default 0, live). AMD's
  FSR 3.1.6 frame generation (optical flow + frame interpolation), built from AMD's FSR SDK 2.4.0 MIT source (the SDK fsr1 / fx2
  pinned: it has the whole frame generation source; no 1.1.x needed) into its own libffx_fg_vk.so (tools/ffx_linux/
  build_ffx_fg_linux.py; DXC FP32 passes -- AMD's code picks no FP16 / wave64 tables for them here) by the normal build. Not AMD's
  swapchain: the port presents itself. It works with Upscaler quality Off and with FSR 1 / FSR 2.2 / FSR 3.1: its inputs are the
  composite's scene depth + camera vectors + fx1's camera inputs (vk_fsr_cam_make), with or without the upscaler's split.
- *(fg2, 2026-12-11: in this version every "generated" frame was a copy of the real one -- a library build bug and a reset
  left on; fixed, with the HUD kept out and any cap working: see fg2's entry below.)*
- **How to use (for the player):** F2 > Quality > Frame generation > On; Frame rate cap 45 on the OLED (90 Hz: 90 shown), 30 on
  the LCD Deck, and only where the game holds that cap. Smoother motion, not a faster game: the controls answer about half a frame
  later. Any Upscaler or none. **Not together with Lossless Scaling's frame generation (lsfg-vk): pick one.**
- **Shown frames:** the generated frame and the real one go to two swapchain images (two more images once frame generation
  has run); **the port's overlay (menu, FPS HUD) is drawn on both after generation, never interpolated**; the game's own HUD is
  part of the picture and is interpolated (pictures: it stays sharp, the minimap's turn is in between). A pacing thread presents
  the generated frame when the GPU is done (at least T/2 after the last real one), the real one T/2 later; once it has run every
  present is its job (mixing presenting threads, and a context destroyed before its frame's submit, each stalled the swapchain:
  both fixed).
- **AMD's backend put its images in uncached memory** (findMemoryTypeIndex took the last matching type: RADV's
  DEVICE_COHERENT | DEVICE_UNCACHED type 7): frame generation cost 20-26 ms of GPU time a frame, its atomic passes 10-30x slow.
  Fixed for both FFX libraries (PS3RECOMP_FFX_MEMFIX=0 = before): frame generation **4.4-4.9 ms generate + 0.3 ms prepare** a
  frame (GPU profiler; optical flow ~2.7 of it); with Upscaler quality Off the vectors pass it needs alone 0.09 ms. **FSR 3.1's pass 3.62 / 3.64 ms instead of 7.90 / 6.60** (2 runs each; profiled
  fps 57.2 / 56.2 vs 48.5 / 51.5): fx2's "two states" were this; its -15 % against FSR 2.2 is gone (fx4 re-measured it side
  by side: +0.86 %, SE 1.24). Its softness is not this.
- **At a 45 cap, real clock (street walk, Steam Deck preset, mailbox, the 89.9 Hz panel), one run each unless said:** FG off
  45.0 / 44.9 fps (2 runs); FG on real 45.0 / 44.9, **shown 90.0**; no upscaler / FSR 2.2 / FSR 3.1 / FSR 1 all hold 44.8-45.0 real,
  90.0 shown. Shown-frame intervals (present calls) **median 11.10 ms, p95 11.4-12.1, p99 12.1-13.0, 99-100 % within 2 ms**,
  generated -> real and real -> generated both 11.10. V-Sync On (FIFO) the same (p99 12.35). Cap 30: 30.0 / 60.0, 16.66 ms (p99
  17.4). Cap 60: 120 even presents a second on a 89.9 Hz panel (one in four replaced in the mailbox): use half the refresh.
- **Uncapped, frame-stepped (the cost to real frames):** in-run A/B on the street walk, both phases: **-5.7 % real fps (SE 2.7)**,
  CPU -1.56 W / GPU +1.48 W (SE 0.10 each) in the same 15 W: its GPU work takes power from the CPU-bound game. At the cap: none.
- **Stability / changes:** **20 minutes on (fx3a, the street loop, real clock, cap 45, FG on throughout, fullscreen flips every 5 min and
  upscaler changes every 4 min): a clean exit (exit code 0, by itself), no failed submit / acquire, RSS 860 -> 1,043 MB (hd17c's
  own long run 776 -> 1,000), 10 seconds with a frame over 100 ms (the start and the 8 test changes); real / shown by stretch:
  no upscaler 44.98 / 89.91, FSR 2.2 41.74 / 83.43 and FSR 3.1 40.92 / 81.80 (both partly fullscreen 1280x800: the Deck does not
  hold 45 there with FG on), FSR 1 44.98 / 89.90, Upscaler quality Off again 44.90 / 89.73; 16 live on / off toggles (two in-run A/Bs) without a stall; fullscreen flips every
  10 s and upscaler changes every 12 s with it on (test switches PS3RECOMP_FG_TEST_FS / _UP): it carries on (~230 / ~140 ms hitch
  at each).
- **Nothing changes with it off** (quick street, frame-stepped, 3 rounds rotating): fx2a 61.87 (SE 0.46), fx3a FG off 61.60 (SE
  0.56), fx3a without the library 62.09 (SE 0.41): fx3a vs fx2a -0.45 % (SE 0.18), without the library +0.36 % (SE 0.77); with vs
  without the library -0.79 % (SE 0.82): within the noise (the stand-in profiles left 36 changed engine functions unprofiled).
  FSR 2.2 (2 rounds): +1.22 % (SE 2.28).
- **Latency (pipeline estimate, fx3a, cap 45):** the real frame is presented 29.4-31.1 ms after its submit (GPU done 16.5-18.1 ms);
  without frame generation it would go at the submit and show when the GPU is done (~12-13.5 ms): **~18 ms later** for the real
  frame (T/2 + its GPU time + 2 ms), ~7 ms later for the first picture that shows a change (the generated one). Not measured at
  the screen (the input probe does not follow these presents).
- **Open:** alt-tab and a real F11 by hand (the flips went through F11's own applier), the LCD Deck's 60 Hz, gamescope (Game
  Mode; fx4: a nested gamescope works, below), Windows (no frame generation there: AMD's DLLs not wired for it), the launchers' tables, the input probe (it does not
  follow frame generation's presents), per-object motion vectors (#158: walkers and cars carry the camera's motion only, so their
  generated frames rely on optical flow).

**FSR 3.1 vs FSR 2.2 again, frame generation under gamescope, the hd18 candidate (agent fx4, 2026-12-11 morning; branch fsr-v064
fc75430 (the Upscaler row's help) + the docs commit; NOTES.md "FSR 3.1 vs FSR 2.2 again, frame generation under gamescope, the hd18
candidate (agent fx4)"; nothing installed)**
- **FSR 3.1 vs FSR 2.2 with fx3's memory fix** (fx3a, Steam Deck Quality copies, quick street frame-stepped, async present, 3 rounds
  rotating): 57.97 fps (SE 0.47) vs 57.49 (SE 0.82): **+0.86 % (SE 1.24): the same fps.** FSR 3.1 with PS3RECOMP_FFX_MEMFIX=0 in the
  same sitting: 48.78 (SE 0.26), -15.13 % (SE 0.77) = fx2's -15.42 %: that gap was AMD's memory pick. Pass times (GPU profiler, 3
  rounds): FSR 3.1 **3.59 ms** (SE 0.04) vs FSR 2.2 **3.32** (SE 0.05), every 5 s window 3.5-4.2 ms (fx2's two states gone). FSR 3.1's
  p99 +4.0 ms (SE 0.49). **Still soft:** street detail ~70 % of FSR 2.2's, at rest in the plaza a third (far facade) to a fifth
  (grass); the memory type does not change the picture. Steam Deck Quality keeps FSR 2.2; the row's help now says "the same frame
  rate as FSR 2.2" (fc75430); README too. Crops: work/bench/fx4/shots.
- **Frame generation under gamescope** (a nested gamescope with Game Mode's game-side flags: -w 1280 -h 800 -W 1280 -H 800 -r 90|60
  -f --max-scale 2 --hide-cursor-delay 3000 --fade-out-duration 200, the gamescope WSI layer on, mailbox; fx3a, street walk real
  clock, one run each): **-r 90 cap 45: 44.9 real / 89.9 shown, intervals median 11.10 ms, p99 12.74, 99 % within 2 ms** (FSR 2.2 +
  FG 44.6 / 89.1, p99 14.57, 97 %); **-r 60 cap 30 (LCD-like): 30.0 / 60.0, median 16.66, p99 17.89 (FSR 2.2 18.94), 99-100 %**, and
  gamescope's own count of frames received 59.8 a second; FG off at -r 90 cap 45: 45.0, gamescope 44.95. No stall, no acquire
  timeout; the port's overlay crisp in gamescope's own screenshots. The desktop's KWin fullscreen did worse in the same sitting
  (41.0 / 82.0, p99 19.6). gamescope drops GLIBC_TUNABLES for its children (it has cap_sys_nice): fine for players (play.sh sets
  it inside gamescope), the bench wrapper sets it again. Not done: the real Game Mode session (DRM path, Steam's limiter), the LCD
  panel itself, Windows.
- **The hd18 candidate** (exe dir **work/port/hd18c**, code fc75430; fresh PGO retrain **mg24r** in work/pgo-edge18 = cz5's recipe on
  this code with frame generation and the upscaler off as in the Deck preset; engine "only main without profile", module "every
  function matched"; the six files the normal build puts beside the game, incl. libffx_fsr3_vk.so and libffx_fg_vk.so): vs hd17c
  (the installed hd17), quick street 4 rounds **+0.74 % (SE 0.62)**; the plaza 5 rounds: 2 same-scene pairs +2.58 % (SE 2.70), heavy-scene means 65.38 vs 64.82; live checks (JOBS_VERIFY, J204=2,
  SPU_API_DIRECT=2, EDGE_GPU=2, J211=2) all 0 differ; a 60 s start as hd17c's plus the two library lines; frame generation and FSR
  3.1 each started once; under gamescope 45 -> 89.9 shown (p99 12.6 ms, gamescope received 89.1 a second). Install / smoke scripts
  written, not run: work/bench/briefs/hd18-install.sh `<commit> hd18c` (installed must be hd17 702174a; the six files; 10 new tracked
  paths, none in E; new key PS3RECOMP_FRAMEGEN; UPSCALER values fsr22 / fsr31 / fsr4) and hd18-smoke.sh.

**Frame generation that really makes in-between frames, at any base rate; the game's HUD kept out (agent fg2, 2026-12-11; branch
fsr-v064, afa9dd7 the code + b98d81e the row help + 0c4b919 the diagnostics under gamescope + the docs commit; NOTES.md "Frame
generation that really makes in-between frames ... (agent fg2)"; test exe work/port/fg2a, mg24r stand-in profiles, the engine only;
nothing installed)**
- **What the player saw was real:** "gamescope shows doubled frames but it looks like 30". fg2 captured the images actually handed
  to vkQueuePresentKHR (PS3RECOMP_FG_CAP): **every "generated" image was the real frame presented after it** (mean |luma
  difference| 0.00 in 79 of 79; its phase-correlation motion 1.000 of the way to the next real frame on all 3,006 tiles). Two
  causes: (1) fx3's library build (tools/ffx_linux/build_ffx_fg_linux.py) bound AMD's read-only frame counter `r_counters` as a
  UAV (the SPIR-V reflection read NonWritable per decoration, not per member): FrameIndexSinceLastReset() read 0 and AMD copied
  the current frame -- with every upscaler; (2) the temporal upscaler's reset flag stayed on without a temporal upscaler (Upscaler
  quality Off, FSR 1): every prepare asked AMD to reset. Both fixed (PS3RECOMP_FG_RESETFIX). Now: **made-up frames half way**:
  tile ratio 0.502-0.505 (p25 0.455-0.472, p75 0.533-0.536) frame-stepped and on the real clock at both settings; 59 of 59
  presented images new pictures.
- **The minimap "distorted":** the game draws its HUD after the title's composite; interpolated, the made-up minimap was a
  ghosted double (inside the minimap |made-up - real after| 17.7 while the two real ones differ by 1.2). Now the picture before
  the HUD, through the same post chain, is AMD's HUD-less input (PS3RECOMP_FG_HUDLESS): AMD puts the real frame's HUD back on the
  made-up one: inside the minimap |made-up - real after| 0.00, 100.0 % of its pixels equal (player's copy; Deck preset 0.01,
  99.9 %). The minimap is drawn after the upscalers too, so FSR 2.2 / 3.1 never smear it.
- **Presentation:** FIFO while it is on (+4 swapchain images; PS3RECOMP_FG_FIFO), the made-up frame half way through the frame's
  own interval (PS3RECOMP_FG_PACE2), never two presents within one refresh, the game held to half the refresh (+2 %, +0.5 % when
  the cap is already about half: PS3RECOMP_FG_HOLD; 44.0 a second on the 89.9 Hz OLED), one frame ahead (PS3RECOMP_FG_FIF2). 0
  images replaced before scan-out in every run; the order real, made-up, real in every frame.
- **How to use (for the player):** F2 > Quality > Frame generation > On. **Any Frame rate cap works** (30 gives 60 shown, uncapped
  gives as many as the screen can show); while it is on the picture goes out with V-Sync On and the game runs at most half the
  screen's refresh -- about 44 a second on the 90 Hz OLED (the status line says it). On the OLED, 60 shown (a 30 cap) alternate one
  and two refreshes; a cap of 45, or the screen at 60 Hz (Steam menu > Performance > refresh rate) with a cap of 30, makes every
  shown picture the same length. Use the game's own cap, not Steam's frame limiter (it limits the shown pictures). Turn
  Lossless Scaling's lsfg-vk off for this game (the player's 09:01 session had it loaded, Multiplier 1). Gamescope's own fps
  counter counts the pictures it receives: it said 60 before as well, when half of them were repeats.
- **Numbers (fg2a, one run each, the real-clock street walk; desktop = KWin fullscreen 1280x800 on the 89.9 Hz panel; gamescope =
  nested, Game Mode's flags, -r 90 / 60):**
  - **cap 30:** FG on 30.0 real / 60.0 presented everywhere (desktop and gamescope, player's copy and Deck preset); gamescope
    received 59.98-60.0 a second; present calls even (median 16.64 ms, 92-97 % within 2 ms under gamescope); 0 replaced; FG off
    30.0. At -r 60 (an LCD-like screen): 29.9 / 59.7 (gamescope 59.69), 98.1 % within 2 ms of 16.70.
  - **cap 60 / uncapped:** held to the display: 43.8-44.1 real / 87.5-88.1 presented (gamescope 87.9-88.2), present calls
    11.24 ms, 97.7-99.2 % within 2 ms; FG off 59.1-63.9 real.
  - **The made-up frame's place on the desktop's screen** (FIFO present-wait, refresh-quantised): 0.494-0.506 of the way between
    its real neighbours (cap 60 / uncapped p10-p90 0.46-0.59; cap 30 on the 90 Hz panel 0.36-0.68: one or two refreshes).
  - **Latency** (the real frame's present call after its submit; FG off presents at the submit and the picture shows when the
    GPU is done, ~15-20 ms, + the next refresh): cap 30 38-41 ms (FG's half frame 16.7 ms + its GPU work), held at 44 a second
    32-41 ms; before fg2's hold / one-frame-ahead the player's own log said 57-62 ms. The one-frame-ahead wait (FG_FIF2) cuts the
    tail: p95 45.6 vs 61.3 ms (player's copy uncapped, desktop).
  - **Cost to the real frames (the display's limits off: FG_PACE=0, PACE2=0, FIFO=0, HOLD=0; quick street frame-stepped, 2 rounds):**
    one round only (stopped at the wrap-up): Deck preset 62.21 -> 50.89 fps (-18.2 %), player's copy 57.59 -> 45.90 (-20.3 %)
    (FG's GPU work + the one-frame-ahead wait); with the hold the game runs at most ~44 anyway at 90 Hz. Not repeated, no SE.
  - **Nothing changes with it off:** NOT measured (stopped at the wrap-up). With frame generation off the new code is a load and a return in each hook,
    FIFO / extra images / the hold / the one-frame-ahead wait apply only while it is on, and VK_GOOGLE_display_timing is enabled
    only where gamescope's layer lists it; the FG-off runs above (30.0 at cap 30, 59-64 uncapped) match fx4 / series1's FG off.
- **Diagnostics (all off by default):** PS3RECOMP_FG_CAP (the presented images), PS3RECOMP_FG_PLOG (+ _PWAIT: present wait on
  the desktop; under gamescope's WSI layer the present-wait / display-timing diagnostics ended the game -- diagnostics only), tools
  in work/bench/fg2/tools (fgmot.c, plog.py, hudcmp.py, gif.py).
- **Pictures:** work/bench/fg2/shots (player-settings_cap30_FG-off-vs-on.gif + strips, deck-preset_cap30_FG-off-vs-on.gif,
  minimap BEFORE / AFTER strips and minimap_BEFORE-vs-NOW_player-settings_slow.gif, BEFORE_hd18-framegen_made-up-is-a-copy_...).
- **Open:** Cole's fast limbs smear in the made-up frames (no per-object motion vectors: the game's vectors carry the camera's
  motion only, fx1's open item / #158); 60 shown on the 90 Hz OLED alternate one and two refreshes (inherent with one made-up
  frame per real one); the hold means at most ~44 real a second at 90 Hz (the player's copy cap 60: 59.1 real without FG, 43.8
  with it, but 87.5 shown); fg2a carries mg24r's profiles as a stand-in (an install wants the usual PGO retrain); Windows has no
  frame generation.

**FSR 3.1 as sharp as FSR 2.2 at rest (agent fs3, 2026-12-11; branch fsr-v064 af63f0c, test exe work/port/fs3a; work/bench/fs3)**
- *The cause:* AMD's history reprojection resamples the previous output through its 4x4 Lanczos sampler (HistorySample)
  every frame. On the Deck (our DXC and glslang builds alike, FP16 and FP32 alike) that blurs the history a little even
  where the motion vector is exactly zero, and at rest the blur adds up frame after frame: "steady but soft".
- *Ruled out, one variable a run (plaza at rest, Steam Deck Quality, AMD's debug view):* the reactive mask (none: same),
  AMD's shading change (scale 0: same), the motion vectors (scale 0: same; 0 at rest), resets (1 at the start, then 0),
  the jitter (the measured shift between two probed frames +0.49 / +0.85 px = the delta passed +0.50 / +0.85; flipped or
  zero jitter barely changed the picture), FP16 (the FP32 passes: same). Accumulation was full (1.0) and FrameIndex > 0
  (a patched debug view). With no accumulation (tuning key 3 = 0) the picture was already 2.4x sharper.
- *The fix (PS3RECOMP_FFX_HISTFIX, default on; =0 = AMD's):* tools/ffx_linux/build_ffx_linux.py patches
  ReprojectHistoryColor: where the vector is exactly zero and the output size did not change, the history texel itself
  (which is what the reprojection should return there). The accumulate pass is also built unpatched; the switch picks it.
  The library grows 2.42 -> 4.36 MB. Motion is unchanged (the fix only acts at zero motion).
- *Detail at rest (plaza f600, mean |luma step|, far facade H / V, grass H / V):*
  - Steam Deck Quality: FSR 2.2 7.13 / 9.29, 5.56 / 9.20; FSR 3.1 before 2.55 / 3.01, 1.15 / 2.10; after 6.79 / 8.84,
    4.88 / 8.74 (95 / 95 %, 88 / 95 % of FSR 2.2; before 36 / 32 %, 21 / 23 %).
  - The player's settings copy (render 1.5, 77 %): FSR 2.2 6.12 / 8.08, 4.86 / 8.40; FSR 3.1 before 1.87 / 3.03,
    1.06 / 1.89; after 6.15 / 9.03, 5.15 / 7.83.
  - Moving (street f200, player's copy, facade / walkers): FSR 2.2 5.54 / 3.72, 4.15 / 5.23; FSR 3.1 before 4.52 / 2.96,
    3.38 / 4.70; after 4.44 / 2.93, 3.36 / 4.74 (unchanged).
- *Cost (one round only, frame-stepped plaza / street, before vs after):* Deck Quality 63.77 -> 62.38, player's copy
  plaza 52.61 -> 51.51, street 51.78 -> 52.42. Eight unfixed FSR 3.1 plaza runs (test switches) spread 62.46-63.77, so
  this is within single-run noise; to be confirmed with 3 rounds.
- *Shots:* work/bench/fs3/shots (FSR 2.2 / FSR 3.1 before / after: full frames at half size + 1:1 crops; the upscaler's
  output before the HUD; FSR 2.2 and FSR 3.1 runs stand a few frames apart, so the framing differs slightly).
- *Open:* why AMD's sampler is not exact at a zero offset here (the in-motion softness may share the cause), 3-round
  cost, a long run.

## 7. Upstream v0.6.3 merge (2026-11-19, agent mg3; branch `deck-v063`, NOTES.md "v0.6.3 merge (agent mg3)")

v0.6.3 (1f407ee, with 6e7addd) on top of deck-perf 4a30160: the "Powering Up Flood Town" freeze fix in the native job
runner, cellPad's controller thread, Esc = START, the Windows "Optimise for this PC", the Linux setup on stock SteamOS,
upstream tests. The rule of the round: keep every upstream fix and every Deck optimisation, and measure whatever upstream
adds to a hot path on the same binary with its switch (so PGO does not enter the per-feature numbers). EPP was
`performance` (left by mt2) in every run of the round.

**Conflicts and resolutions (merge commit 2335d44).**

| File | Ours | Theirs | Resolution |
|---|---|---|---|
| engine/libs/spurs/wws_runner.c | help peek 365fd60 (`PS3_NATIVE_JOBS_HELP_PEEK`) | Flood Town fix: the claim path also checks the active array / table version / finished-prefix word (a manager re-created at the same address), `PS3_NATIVE_JOBS_HEAL` stall repair, `PS3_NATIVE_JOBS_NODETECT` | both. Upstream's tests/jobrunner passes on the merged runner (8 of 8, the repair included); on hd3's runner it shows the hang (`--expect-broken`: 3 HANG + 1 FAIL as expected) |
| engine/libs/input/cellPad.c | 8833293: the window pump drains SDL's queue under cellPad's poll lock (try-lock) | the controller thread (SDL work every 1 ms on its own thread, `SDL_HINT_AUTO_UPDATE_JOYSTICKS=0`), the slow-call log | both, and our lock reworked: a lock of its own for sdl2-compat's joystick list, taken by every controller pass too (below) |
| engine/libs/video/vk_overlay.cpp (pads_refresh) | SDL_NumJoysticks under the try-lock | the menu's controller list from cellPad's snapshot | theirs: no SDL call left there |
| rsx_vulkan_backend.c, tools/play.sh | batched pump drain; `PS3_NATIVE_JOBS_THREADS=4`, static TLS | Esc = START; the container note | merged cleanly |

Everything else upstream changed is comments (the lifted code, the natives and spu_patches.txt are unchanged: the
module's sources are the same), Windows-only tools / libc table, the input map's layout 2 (an old input.toml is moved
to Esc = START once and written back at the first start: the player's file will change at install) and new tests.

**The SDL race with the controller thread.** v0.6.3 moves every SDL controller call (SDL_GameControllerUpdate = SDL's
device detection, the hot-plug scan with SDL_NumJoysticks and the opens, rumble, the state reads) onto a thread of its
own, every 1 ms, so a slow driver no longer stalls the game. That is one more thread in sdl2-compat's unlocked joystick
list (section 2, the startup crash), and 8833293's lock was cellPad's poll lock, which the new thread never takes.
Replica outside the game (work/bench/mg3-sdlrace.c: the window pump, cellPadInit / End 200 times a run, the controller
thread; the system's sdl2-compat 2.32.70 over SDL3 3.4.12, Steam's virtual pad):

| Variant | Runs that abort |
|---|---|
| v0.6.3 as released (no lock anywhere) | 10 of 10 |
| 8833293 merged as is (init and pump locked, the controller thread not) | 4 of 20 |
| the merge's fix (every controller pass under the same lock) | **0 of 20** (4,000 init cycles, ~81,000 passes) |
| the merge's fix with a pad plugged in / out every 10 passes (virtual pad, ~1,000 hot-plugs) | **0 of 10**; under ASan 0 memory errors in 5 |
| 8833293 as is, with hot-plug / under ASan | 1 of 5 abort / 2 of 3 "attempting double-free" (the thread's SDL_NumJoysticks vs the pump) |

The fix (in the merge commit): a lock of its own for the joystick list (cellPad.c `s_sdl_list_lock`, behind
`cellPad_host_sdl_trylock`) around every controller pass, the thread's device list and closes, cellPadInit's SDL work,
and the `PS3_PAD_THREAD=0` in-call pass and its rumble; the RSX pump keeps its try-lock. Not the poll lock, so a pad
call of the title never waits for a pass that blocks in a driver (upstream's test_pad_thread.c, slow fake SDL: slowest
pad call 0.13 ms with the lock). Even with joystick events off, the pump still takes some out of the queue (145 in the 20
fixed runs, 2,372 in the 10 hot-plug runs), and sdl2-compat converts each with SDL_NumJoysticks, so the lock matters in
play, not only at start. In
steady state it skips 2 % of the pump's passes (those events wait 4 ms more).

**What each upstream addition costs (same binary mg3r, switches; street, guest 4-20 s, n = 4 per label, batch mg3f).**

| Switch (all with SDL pads on, `PS3_PAD_SDL=1`) | fps (se) | main ms | ps3-pad CPU | Verdict |
|---|---|---|---|---|
| controller thread, upstream's 1 ms (`PS3_PAD_THREAD_US=1000`) | 46.46 (0.26) | 19.41 | 32 ms/s (755 passes of 42 us) | costs 3.2 % of a CPU on the CPUs main and the pool share |
| no thread, SDL inside the pad call (`PS3_PAD_THREAD=0`, = v0.6.2) | 46.58 (0.37) | 19.35 | -- | = the 1 ms thread within noise |
| thread every 4 ms (`PS3_PAD_THREAD_US=4000`) | **47.12** (0.22) | 19.14 | 13 ms/s (234 passes of 55 us) | +1.4 % vs 1 ms (1.9 SE); **now the Linux launcher's default** |
| (hd3 with SDL pads on, its in-call reads) | 45.82 (0.41) | 19.80 | -- | reference |

The bench itself runs without SDL pads (linux_run.py `PS3_PAD_SDL=0`), so the thread is absent from every other table;
these runs had the Deck's own controller open through SDL's HIDAPI driver. Power and clock did not move between the
variants (14.93 W, 2,940-2,970 MHz). `PS3_PAD_THREAD_US=4000` (tools/play.sh, Linux only; Windows keeps upstream's 1 ms)
makes the snapshot a pad call reads at most ~4 ms old, the bound set for this round, against v0.6.2's at most 1 ms. The
thread stays unplaced (it inherits CPUs 0-5; the rsxcore sweeper keeps it off the RSX core): at 13 ms of CPU a second
there is nothing to place.

**The runner's new checks (same binary).** `PS3_NATIVE_JOBS_NODETECT=1 PS3_NATIVE_JOBS_HEAL=0` (= the v0.6.2 claim path, no
repair) vs the defaults, street batch mg3s, 8 rounds: guest 4-20 s 46.78 vs 46.74 fps (se 0.17 / 0.12), full window
49.78 (n = 3) vs 49.67 (n = 4), main 19.34 vs 19.31 ms: nothing measurable (a few guest loads per claim). `PS3_NATIVE_JOBS_HEAL`
alone runs the same instructions until a wait has made no progress for 1 s; no run of the round logged a `[jobs] WARN` or
a repair. Kept as upstream wrote it (it is the Flood Town fix).

**PGO retrain (mg3r).** As NOTES.md describes for mg2r: instrumented build of 2335d44, the same six training runs (spot 2
spin, spot 1, video A / B, plaza, street; this time the street run left the route at the junction), training x5 +
deck.profdata x2; profiles E/work/pgo/mg3{,r}-{module,engine}.profdata. Use build: module 0 stale functions, engine 1
(`main`). The runner's changed functions (wait_until, hook_token_test, claim) are warm again; with mg2r they compiled cold.

**Final A/B vs hd3 (exe work/port/gpu2l2, installed; mg3r = work/port/mg3r), rotated rounds, `PS3_TB_FRAMESTEP_IDLE_US=2000`,
GPU 1200 MHz, EPP performance, SDL pads off (replayed input).**

| | hd3 | mg3r | difference (SE) |
|---|---|---|---|
| Street (mg3s, 8 rounds), full window, clean runs: fps (n) | 49.47 (5) | 49.67 (4) | +0.20 (0.55) |
| ... main / RSX / SPU ms, p99, frames > 33 ms per run | 19.44 / 16.80 / 73.4, 28.2, 3.4 | 19.34 / 17.07 / 73.2, 28.9, 4.5 | |
| Street, guest 4-20 s, all 8 runs: fps | 46.78 | 46.74 | -0.04 (0.20) |
| ... main / RSX ms, p99, frames > 33 ms per run | 19.38 / 18.14, 34.5, 5.5 | 19.31 / 18.27, 33.5, 5.0 | |
| Plaza (mg3p, 6 rounds), full window, clean runs: fps (n) | 51.45 (6) | 51.57 (5) | +0.12 (0.53) |
| ... main / RSX / SPU ms, p99, frames > 33 ms per run | 18.58 / 18.09 / 70.7, 24.4, 1.0 | 18.52 / 18.12 / 69.7, 24.4, 0.8 | |
| Plaza, guest 4-20 s, all 6 runs: fps; main / RSX ms; p99, frames > 33 ms per run | 47.55 (se 0.11); 19.87 / 19.29; 30.4, 2.5 | 47.80 (se 0.27); 19.63 / 19.20; 30.3, 2.7 | +0.25 (0.29) |
| Power, all-core clock (street, anchor+12..52 s) | 14.93 W, 2,949 MHz | 14.93 W, 2,943 MHz | |
| With SDL pads on (mg3f, street, guest 4-20 s, n = 4): hd3 in-call vs mg3r with the 4 ms thread | 45.82 (se 0.41), main 19.80 | 47.12 (se 0.22), main 19.14 | +1.30 (0.47) |

Off the route at the tram junction: hd3 3, mg3r 4 of 8 (street); plaza 0 / 1 of 6 (all paths replayed as usual).

**Standing at spot 2 (stand2.sh, real clock, the player's settings with the 60 fps cap, GPU 1100 MHz, EPP performance,
SDL pads ON for both = real play: hd3 reads the Deck's controller inside the pad call, mg3r on the controller thread at
the launcher's 4 ms; both builds back to back, two rounds, order rotated, 10 min each; the earlier 59.72 fps of hd3 was
EPP balance_performance and SDL off, not comparable).**

| Run (order) | fps | p99 mean | frames > 33 / > 50 ms | worst | socket W, all-core MHz | RSS growth after 5 min |
|---|---|---|---|---|---|---|
| mg3r round 1 (first) | 59.65 | 18.4 | 2 / 1 | 58 ms (one frame, t = 371 s; nothing in the log there) | 14.95, 3,000 | +5.7 MB |
| hd3 round 1 | 59.45 | 19.6 | 3 / 0 | 40 ms | 14.95, 2,990 | +6.0 MB |
| hd3 round 2 (first) | 59.52 | 19.5 | 3 / 0 | 41 ms | 14.97, 3,000 | +4.1 MB |
| mg3r round 2 | 59.69 | 18.3 | 3 / 0 | 38 ms | 14.94, 3,010 | +4.3 MB |
| **20 min each** | **mg3r 59.67, hd3 59.49** | **18.35 vs 19.55** | **5 / 1 vs 6 / 0** | | | |

Even capped at 60 fps the socket sits at the 15 W limit. mg3r holds 60 a little better and its p99 is 1.2 ms lower in
both rounds. A likely reason, seen with `PS3_PAD_SLOW_LOG=1` in mg3r's round 2: about 1.2 times a second, SDL's update of
the Deck controller (HIDAPI) takes 7.6-8.2 ms (730 passes over 10 min, all in "SDL update + device detection"). hd3 makes
that call inside the game's pad call, so the polling thread waits for it; mg3r makes it on the controller thread, and no
pad call waits (upstream's "controller freezes"). mg3r's single 58 ms frame (round 1) did not come back in round 2.
Every run exited cleanly.

**Exactness.** Job replays on mg3r (valP2.sh): the pass / fail table and every native line are the same as hd2's (204
1960/1960 FULLPUT, 210 / 218, 211 / 220, 223, mgrec; 208's known nx_208 replay limit unchanged), and m13's street jobs
recorded by the runner pass too (213 400/400, 216 400/400, FULLPUT). Upstream changed no native and no job code. The
runner's claim logic is covered by tests/jobrunner (above).

**Verdict.** mg3r (work/port/mg3r: deck-v063 2335d44 + the mg3r profiles; with tools/play.sh of 64574f3) is as fast as
hd3 everywhere within noise, with its SE stated: street guest 4-20 s -0.04 fps (SE 0.20), full window +0.20 (SE 0.55);
plaza full window +0.12 (SE 0.53), guest 4-20 s +0.25 (SE 0.29). With SDL pads on (real play) it is faster: street guest
4-20 s +1.30 fps (SE 0.47), standing p99 1.2 ms lower. There is no new stutter in the det benches (p99 / slow frames
equal) and no crash or hang in any of the round's 64 game runs (44 of the merged build: smoke, training, F, A, P, standing), all exit 0 by themselves. The one 58 ms frame in 20 min of mg3r standing (hd3: worst 41 ms)
did not repeat in the second round. Upstream's additions cost nothing measurable except the controller thread's 1 ms
period, which the Linux launcher now sets to 4 ms. It brings the Flood Town fix (hd3 hangs in upstream's re-creation
test) and the SDL race fix for the controller thread. **hd4 candidate: work/port/mg3r** (engine + libInfamous2Game.so,
with tools/play.sh of 64574f3). At install: v0.6.3 migrates the player's input.toml to Esc = START once and writes it
back, and the in-game rumble now runs on the controller thread.
