// The background pipeline compiles' gate (vka_pso.c gate_enter / gate_leave), free of Vulkan so the Mac's unit tests (dm/host/tests/t_android_psogate.c) can check it.
// Three kinds of thread compile pipelines off the frame path: the asynchronous threads (DM_VK_PSO_ASYNC: pipelines a draw is waiting for, its draws skipped until made),
// the optimizer (vk-psopt: the optimized twin of a linked pipeline that already draws) and the prewarm threads (keys of earlier runs no draw has asked for yet). The
// first kind is the frame's; the other two are speculative. Until 2026-11-11 they shared one mutex on Turnip (g_pw_one, issue #127 / #132): one compile at a time,
// whatever the phone's memory, and a frame's pipeline queued behind hundreds of prewarm keys (Ocarina of Time's Castle Town market: 431 pipelines queued, 280 draws a
// frame skipped for minutes while 'vk-psoasync' and 'vk-prewarm' took turns). The gate instead:
//  - admits as many compiles as the phone's memory allows (vkpg_slots): one always, more while MemAvailable and the memory maps' headroom have room for them, up to
//    DM_VK_PSO_SLOTS (vkpg_cap_default: one on Turnip, where more lost the device)
//    (a compile takes the driver hundreds of MB, and Turnip's compiler thousands of maps: three long ones took 58,619 of 65,530);
//  - serves the frame's compiles first: a speculative compile starts only while no frame compile waits (vkpg_may_enter);
//  - lets a shader known to compile long (the .heavy list) run alone, as pw_heavy_hold did, without letting two of them pass at once.
#ifndef VKA_PSOGATE_H
#define VKA_PSOGATE_H
#include <stdint.h>

enum { VKPG_CAP = 4,                // DM_VK_PSO_SLOTS default: compiles at once at most (vkpg_cap_default: 1 on Turnip)
       VKPG_CAP_MAX = 8,            // ... and the most it may ask for
       VKPG_MEM_FREE_MB = 2048,     // MemAvailable under which only one compile runs (DM_VK_PREWARM_MEM_MB's default: the share the game and the system keep) ...
       VKPG_MEM_PER_MB = 512,       // ... and above it one more for each of these (a compile's share of the driver's memory, hundreds of MB)
       VKPG_MAPS_BUDGET_PCT = 75,   // the memory maps' budget (vka_mapbudget.h VKMB_BUDGET_PCT, where compaction starts) ...
       VKPG_MAPS_PER = 10000,       // ... and the maps one more compile may take below it (three long Turnip compiles took ~14,000 each outside the guest block)
       VKPG_SPEC_PCT = 50,          // a speculative compile (prewarm, optimizer) starts only under this share of vm.max_map_count (vkpg_spec_ok)
       VKPG_SPEC_STALL_MS = 30000 };// a hold for the maps this long is reported as the end of the session's prewarm (vkpg_spec_stalled)

// Compiles that may run at once: at least 1 (the frame's pipelines must go on), at most cap; avail_mb 0 = MemAvailable not known, maps_max <= 0 or maps < 0 = the maps
// not known: that bound is not applied
static inline int vkpg_slots(uint64_t avail_mb, long maps, long maps_max, int cap) {
    if (cap < 1) cap = 1;
    if (cap > VKPG_CAP_MAX) cap = VKPG_CAP_MAX;
    int n = cap;
    if (avail_mb) {
        int m = avail_mb <= VKPG_MEM_FREE_MB ? 1 : 1 + (int)((avail_mb - VKPG_MEM_FREE_MB) / VKPG_MEM_PER_MB);
        if (m < n) n = m;
    }
    if (maps_max > 0 && maps >= 0) {
        long room = maps_max * VKPG_MAPS_BUDGET_PCT / 100 - maps;
        long m = room <= 0 ? 1 : 1 + room / VKPG_MAPS_PER;
        if (m < n) n = (int)m;
    }
    return n < 1 ? 1 : n;
}

// Headless import can yield at the reserve, unlike a draw. Keep compilers with a history
// of device loss or map exhaustion serial. Elsewhere, start cutting back at a quarter
// of the map limit and stop before half, even when Android reports ample free RAM.
static inline int vkpg_import_slots(int limit, uint64_t mb, int reserve, int maps, int max, int serial) {
    if (limit <= 0 || !mb || (reserve > 0 && mb < (uint64_t)reserve) || maps < 0 || max <= 0 || maps >= max / 2) return 0;
    if (serial) return 1;
    return vkpg_slots(mb, maps, maps >= max / 4 ? max : 0, limit);
}

// What vkpg_slots is given during the boot hold with RAM saver on: half of MemAvailable's part over 3 GiB, so one compile at once up to there and one more for each GiB.
// The count is taken before the compiles it lets in have grown: on a first start of Ocarina of Time (Turnip, 2026-12-10) five took 3 GB within seconds, where the plain
// rule had counted 2.5 of them as its own
static inline uint64_t vkpg_saver_avail(uint64_t avail_mb) { return avail_mb ? avail_mb / 2 + VKPG_MEM_PER_MB : 0; }

// Whether a speculative compile (one no draw waits for: prewarm of earlier runs' keys, the optimizer's twin) may start at maps of max (the last count; max <= 0 or maps < 0:
// not known, allowed). Their drivers' compilers leave maps behind that do not come back (Qualcomm's: #338, Adreno 830, Ocarina of Time: prewarm of compute shaders took the
// process from 12,000 to 49,000 maps outside the guest block while the count never fell, 13,000 blocks of ~73 KB from the allocator's own mappings; Turnip's: one long
// compile adds up to ~28,000, 43 % of the limit, which is why the cap is half: a compile that starts under it has room to finish). The frame's own compiles are not held:
// a draw waits for them. A cause in the driver, not the host (docs/reference/memory.md "Driver compiles leave memory maps behind"); this only stops work nobody asked for
static inline int vkpg_spec_ok(long maps, long max, int pct) { return max <= 0 || maps < 0 || pct <= 0 || maps * 100 < (long)pct * max; }   // (pct: DM_VK_SPEC_MAPS_PCT, VKPG_SPEC_PCT by default; 0 = never held)

// What a speculative build may do at this count of maps: 2 build as usual (under the share); 1 only what the driver's pipeline cache already holds (cache_only: the
// caller can ask the driver for that), from the share up to the maps' budget: nothing is compiled, so none of a compile's maps (up to 28,000 for a long one), and the
// pipeline keeps only the few it would keep once a draw made it; 0 wait (at the budget and above, or with no way to ask the cache alone)
static inline int vkpg_spec_mode(long maps, long max, int pct, int cache_only) {
    if (vkpg_spec_ok(maps, max, pct)) return 2;
    return cache_only && maps * 100 < (long)VKPG_MAPS_BUDGET_PCT * max ? 1 : 0;
}

// Whether a hold for the maps that began at since_ns (0: none now) is to be reported as the end of the session's prewarm. A long compile's own maps are back within
// seconds of its end and the hold with them; the maps the driver keeps for each pipeline made never come back, so a hold of VKPG_SPEC_STALL_MS does not end
static inline int vkpg_spec_stalled(uint64_t since_ns, uint64_t now_ns) { return since_ns && now_ns - since_ns >= (uint64_t)VKPG_SPEC_STALL_MS * 1000000ull; }

// DM_VK_PSO_SLOTS's default by driver (driverID): one on Turnip (VK_DRIVER_ID_MESA_TURNIP), as g_pw_one ran them before 2026-11-11. With the gate at 4 slots Mario Kart
// World lost the device on Turnip V39 twice in two runs (frames 484 and 416, `submission N: -4`), and ran on with DM_VK_PSO_SLOTS=1; the cause is not known (open in
// docs/reference/rendering.md), so Turnip keeps one background compile at a time until it is
static inline int vkpg_cap_default(int turnip) { return turnip ? 1 : VKPG_CAP; }

// The boot hold (vka_pso.c vka_pso_prepare_hold, DM_VK_PREPARE): whether the game's first submission keeps waiting for the prewarm list. on: DM_VK_PREPARE; threads /
// done: prewarm threads started / finished; held_ns: how long it has held; limit_s: DM_VK_PREPARE_MAX_S (0 none: this fork's default, upstream's is 90, so that play
// never starts with the list unfinished); stalled: the prewarm threads wait for memory maps that do not come back (vkpg_spec_stalled with no build allowed), so nothing
// more gets made while the game waits; lost: the device is lost (vka_hung). Every way out but the limit is a state in which waiting cannot make anything more
enum { VKPG_HOLD_ON = 0, VKPG_HOLD_OFF, VKPG_HOLD_DONE, VKPG_HOLD_LOST, VKPG_HOLD_STALLED, VKPG_HOLD_LIMIT, VKPG_HOLD_IDLE };
// The boot hold's time left (nxhost_pso_prepare_status): from the pace of its current step, a moving average over about VKPG_ETA_TAU_S that starts again when the step
// changes. The steps go at very different paces (recorded keys mostly from the driver's cache, .heavy predictions one at a time at a second or more each), so the
// pace of the whole hold so far promised far too little at its end. -1 until the step has run VKPG_ETA_MIN_S. Start with step -1
enum { VKPG_ETA_TAU_S = 20, VKPG_ETA_MIN_S = 5 };
typedef struct { int step; double t0, t, rate; uint32_t done; } vkpg_eta;
static inline int vkpg_eta_left(vkpg_eta *e, int step, double s, uint32_t done, uint32_t total) {
    if (step != e->step || done < e->done) { e->step = step; e->t0 = e->t = s; e->done = done; e->rate = 0; }
    else if (s - e->t >= 1.0) {
        double dt = s - e->t, r = (done - e->done) / dt, a = dt / (VKPG_ETA_TAU_S + dt);
        e->rate = e->rate > 0 ? e->rate + a * (r - e->rate) : r; e->t = s; e->done = done;
    }
    return e->rate > 0 && s - e->t0 >= VKPG_ETA_MIN_S && done < total ? (int)((total - done) / e->rate + 0.5) : -1;
}
// How long the boot hold has checked nothing (Cherry issue #67: Ocarina of Time on PanVK stood at 2,093 of 5,596 keys, "1352 min left", with no way on but Skip). done: every
// step's checked count together; frozen: the app is in the background (its compiles pause: that time does not count). Seconds since the count last moved. Start with {0}
typedef struct { uint64_t t; uint32_t done; } vkpg_idle;
static inline uint32_t vkpg_idle_s(vkpg_idle *w, uint32_t done, int frozen, uint64_t now_ns) {
    if (!w->t || done != w->done || frozen || now_ns < w->t) { w->t = now_ns; w->done = done; }
    return (uint32_t)((now_ns - w->t) / 1000000000ull);
}
static inline int vkpg_hold(int on, int threads, int done, uint64_t held_ns, int limit_s, int stalled, int lost) {
    if (!on) return VKPG_HOLD_OFF;
    if (threads <= 0 || done >= threads) return VKPG_HOLD_DONE;   // (no prewarm thread running: nothing to wait for)
    if (lost) return VKPG_HOLD_LOST;
    if (stalled) return VKPG_HOLD_STALLED;
    if (limit_s > 0 && held_ns >= (uint64_t)limit_s * 1000000000ull) return VKPG_HOLD_LIMIT;
    return VKPG_HOLD_ON;
}
// The gate's cap while the hold runs: DM_VK_PREPARE_SLOTS (prep) when more than the usual cap, on every driver
static inline int vkpg_hold_cap(int cap, int holding, int prep) { return holding && prep > cap ? prep : cap; }

// The asynchronous threads' queue (vka_pso.c as_main): which job a thread takes next. Turnip compiles a library part of most shaders in tens of milliseconds and of a
// few in 1.6-3.8 s (Ocarina of Time's Castle Town market, cold: 58 of ~270 libraries took 120 of 125 s of library time, pixel shaders of 99-130 KB SPIR-V and vertex
// shaders of 88-92 KB; those under 70 KB took 25-170 ms). Taken in arrival order, every slow one held the hundreds queued behind it (605 queued, 170 made in 140 s on
// one compile at a time). So a thread takes the job of least predicted cost (its shaders' SPIR-V bytes; a shader in .heavy last), except that the oldest job takes its
// turn once it has waited fair_ns and the cheapest picks have had at least as much compile time as the oldest ones (credit: compile ns of cheapest picks minus those of
// oldest picks). A burst of cheap pipelines is made at once, and the slow ones still get at least half of the compile time while they wait.
static inline int vkpg_take_oldest(uint64_t oldest_wait_ns, uint64_t fair_ns, int64_t credit) { return oldest_wait_ns >= fair_ns && credit >= 0; }

// The gate's state (the caller's lock): compiles running, how many of them are of a known long shader, and the threads waiting (not counting the one asking)
typedef struct { int busy, heavy_busy, frame_wait, frame_heavy_wait, spec_wait, spec_heavy_wait; } vkpg_state;

// Whether a thread may start its compile now. frame: a pipeline a draw waits for (else speculative); heavy: its shader is known to compile long (.heavy).
//  - a known long compile runs alone: none starts beside it, and it starts only once the others are done; no new compile starts while one of the frame's waits for that;
//  - a frame compile starts while a slot is free;
//  - a speculative one only while no frame compile waits and no long one waits to run alone
static inline int vkpg_may_enter(const vkpg_state *s, int slots, int frame, int heavy) {
    if (slots < 1) slots = 1;
    if (s->heavy_busy > 0) return 0;
    if (!frame && (s->frame_wait > 0 || s->frame_heavy_wait > 0)) return 0;
    if (heavy) return s->busy == 0;
    if (s->frame_heavy_wait > 0) return 0;   // draining for the frame's long one
    if (!frame && s->spec_heavy_wait > 0) return 0;
    return s->busy < slots;
}
#endif
