// NVN memory pools as placed Vulkan memory (android/PORTING.md "NVN → Vulkan replay", Guest memory).
// Guest RAM stays anonymous memory, committed when touched. Only what the GPU can reach becomes Vulkan memory: when the GPU is first given an address in a memory pool (mtl_pool_need; see Pools
// below), its pages are swapped for one VkDeviceMemory of the guest type (DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT | HOST_CACHED on the Adreno 840) mapped with VK_EXT_map_memory_placed at the pool's
// own address, with the bytes the pages held; finalizing the pool (mtl_pool_del) swaps anonymous memory back in, with the bytes and the protection. Driver memory is committed
// when it is allocated, so placing the whole 9 GiB heap of Donkey Kong Bananza (the earlier design: 1 GiB chunks of every opened region) made the low-memory killer end the game.
// Each placed range is a segment: one VkDeviceMemory, one VkBuffer over it, its device address. A pool is normally one segment; parts of a pool another pool's segment already covers
// are shared (counted), and a pool the driver cannot allocate in one piece is split at maxMemoryAllocationSize. Lookups (vka_addr, vka_addr_run) answer for one segment.
// The swap. A pool's pages may hold data (the game fills storage before it makes the pool) and other threads may touch them meanwhile, so neither copy may lose a write or show
// a reader zeros: placing, the range is made read-only, the new memory is mapped where the driver likes and filled from the range, unmapped, then mapped placed over the range in one
// mmap (readers see the old pages or the new ones, both with the bytes); giving back, the bytes go to fresh anonymous pages elsewhere (zero pages skipped, so they stay uncommitted)
// and those are moved over the range with mremap. A thread that writes during a swap faults, waits in the fault hook (or, for the host's own writes, in the pre-write hook) and retries
// Locks. g_pl (a mutex) is held by whoever changes the segment table: placing (mtl_pool_need, or mtl_pool_add under DM_VK_PLACE_LAZY=0), dropping references (mtl_pool_del, vka_mem_release); one placement at a time.
// g_rw (a reader-writer lock) guards the table against the lookups (vka_addr, vka_addr_run, vka_mem_chunks: the replay thread and the game's NVN calls); its write side is
// taken only for the table's own edits (an insert, a reference count, a removal), never across the work of a placement. A placement's Vulkan allocation, copy, placed map
// and prefault take about 0.7 ms a MiB on the Adreno 840, and they ran under the write lock: every lookup that missed its cache meanwhile waited (DKB's level load places
// pools of 100-500 MiB; the replay thread stood 300-500 ms in one submission, the game waited that long on its GPU fences with 3-4 ms of GPU work, and its render thread
// that long in its own NVN calls). A lookup misses no segment by this: a pool's range is not in the table until its placement ends, and no command can use the pool before
// mtl_pool_need returns. DM_VK_MEM_LOCK_WHOLE=1 holds the write lock across a placement as before (diagnostic A/B)
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#include "vka.h"
#include "../nvn/nvn_mtl.h"
#include "../nvn/nvn_dirty.h"
#include "vka_place.h"
#include "vka_gmem.h"
#include "vka_lowram.h"
#include "game_profile.h"
#include "../../host/dm.h"
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <stdarg.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include "vka_mapbudget.h"
#include "vka_rsslog.h"
#include "vka_fd_alias.h"
#include "vka_placefail.h"
#include "vka_fileback.h"
#include "vka_giveback.h"
#include "vka_reskeep.h"
#include <sys/resource.h>
#include "../../host/plat/plat_guestmap.h"

static void fb_placed(uintptr_t lo, uintptr_t hi);           // File-backed pools (below): a placement took [lo, hi) from the file
static void fb_gone(uintptr_t lo, uintptr_t hi, int back);   // a pool's range finalized (back 1: its pieces go back to anonymous memory) or released (0: dropped)
static int rk_on(void); static void rk_start(void);          // Resident keeper (below, DM_MEM_KEEP)
static int64_t rk_avail_mb(void);
typedef struct { uintptr_t lo, hi; VkDeviceMemory mem; VkBuffer buf; VkDeviceAddress bda; int refs, fd_alias, sparse_ok; uint64_t uid;   // uid: the segment's number, never used again (sg_insert; a memory handle may be)
      // sparse_ok: a sparse buffer can bind this memory (vka_vwin_run)
    // A tail placed straight in the pending join's buffer (Asterwake 1.3.4). Only [lo, hi) is visible, at byte offset head.
    uint32_t head; int join_fd; void *join_map;
#ifdef NX_VK_MALI
                 uint8_t *shadow; const void *span; uint64_t stamp; uint8_t cached;   // Cherry Mali flavor: the shadow buffer's map, the dirty tracker's range and stamp of the last copy
#endif
                } seg_t;
static seg_t *g_sg; static int g_nsg, g_sgcap;   // sorted by lo, disjoint
// Bumped (under g_rw for writing) whenever a segment comes or goes: the replay's per-thread lookup cache (vka_addr, vka_addr_run) holds while it stands
static _Atomic uint64_t g_sg_gen = 1;
uint64_t nvn_sparse_gen(void);
uint64_t vka_mem_gen(void) { return atomic_load_explicit(&g_sg_gen, memory_order_acquire) * 0x9E3779B97F4A7C15ull ^ nvn_sparse_gen(); }   // 350: the virtual pools' maps too (vka_mem_chunks lists their runs)   // (vka_draw.c gmem_map: the table is kept while it stands)
static pthread_rwlock_t g_rw = PTHREAD_RWLOCK_INITIALIZER;
static pthread_mutex_t g_pl = PTHREAD_MUTEX_INITIALIZER;   // table changes and placements, one at a time (see Locks above)
static int lock_whole(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_MEM_LOCK_WHOLE", 0) != 0; if (v) VLOG("DM_VK_MEM_LOCK_WHOLE=1: placements hold the segment table's write lock (lookups wait for them)"); } return v; }
// Attribution ([longframe], vka_perf.c): time in placements and give-backs (any thread), and lookups that waited for the table's lock (the replay thread's and the others')
static _Atomic uint64_t g_place_ns, g_place_bytes, g_place_n, g_give_ns, g_lkw_rec_ns, g_lkw_oth_ns;
void vka_mem_waits(uint64_t *place_ns, uint64_t *place_bytes, uint64_t *place_n, uint64_t *give_ns, uint64_t *wait_rec_ns, uint64_t *wait_other_ns) {
    *place_ns = atomic_load(&g_place_ns); *place_bytes = atomic_load(&g_place_bytes); *place_n = atomic_load(&g_place_n); *give_ns = atomic_load(&g_give_ns);
    *wait_rec_ns = atomic_load(&g_lkw_rec_ns); *wait_other_ns = atomic_load(&g_lkw_oth_ns);
}
static uint64_t g_placed_bytes, g_placed_peak, g_placed_logged;
static vkplace g_pfail;   // placements made and failed (vka_placefail.h; under g_pl: place() runs with it held)
static _Atomic int g_maps_n = -1, g_maps_max;   // the process's memory maps at the last count (maps_tick, below) and vm.max_map_count

static int placed_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_VK_PLACED"); v = !(e && !strcmp(e, "0")); if (!v) VLOG("DM_VK_PLACED=0: memory pools stay anonymous memory (the GPU sees none)"); } return v; }
static uintptr_t pg_align(void) { return V.placed_align > 4096 ? (uintptr_t)V.placed_align : 4096; }

static int sg_find(uintptr_t a) {   // the last segment with lo <= a, or -1; caller holds g_rw
    int lo = 0, hi = g_nsg - 1, hit = -1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (g_sg[m].lo <= a) { hit = m; lo = m + 1; } else hi = m - 1; }
    return hit;
}
static _Atomic uint64_t g_uids;   // segment numbers given (a segment whose buffer is sparse takes its own before its bind is queued: place)
static void sg_insert(const seg_t *s) {   // caller holds g_rw for writing
    atomic_fetch_add(&g_sg_gen, 1);
    if (g_nsg == g_sgcap) { g_sgcap = g_sgcap ? g_sgcap * 2 : 64; g_sg = realloc(g_sg, (size_t)g_sgcap * sizeof *g_sg); }
    int i = sg_find(s->lo) + 1; memmove(&g_sg[i + 1], &g_sg[i], (size_t)(g_nsg - i) * sizeof *g_sg); g_sg[i] = *s; g_nsg++;
    if (!g_sg[i].uid) g_sg[i].uid = atomic_fetch_add(&g_uids, 1) + 1;
}

// ---------- Swaps and the threads that meet them ----------
// The range being swapped (lo < hi while one runs) and the last few finished ones with their end times. Read in the fault handler: atomics, clock_gettime and sched_yield only.
// A fault taken during a swap can reach the hook just after the swap ended; a fault in a range that finished less than RECENT_NS ago is retried. The cost of a wrong claim
// (a page another hook owns, a real bad access) is at most RECENT_NS of retrying before that hook or the crash report sees it
enum { NRECENT = 8 };
static const uint64_t RECENT_NS = 50000000ull;
static _Atomic uintptr_t g_sw_lo, g_sw_hi;
static struct { _Atomic uintptr_t lo, hi; _Atomic uint64_t end; } g_recent[NRECENT];
static _Atomic unsigned g_nrecent;
static pthread_mutex_t g_swmu = PTHREAD_MUTEX_INITIALIZER;   // one swap at a time
static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static int in_swap(uintptr_t a, uintptr_t b) { uintptr_t lo = atomic_load(&g_sw_lo), hi = atomic_load(&g_sw_hi); return lo < hi && a < hi && b > lo; }
static _Atomic long g_sw_owner;   // the thread that runs the swap (gettid), 0 when none
// A fault the swap's own thread takes in its range is not a writer to hold back: nothing would end the swap, and the thread (with g_pl, the dirty tracker's hold and the swap's
// lock) would spin here for ever while every other thread that needs them stops too. It goes to the next hook and, unhandled, is a crash with a backtrace
static int swap_fault(void *addr, int is_write, void *uc) {
    (void)is_write; (void)uc; uintptr_t a = (uintptr_t)addr;
    if (in_swap(a, a + 1)) { if (atomic_load(&g_sw_owner) == (long)gettid()) return 0; while (in_swap(a, a + 1)) sched_yield(); return 1; }
    uint64_t t = mono_ns();
    for (int i = 0; i < NRECENT; i++) { uint64_t e = atomic_load(&g_recent[i].end); if (e && t - e < RECENT_NS && a >= atomic_load(&g_recent[i].lo) && a < atomic_load(&g_recent[i].hi)) return 1; }
    return 0;
}
static void swap_prep(void *addr, size_t len) { uintptr_t a = (uintptr_t)addr; if (atomic_load(&g_sw_owner) == (long)gettid()) return; while (len && in_swap(a, a + len)) sched_yield(); }
static uint64_t g_sw_reads;   // g_snap_reads at the swap's start (under g_swmu)
static void swap_nomark_begin(void);
// The swap's hooks go in before nvn_dirty's (hooks run in the order they were registered): mtl_pool_add registers them, and hle_nvn.c tracks a pool only after mtl_pool_add.
// A pool is no longer placed at mtl_pool_add (DM_VK_PLACE_LAZY), so the first swap can come long after the tracker's hooks
// The last swaps for the crash report (fault_explain): range, end time and the function that ran it (under g_swmu; read without a lock by the crash report only)
enum { NHIST = 64 };
static struct { uintptr_t lo, hi; uint64_t end; void *by; } g_swhist[NHIST]; static unsigned g_nswhist; static void *g_sw_by;
static void fault_explain(void *addr);
static _Atomic int g_give_async;
static int give_async(void) { return atomic_load_explicit(&g_give_async, memory_order_relaxed); }
static void give_prep(void *addr, size_t len);
static void swap_hooks_once(void) {
    int async = vka_ok() && V.fd_alias && VKA_ENV("DM_VK_UNPLACE_ASYNC", 0);
    dm_fault_hook_register(swap_fault);
    dm_guest_write_prep_register(async ? give_prep : swap_prep);
    dm_fault_explain_register(fault_explain);
    atomic_store_explicit(&g_give_async, async, memory_order_relaxed);
}
static void swap_hooks(void) { static pthread_once_t o = PTHREAD_ONCE_INIT; pthread_once(&o, swap_hooks_once); }   // (every caller returns after they are in)
static __attribute__((noinline)) void swap_begin(uintptr_t lo, uintptr_t hi) {
    swap_hooks();
    pthread_mutex_lock(&g_swmu); atomic_store(&g_sw_hi, 0); atomic_store(&g_sw_lo, lo); atomic_store(&g_sw_owner, (long)gettid()); atomic_store(&g_sw_hi, hi);
    g_sw_by = __builtin_return_address(0);
    swap_nomark_begin();
}
static void swap_nomark_end(uintptr_t lo, uintptr_t hi, int exact);
static void swap_end_ok(int exact) { swap_nomark_end(atomic_load(&g_sw_lo), atomic_load(&g_sw_hi), exact); }
static void swap_end(void) {
    unsigned k = atomic_fetch_add(&g_nrecent, 1) % NRECENT;
    atomic_store(&g_recent[k].end, 0); atomic_store(&g_recent[k].lo, atomic_load(&g_sw_lo)); atomic_store(&g_recent[k].hi, atomic_load(&g_sw_hi)); atomic_store(&g_recent[k].end, mono_ns());
    { unsigned h = g_nswhist++ % NHIST; g_swhist[h].lo = atomic_load(&g_sw_lo); g_swhist[h].hi = atomic_load(&g_sw_hi); g_swhist[h].end = mono_ns(); g_swhist[h].by = g_sw_by; }
    atomic_store(&g_sw_hi, 0); atomic_store(&g_sw_lo, 0); atomic_store(&g_sw_owner, 0);
    pthread_mutex_unlock(&g_swmu);
}
// For the crash report: the placed segment holding the address, and the recorded swaps over it (newest first), each with the function that ran it as an offset in this
// library (llvm-addr2line on libnxhost_<title ID>.so names it). Read without locks: the process is ending
#include <dlfcn.h>
static void fault_explain(void *addr) {
    uintptr_t a = (uintptr_t)addr; int k = sg_find(a);
    if (k >= 0 && a < g_sg[k].hi) fprintf(stderr, "[dm] fault placed: segment %#lx-%#lx (%.1f MiB), %d references%s; %d segments\n", (unsigned long)g_sg[k].lo, (unsigned long)g_sg[k].hi,
                                          (g_sg[k].hi - g_sg[k].lo) / 1048576.0, g_sg[k].refs, g_sg[k].fd_alias ? ", exported alias" : "", g_nsg);
    else fprintf(stderr, "[dm] fault placed: in no placed segment (%d segments)\n", g_nsg);
    uint64_t now = mono_ns(); unsigned n = g_nswhist, shown = 0;
    for (unsigned i = 0; i < NHIST && i < n; i++) {
        unsigned h = (n - 1 - i) % NHIST;
        if (a < g_swhist[h].lo || a >= g_swhist[h].hi) continue;
        Dl_info di; uintptr_t off = 0; if (g_swhist[h].by && dladdr(g_swhist[h].by, &di) && di.dli_fbase) off = (uintptr_t)g_swhist[h].by - (uintptr_t)di.dli_fbase;
        fprintf(stderr, "[dm] fault placed: swap %u of the last %u over it: %#lx-%#lx, %.1f s ago, run from libnxhost+%#lx\n", i + 1, n < NHIST ? n : NHIST,
                (unsigned long)g_swhist[h].lo, (unsigned long)g_swhist[h].hi, (now - g_swhist[h].end) / 1e9, (unsigned long)off);
        if (++shown >= 6) break;
    }
    if (!shown) fprintf(stderr, "[dm] fault placed: none of the last %u swaps (of %u) covered it\n", n < NHIST ? n : NHIST, n);
}

// The protection of [lo, hi) page by page as /proc/self/maps has it: runs of one protection, -1 for unmapped. 0 = could not read it.
// The text is generated from the first mapping on, and the process has thousands (the dirty tracker's write protections split the pools' mappings): one read took
// 1-5 ms, which was 75 % of all placement time on the phone (2026-11-03, `placed memory: 2048 placements: … protections read 7525 ms (5691 lines … a read)`), and the
// game's loading threads place hundreds of small pools in one go (231 pools of 7.9 MB took 1,281 ms on DKB's StageScene threads while its main thread waited: a 1.7 s
// frame). The kernel's PROCMAP_QUERY ioctl would answer per address, but SELinux refuses it to apps (EACCES).
// So the text is read once into a snapshot of the guest address space's runs, and a read answers from it while no protection in its range changed since. Changes are
// seen where they are made: this library's mmap, munmap, mprotect and mremap (defined below over the system calls, so every caller in the host binds to them) mark the
// 64 KiB blocks (PBLK_SHIFT) they touch with a new generation after the call. A range any of whose blocks changed after the snapshot began is read again (the whole text,
// once). Nothing else maps into the guest block (it is one reservation the kernel never places other mappings in). A swap (place / unplace) is the one exception: its calls
// and the Vulkan driver's placed map (made and taken down by the driver's own mmap, which this library does not see) leave the range with the protections it had, so the swap
// makes them through sw_* (the system calls, unmarked) and marks its range at its end only when the end state may differ from what a snapshot holds (swap_end_ok).
// Hits (answers from a snapshot that was not read again for them) are checked against the text: the first 16, then every 1,024th; a difference turns the snapshot off for
// the run ([RED], with the range and the first run that differs). DM_VK_MAPS_CACHE=0: the text each time
typedef struct { uintptr_t lo, hi; int prot; } prun;
enum { MAXRUN = 64, MAXRUN_ = MAXRUN, PBLK_SHIFT = 16, PSUB_SHIFT = 12, PSUB_BITS = 16, PSUB_MASK = 0xffff };
static _Atomic uint64_t g_pgen = 1;
static int g_psub;   // immutable after g_pblk is published
static _Atomic(_Atomic uint64_t *) g_pblk; static uintptr_t g_pg_lo, g_pg_hi, g_pgmask;   // generation and dirty bits (one a 4 KiB page) per 64 KiB block (allocated on the first read)
// Per 4 KiB page, what its last change left: the protection the dirty tracker or the game's own memory mapping gave it (0x80 | prot: dm_prot_known), or why that is not known
// (a PK_*; 0 = nothing changed it). A pool in memory the game mapped since the snapshot read the whole text when it was placed, 25 ms with 30,000 maps, under the tracker's
// lock, and the replay thread's protections waited behind it (360 reads in 12 minutes of Ocarina of Time, 2026-12-10)
static _Atomic uint8_t *g_pkn;
enum { PK_MMAP = 1, PK_MUNMAP, PK_MPROTECT, PK_MREMAP, PK_SWAP, PK_N, PK_KNOWN = 0x80 };
// Snapshot reads begun and ended (+1 each: odd while one runs)
static _Atomic uint64_t g_snap_reads;
static uint64_t prot_submask(uintptr_t lo, uintptr_t hi) {
    const uintptr_t mask = ((uintptr_t)1 << PBLK_SHIFT) - 1;
    unsigned first = (lo & mask) >> PSUB_SHIFT, last = ((hi - 1) & mask) >> PSUB_SHIFT;
    return ((UINT64_C(1) << (last + 1)) - 1) ^ ((UINT64_C(1) << first) - 1);
}
static void prot_mark(uintptr_t a, size_t n, int why) {   // async-signal-safe (the dirty tracker unprotects in its fault handler): atomics only
    _Atomic uint64_t *b = atomic_load_explicit(&g_pblk, memory_order_acquire);
    if (!b || !n) return;
    uintptr_t lo = a > g_pg_lo ? a : g_pg_lo, end = (a + n + g_pgmask) & ~g_pgmask, hi = end < g_pg_hi ? end : g_pg_hi;   // (the call rounded its length up to whole pages)
    if (lo >= hi) return;
    if (g_pkn) memset((void *)(g_pkn + ((lo - g_pg_lo) >> PSUB_SHIFT)), why, ((hi - 1 - g_pg_lo) >> PSUB_SHIFT) - ((lo - g_pg_lo) >> PSUB_SHIFT) + 1);
    if (g_psub) {
        // The RMW orders this mark with snapshot start. Same-epoch writers merge their bits.
        uint64_t epoch = atomic_fetch_or_explicit(&g_pgen, 0, memory_order_acq_rel);
        for (uintptr_t x = lo; x < hi;) {
            uintptr_t edge = ((x >> PBLK_SHIFT) + 1) << PBLK_SHIFT;
            uint64_t bits = prot_submask(x, hi < edge ? hi : edge);
            _Atomic uint64_t *entry = &b[(x - g_pg_lo) >> PBLK_SHIFT];
            uint64_t seen = atomic_load_explicit(entry, memory_order_relaxed);
            while ((seen >> PSUB_BITS) <= epoch) {
                uint64_t next = (epoch << PSUB_BITS) | bits;
                if ((seen >> PSUB_BITS) == epoch) next |= seen;
                if (seen == next || atomic_compare_exchange_weak_explicit(entry, &seen, next, memory_order_release, memory_order_relaxed)) break;
            }
            x = edge;
        }
        return;
    }
    uint64_t g = atomic_fetch_add_explicit(&g_pgen, 1, memory_order_acq_rel) + 1;
    for (uintptr_t x = lo; x < hi; x = ((x >> PBLK_SHIFT) + 1) << PBLK_SHIFT) {
        _Atomic uint64_t *e = &b[(x - g_pg_lo) >> PBLK_SHIFT]; uint64_t o = atomic_load_explicit(e, memory_order_relaxed);
        while (o < g && !atomic_compare_exchange_weak_explicit(e, &o, g, memory_order_release, memory_order_relaxed)) {}
    }
}
// The swap's own memory calls (under g_swmu): the system calls without the mark. A failed one (a protection not put back, a range not mapped) sets g_sw_fail, and the swap
// marks its range at its end
static int g_sw_fail;
static long sw_mprotect(uintptr_t a, size_t n, int prot) { long r = syscall(__NR_mprotect, a, n, prot); if (r) g_sw_fail = 1; return r; }
// Anonymous pages over [a, a + n) of the guest block with the block's flags and name (plat_guestmap.h): they merge with their neighbours. Without MAP_NORESERVE the map had
// VM_ACCOUNT and no VM_NORESERVE, so every give-back left a mapping of its own for the process's life
static void *sw_mmap_fixed(uintptr_t a, size_t n) { long r = syscall(__NR_mmap, a, n, PROT_READ | PROT_WRITE, PLAT_GUEST_MAP | MAP_FIXED, -1, 0); if (r == -1 || r != (long)a) { g_sw_fail = 1; return MAP_FAILED; } plat_mem_name_guest((void *)r, n); return (void *)r; }
static int prot_runs_text(uintptr_t lo, uintptr_t hi, prun *out, int max);
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
// Before a swap maps its range again where the driver may have taken it down (unplace; place after a failed placed map): the range is reserved with MAP_FIXED_NOREPLACE,
// which the caller's fixed map then replaces. A free range takes the reservation. An occupied one (EEXIST):
// - freed = the Vulkan memory was freed (unplace): only the driver's reservation may be there, all of the range and PROT_NONE (a driver that keeps the range after an unmap
//   with VK_MEMORY_UNMAP_RESERVE_BIT_EXT). Anything else (a mapping with access, a part unmapped: another thread's mmap(NULL), the driver's or libc's, which this library
//   does not see, given all or part of the hole) is [RED]. The text read costs 1-5 ms, under g_swmu, and a driver that keeps its reservations (Turnip) answers EEXIST
//   on every give-back (some 200 pools at a level's end: up to a second). So the driver is learned (g_resv): when the first RESV_LEARN freed give-backs all find the
//   whole range PROT_NONE, the driver keeps its reservations, no hole can open, and the rest of the run takes the msync shortcut below; a probe that finds the range
//   free (the driver took it down: the Adreno driver), or a [RED] after a free while learning, keeps the text check for the run. Decided once, logged with the reservation's line of the text. The check does not
//   look at the line's name (whether Turnip's reservation is unnamed is not known here; the logged line shows it), so another PROT_NONE mapping filling the whole hole
//   (a scudo or ART reservation) would pass
// - not freed (place's failure path, the remap experiment): the range may still hold the old pages or the driver's map; all of it mapped (msync answers ENOMEM for any
//   unmapped page) is taken as that, a part unmapped is [RED].
// The fixed map then replaces what is there (the guest's range), but not silently. (The window itself stays open, see unplace)
static int maps_line(FILE *f, char *ln, int n, int *err);
static void maps_line_of(uintptr_t a, char *out, int n) {   // the line of the text that holds a, or ""
    out[0] = 0; FILE *f = fopen("/proc/self/maps", "re"); if (!f) return;
    char ln[512]; int err = 0;
    while (maps_line(f, ln, sizeof ln, &err)) { unsigned long x, y; if (sscanf(ln, "%lx-%lx", &x, &y) == 2 && a >= x && a < y) { snprintf(out, (size_t)n, "%s", ln); break; } }
    fclose(f); char *nl = strchr(out, '\n'); if (nl) *nl = 0;
}
enum { RESV_LEARN = 4 };
static int g_resv = -1, g_resv_n;   // the driver after a free: -1 not known yet, 0 takes the range down, 1 keeps its reservation (under g_swmu)
static void sw_hole_check(uintptr_t lo, size_t n, int freed, const char *what) {
    const int freed_in = freed;   // the caller's: the Vulkan memory was freed (freed is cleared below once the driver is known to keep its reservations)
    long r = syscall(__NR_mmap, lo, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (r == (long)lo) {
        if (freed && g_resv < 0) { g_resv = 0; VLOGQ(mem, "placed memory: the driver's vkFreeMemory takes a pool's range down: each give-back checks the range against the text when it finds it occupied"); }
        return;
    }
    if (r != -1) { syscall(__NR_munmap, r, n); return; }   // a kernel before 4.17 took the flag as a hint
    if (freed && g_resv == 1) freed = 0;   // the driver keeps its reservations: no hole after a free
    if (errno != EEXIST || (!freed && !msync((void *)lo, n, MS_ASYNC))) return;
    prun pr[MAXRUN]; int k = prot_runs_text(lo, lo + n, pr, MAXRUN), i = 0;
    while (i < k && pr[i].prot == (freed ? PROT_NONE : pr[i].prot) && pr[i].prot >= 0) i++;   // the first piece that is not the expected mapping
    if (k && i == k) {
        if (freed && g_resv < 0 && k == 1 && ++g_resv_n >= RESV_LEARN) {
            char ln[512]; maps_line_of(lo, ln, sizeof ln); g_resv = 1;
            VLOGQ(mem, "placed memory: the driver keeps a pool's range reserved after vkFreeMemory (%d give-backs; its line: %s): no hole can open, the range is no longer checked against the text", RESV_LEARN, ln);
        }
        return;
    }
    g_sw_fail = 1;
    // An intruder after a free, seen while still learning the driver: the run keeps the text check (a later run of whole-range reservations must not turn it off).
    // Only a give-back after vkFreeMemory whose text read gave the range's pieces (k > 0) counts: the not-freed paths (place's failure path, a give-back whose wait
    // failed, DM_VK_UNPLACE_REMAP) and a failed text read say nothing about what the driver leaves after a free
    if (freed_in && k > 0 && g_resv < 0) {
        g_resv = 0; VLOGQ(mem, "placed memory: another mapping was found in a pool's range after vkFreeMemory while learning the driver: each give-back keeps checking the range against the text");
    }
    static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8)
        VRED("%s %#lx+%#zx: the range is not as the driver left it (another mapping took all or part of it while it was not mapped; first odd piece %#lx-%#lx prot %d, %d pieces): the guest's pages replace it",
             what, (unsigned long)lo, n, i < k ? (unsigned long)pr[i].lo : 0ul, i < k ? (unsigned long)pr[i].hi : 0ul, i < k ? pr[i].prot : -2, k);
}
static void swap_nomark_begin(void) { g_sw_reads = atomic_load(&g_snap_reads); g_sw_fail = 0; }
// exact = the swap knows the range's protections and put them all back. Marked otherwise, when a call failed, or when a snapshot read ran during any part of the swap
// (it may hold the swap's passing read-only state): one began or ended meanwhile (the count moved), or one runs now (odd: it began before the swap and is still reading)
static void swap_nomark_end(uintptr_t lo, uintptr_t hi, int exact) {
    uint64_t r = atomic_load(&g_snap_reads);
    if (!exact || g_sw_fail || r != g_sw_reads || (r & 1)) prot_mark(lo, hi - lo, PK_SWAP);
}
// The memory calls of this library: the system call, then the mark (after it, so a snapshot read meanwhile is older than the mark)
// (A failed MAP_FIXED mmap or MREMAP_FIXED mremap may have unmapped its target already: marked too)
void *mmap(void *a, size_t n, int prot, int fl, int fd, off_t off) {
    long r = syscall(__NR_mmap, a, n, prot, fl, fd, off);
    if (r == -1) { if (fl & MAP_FIXED) prot_mark((uintptr_t)a, n, PK_MMAP); return MAP_FAILED; }
    prot_mark((uintptr_t)r, n, PK_MMAP); return (void *)r;
}
void *mmap64(void *a, size_t n, int prot, int fl, int fd, off64_t off) { return mmap(a, n, prot, fl, fd, (off_t)off); }
int munmap(void *a, size_t n) { long r = syscall(__NR_munmap, a, n); prot_mark((uintptr_t)a, n, PK_MUNMAP); return (int)r; }
int mprotect(void *a, size_t n, int prot) { long r = syscall(__NR_mprotect, a, n, prot); prot_mark((uintptr_t)a, n, PK_MPROTECT); return (int)r; }
// The protection of [a, a + n) is in place, from the dirty tracker (nvn_dirty.c mp, its pages BUSY: no other change of its own to them meanwhile) or the game mapping memory
// (dm_gfx_guest_open). Any other change marks the pages not known again, after its call. A pool the tracker also holds is released before its protections are used
// (nvn_dirty_hold), so neither can hide the other's. Async-signal-safe
void dm_prot_known(uintptr_t a, size_t n, int prot) {
    if (!atomic_load_explicit(&g_pblk, memory_order_acquire) || !g_pkn || !n || a < g_pg_lo || a + n > g_pg_hi) return;
    memset((void *)(g_pkn + ((a - g_pg_lo) >> PSUB_SHIFT)), PK_KNOWN | prot, ((a + n - 1 - g_pg_lo) >> PSUB_SHIFT) - ((a - g_pg_lo) >> PSUB_SHIFT) + 1);
}
void *mremap(void *a, size_t n, size_t nn, int fl, ...) {
    void *to = NULL; if (fl & MREMAP_FIXED) { va_list ap; va_start(ap, fl); to = va_arg(ap, void *); va_end(ap); }
    long r = syscall(__NR_mremap, a, n, nn, fl, to); prot_mark((uintptr_t)a, n, PK_MREMAP);
    if (r == -1) { if (to) prot_mark((uintptr_t)to, nn, PK_MREMAP); return MAP_FAILED; }
    prot_mark((uintptr_t)r, nn, PK_MREMAP); return (void *)r;
}
static int prot_runs_text(uintptr_t lo, uintptr_t hi, prun *out, int max);
static uint64_t g_maps_lines;   // lines of /proc/self/maps read (placement phases, below)
static struct { prun *r; int n, cap; uint64_t gen; int ok, off; } g_snap;   // under g_snapmu
static pthread_mutex_t g_snapmu = PTHREAD_MUTEX_INITIALIZER;
// One line of /proc/self/maps into ln (a line longer than ln: its start, the rest skipped); 0 at the end or on an error (*err)
static int maps_line(FILE *f, char *ln, int n, int *err) {
    if (!fgets(ln, n, f)) { *err = ferror(f) != 0; return 0; }
    if (!strchr(ln, '\n')) { int c; while ((c = getc(f)) != EOF && c != '\n') {} if (ferror(f)) { *err = 1; return 0; } }
    return 1;
}
static int maps_range(const char *line, prun *range) {
    char *end;
    unsigned long lo = strtoul(line, &end, 16);
    if (end == line || *end != '-') return 0;
    const char *upper = end + 1;
    unsigned long hi = strtoul(upper, &end, 16);
    if (end == upper || *end != ' ') return 0;
    end += strspn(end, " \t");
    if (!end[0] || !end[1] || !end[2]) return 0;
    int prot = (end[0] == 'r' ? PROT_READ : 0) | (end[1] == 'w' ? PROT_WRITE : 0) | (end[2] == 'x' ? PROT_EXEC : 0);
    *range = (prun){lo, hi, prot};
    return 1;
}
static int snap_read(void) {   // the guest block's runs from the text; caller holds g_snapmu. 0 = no snapshot (none is used until a read succeeds)
    g_snap.ok = 0;
    if (!atomic_load(&g_pblk)) {
        uint8_t *gb; size_t gs; void svc_guest_range(uint8_t **base, size_t *size); svc_guest_range(&gb, &gs);
        if (!gb || !gs) return 0;
        g_pg_lo = (uintptr_t)gb & ~(((uintptr_t)1 << PBLK_SHIFT) - 1); g_pg_hi = (uintptr_t)gb + gs; g_pgmask = (uintptr_t)getpagesize() - 1;
        _Atomic uint64_t *b = calloc(((g_pg_hi - g_pg_lo) >> PBLK_SHIFT) + 1, sizeof *b); if (!b) return 0;
        g_psub = VKA_ENV("DM_VK_MAPS_SUBBLOCK",
            V.driver_id == VK_DRIVER_ID_MESA_TURNIP && !strcmp(DM_GAME_ID, "0400486024DEC000")) != 0;
        if (g_psub && VKA_ENV("DM_VK_MAPS_KNOWN", 1)) g_pkn = calloc((g_pg_hi - g_pg_lo) >> PSUB_SHIFT, 1);
        atomic_store_explicit(&g_pblk, b, memory_order_release);
    }
    atomic_fetch_add(&g_snap_reads, 1);
    uint64_t g0 = g_psub ? atomic_fetch_add_explicit(&g_pgen, 1, memory_order_acq_rel)
                        : atomic_load_explicit(&g_pgen, memory_order_acquire);
    FILE *f = fopen("/proc/self/maps", "re"); if (!f) { atomic_fetch_add(&g_snap_reads, 1); return 0; }
    char ln[512]; int err = 0, ok = 1; g_snap.n = 0;
    while (maps_line(f, ln, sizeof ln, &err)) {
        prun range;
        if (!maps_range(ln, &range) || range.hi <= g_pg_lo) continue;
        uintptr_t a = range.lo, b = range.hi;
        if (a >= g_pg_hi) break;
        int p = range.prot;
        if (g_snap.n && g_snap.r[g_snap.n - 1].prot == p && g_snap.r[g_snap.n - 1].hi == a) { g_snap.r[g_snap.n - 1].hi = b; continue; }
        if (g_snap.n == g_snap.cap) { int nc = g_snap.cap ? 2 * g_snap.cap : 4096; prun *nr = realloc(g_snap.r, (size_t)nc * sizeof *nr); if (!nr) { ok = 0; break; } g_snap.r = nr; g_snap.cap = nc; }
        g_snap.r[g_snap.n++] = (prun){a, b, p};
    }
    fclose(f);
    atomic_fetch_add(&g_snap_reads, 1);
    if (!ok || err) { g_snap.n = 0; return 0; }   // a truncated snapshot would answer "unmapped" for the rest (and the copy would zero those bytes)
    // Marks run after the mapping syscall. The new epoch distinguishes marks after this read began.
    // With per-operation generations, only marks that took their number after g0 can invalidate the read.
    g_snap.gen = g0 + 1; g_snap.ok = 1;
    return 1;
}
static int snap_valid(uintptr_t lo, uintptr_t hi) {
    _Atomic uint64_t *b = atomic_load_explicit(&g_pblk, memory_order_acquire);
    if (!g_snap.ok || !b || lo < g_pg_lo || hi > g_pg_hi) return 0;
    for (uintptr_t x = lo; x < hi;) {
        uintptr_t edge = ((x >> PBLK_SHIFT) + 1) << PBLK_SHIFT;
        uint64_t seen = atomic_load_explicit(&b[(x - g_pg_lo) >> PBLK_SHIFT], memory_order_acquire);
        if (!g_psub) {
            if (seen >= g_snap.gen) return 0;
        } else if ((seen >> PSUB_BITS) >= g_snap.gen) {
            if ((seen & PSUB_MASK) & prot_submask(x, hi < edge ? hi : edge)) return 0;
        }
        x = edge;
    }
    return 1;
}
static int snap_runs(uintptr_t lo, uintptr_t hi, prun *out, int max) {   // [lo, hi) from the snapshot; 0 = more than max runs
    int a = 0, z = g_snap.n;   // the first run ending after lo
    while (a < z) { int m = (a + z) / 2; if (g_snap.r[m].hi <= lo) a = m + 1; else z = m; }
    int n = 0; uintptr_t at = lo;
    for (int i = a; i < g_snap.n && at < hi; i++) {
        const prun *r = &g_snap.r[i]; if (r->lo >= hi) break;
        if (r->lo > at) { if (n == max) return 0; out[n++] = (prun){at, r->lo, -1}; at = r->lo; }
        uintptr_t e = r->hi < hi ? r->hi : hi;
        if (n && out[n - 1].prot == r->prot && out[n - 1].hi == at) out[n - 1].hi = e; else { if (n == max) return 0; out[n++] = (prun){at, e, r->prot}; }
        at = e;
    }
    if (at < hi) { if (n == max) return 0; out[n++] = (prun){at, hi, -1}; }
    return n;
}
// [lo, hi) where the snapshot is out of date: a page changed since it has the protection dm_prot_known was told, the others the snapshot's. 0 = another call changed
// one of them (*why: its PK_*), or more than max runs
static int snap_runs_known(uintptr_t lo, uintptr_t hi, prun *out, int max, int *why) {
    _Atomic uint64_t *b = atomic_load_explicit(&g_pblk, memory_order_acquire); *why = 0;
    if (!g_snap.ok || !b || !g_pkn || lo < g_pg_lo || hi > g_pg_hi || ((lo | hi) & (((uintptr_t)1 << PSUB_SHIFT) - 1))) return 0;
    int a = 0, z = g_snap.n, n = 0;
    while (a < z) { int m = (a + z) / 2; if (g_snap.r[m].hi <= lo) a = m + 1; else z = m; }
    for (uintptr_t x = lo; x < hi; x += (uintptr_t)1 << PSUB_SHIFT) {
        uint64_t seen = atomic_load_explicit(&b[(x - g_pg_lo) >> PBLK_SHIFT], memory_order_acquire); int p;
        if ((seen >> PSUB_BITS) >= g_snap.gen && (seen >> ((x >> PSUB_SHIFT) & (PSUB_BITS - 1)) & 1)) {
            uint8_t k = atomic_load_explicit(&g_pkn[(x - g_pg_lo) >> PSUB_SHIFT], memory_order_acquire);
            if (!(k & PK_KNOWN)) { *why = k < PK_N ? k : 0; return 0; }
            p = k & ~PK_KNOWN;
        } else {
            while (a < g_snap.n && g_snap.r[a].hi <= x) a++;
            p = a < g_snap.n && g_snap.r[a].lo <= x ? g_snap.r[a].prot : -1;
        }
        if (n && out[n - 1].prot == p) out[n - 1].hi = x + ((uintptr_t)1 << PSUB_SHIFT);
        else { if (n == max) return 0; out[n++] = (prun){x, x + ((uintptr_t)1 << PSUB_SHIFT), p}; }
    }
    return n;
}
static uint64_t g_snap_nread, g_snap_why[PK_N];   // reads of the text, and why (a PK_*); under g_snapmu
static int snap_refresh(int why) {   // the snapshot, read again: 1 if it was. Caller holds g_snapmu
    static int nfail;
    g_snap_why[why]++;
    if (snap_read()) { g_snap_nread++; nfail = 0; return 1; }
    if (++nfail >= 8) { g_snap.off = 1; VRED("placed memory: the protections snapshot could not be read 8 times in a row: read from the text from now on"); }   // (else every answer reads the text twice)
    return 0;
}
static int prot_runs(uintptr_t lo, uintptr_t hi, prun *out, int max) {
    if (!VKA_ENV("DM_VK_MAPS_CACHE", 1)) return prot_runs_text(lo, hi, out, max);
    pthread_mutex_lock(&g_snapmu);
    static uint64_t nuse, nhit, nknown;
    if (g_snap.off) { pthread_mutex_unlock(&g_snapmu); return prot_runs_text(lo, hi, out, max); }
    int hit = 1, why = 0, n = 0;
    const int known = !snap_valid(lo, hi) && (n = snap_runs_known(lo, hi, out, max, &why)) > 0;
    if (known) nknown++;
    else if (!snap_valid(lo, hi)) {
        if (!snap_refresh(why) || !snap_valid(lo, hi)) { pthread_mutex_unlock(&g_snapmu); return prot_runs_text(lo, hi, out, max); }
        hit = 0;
    }
    if (!known) n = snap_runs(lo, hi, out, max);
    nuse++;
    // The check against the text, on hits only (a fresh read cannot be stale): the first 16 (and the first 16 with known changes), then every 8,192nd (each reads the whole text, 8-25 ms). A difference is looked at up to 3 more times, 50 us apart:
    // another thread's call can be in the text before its mark (nvn_dirty's mprotect, then prot_mark); a later look finds it marked (snap_valid fails), which is no fault
    if (hit && (++nhit <= 16 || (known && (nknown <= 16 || VKA_ENV("DM_VK_MAPS_KNOWN", 1) == 2)) || !(nhit & 8191))) {
        prun o2[MAXRUN_]; int n2 = 0, d = 0, differs = 0;
        for (int pass = 0; pass < 4; pass++) {
            if (pass) { struct timespec ts = {0, 50000}; nanosleep(&ts, NULL); if (known && !(n = snap_runs_known(lo, hi, out, max, &why))) { n2 = 0; break; } }
            n2 = prot_runs_text(lo, hi, o2, MAXRUN_);
            d = 0; while (d < n && d < n2 && out[d].lo == o2[d].lo && out[d].hi == o2[d].hi && out[d].prot == o2[d].prot) d++;   // the first run that differs (by field: prun has padding)
            differs = n2 && (d < n || d < n2);
            if (!differs || (!known && !snap_valid(lo, hi))) break;
        }
        if (n == 0 || (differs && !known && !snap_valid(lo, hi))) { n2 = n2 ? n2 : prot_runs_text(lo, hi, o2, MAXRUN_); memcpy(out, o2, (size_t)n2 * sizeof *out); n = n2; }   // changed meanwhile: the text's answer
        else if (differs) {
            g_snap.off = 1;
            VRED("placed memory: the protections snapshot of %#lx-%#lx (%d runs) differs from /proc/self/maps (%d runs) from run %d on: snapshot %#lx-%#lx prot %d, text %#lx-%#lx prot %d; read from the text from now on",
                 (unsigned long)lo, (unsigned long)hi, n, n2, d, d < n ? (unsigned long)out[d].lo : 0ul, d < n ? (unsigned long)out[d].hi : 0ul, d < n ? out[d].prot : -2,
                 d < n2 ? (unsigned long)o2[d].lo : 0ul, d < n2 ? (unsigned long)o2[d].hi : 0ul, d < n2 ? o2[d].prot : -2);
            memcpy(out, o2, (size_t)n2 * sizeof *out); n = n2;
        }
    }
    if (nuse == 64 || !(nuse & 4095)) VLOGQ(mem, "placed memory: protections from the snapshot, %llu reads of the text for %llu answers (%llu hits, %llu with known changes; read after another's mmap %llu, munmap %llu, mprotect %llu, mremap %llu, swap %llu, not known %llu)",
                                             (unsigned long long)g_snap_nread, (unsigned long long)nuse, (unsigned long long)nhit, (unsigned long long)nknown, (unsigned long long)g_snap_why[PK_MMAP], (unsigned long long)g_snap_why[PK_MUNMAP],
                                             (unsigned long long)g_snap_why[PK_MPROTECT], (unsigned long long)g_snap_why[PK_MREMAP], (unsigned long long)g_snap_why[PK_SWAP], (unsigned long long)g_snap_why[0]);
    pthread_mutex_unlock(&g_snapmu);
    return n;
}
// Before a swap takes the tracker's lock (nvn_dirty_hold): a text read its protections need is made here, outside that lock. What the hold itself releases is known after it.
// No check against the text here: outside the lock the tracker may change the range at any time, and a difference would turn the snapshot off
static void prot_warm(uintptr_t lo, uintptr_t hi) {
    prun r[MAXRUN]; int why;
    if (!VKA_ENV("DM_VK_MAPS_CACHE", 1)) return;
    pthread_mutex_lock(&g_snapmu);
    if (!g_snap.off && !snap_valid(lo, hi) && !snap_runs_known(lo, hi, r, MAXRUN, &why)) snap_refresh(why);
    pthread_mutex_unlock(&g_snapmu);
}
static int prot_runs_text(uintptr_t lo, uintptr_t hi, prun *out, int max) {
    FILE *f = fopen("/proc/self/maps", "re"); if (!f) return 0;
    char ln[512]; int n = 0, err = 0; uintptr_t at = lo;
    while (at < hi && maps_line(f, ln, sizeof ln, &err)) {
        g_maps_lines++;
        prun range;
        if (!maps_range(ln, &range) || range.hi <= at) continue;
        uintptr_t a = range.lo, b = range.hi;
        if (a >= hi) break;
        if (a > at) { if (n == max) break; out[n++] = (prun){at, a, -1}; at = a; }
        int p = range.prot;
        uintptr_t e = b < hi ? b : hi;
        if (n && out[n - 1].prot == p && out[n - 1].hi == at) out[n - 1].hi = e; else { if (n == max) break; out[n++] = (prun){at, e, p}; }
        at = e;
    }
    fclose(f);
    if (err) return 0;
    if (at < hi && n < max) out[n++] = (prun){at, hi, -1};
    return at >= hi || (n && out[n - 1].hi == hi) ? n : 0;
}

// The swap's protection changes (sw_mprotect: unmarked, failures noted). A swap maps its whole range read-write, so it leaves the range as a snapshot has it only when every
// run was mapped (no -1 run, which the new map fills) and the runs were read at all (prot_known)
static void prot_apply(const prun *r, int n) { for (int i = 0; i < n; i++) if (r[i].prot >= 0 && r[i].prot != (PROT_READ | PROT_WRITE)) sw_mprotect(r[i].lo, r[i].hi - r[i].lo, r[i].prot); }
static void prot_readonly(const prun *r, int n) { for (int i = 0; i < n; i++) if (r[i].prot >= 0 && (r[i].prot & PROT_WRITE)) sw_mprotect(r[i].lo, r[i].hi - r[i].lo, r[i].prot & ~PROT_WRITE); }
// Place and unplace read the runs before swap_begin and put them back at the end, so a protection the dirty tracker (nvn_dirty.c) changed in the range in between would be
// undone (a page it unprotected made read-only again: state NONE, read-only, a writer spins; one it protected made writable: its writes missed). Placing, the tracker is
// held over the range (nvn_dirty_hold: its protected pages released, none protected until the swap ends), since a pool is placed when the GPU first gets an address in it
// (mtl_pool_need), and its textures may be tracked by then. Unplace swaps only segments no pool references, and hle_nvn.c removes a pool's tracked range before
// mtl_pool_del (unplace waits for fences, so it may not hold the tracker: the replay thread protects pages). Open (narrow): vka_mem_release over a live pool (a game
// error, [RED] there) and the guest's permission SVCs on pool memory
static int prot_known(prun *r, int *n, uintptr_t lo, uintptr_t hi) {   // 1 = the runs were read and all are mapped; with none read, [lo, hi) read-write is assumed (0)
    if (!*n) { r[0] = (prun){lo, hi, PROT_READ | PROT_WRITE}; *n = 1; return 0; }
    for (int i = 0; i < *n; i++) if (r[i].prot < 0) return 0;
    return 1;
}

// ---------- Placing and giving back ----------
static VkBuffer seg_buffer(VkDeviceSize n) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                 VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | (V.bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
    VkBuffer b = VK_NULL_HANDLE; VkResult r = vk.vkCreateBuffer(V.dev, &bi, NULL, &b);
    return r ? VK_NULL_HANDLE : b;
}
static void unmap_placed(VkDeviceMemory m) { VkMemoryUnmapInfoKHR ui = {VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .flags = V.unmap_reserve ? VK_MEMORY_UNMAP_RESERVE_BIT_EXT : 0, .memory = m}; vk.vkUnmapMemory2KHR(V.dev, &ui); }
// Diagnostic for the maps outside the guest block (issue #265: on Qualcomm's driver its /dev/kgsl maps there grew to 16,700, about what placed memory holds in bytes,
// several times its segments in count): whether the driver keeps the CPU map of a memory (the one a placement or a join copies through, made where the driver likes)
// after vkUnmapMemory. Its first page still mapped (msync answers 0, ENOMEM when nothing is mapped there) counts as kept. Counted, never changed: a map the driver keeps
// is the driver's to reuse. Reported in the maps thread's line ("CPU maps kept after vkUnmapMemory K of N")
static _Atomic uint64_t g_um_n, g_um_kept;
static void unmap_note(const void *p) { if (!p) return; atomic_fetch_add(&g_um_n, 1); if (!msync((void *)((uintptr_t)p & ~(uintptr_t)4095), 4096, MS_ASYNC)) atomic_fetch_add(&g_um_kept, 1); }
static void copy_readable(uint8_t *to, uintptr_t lo, const prun *r, int n) {   // the readable runs of [lo, ...) into to; the rest zero
    for (int i = 0; i < n; i++) { uint8_t *d = to + (r[i].lo - lo); size_t k = r[i].hi - r[i].lo; if (r[i].prot >= 0 && (r[i].prot & PROT_READ)) memcpy(d, (const void *)r[i].lo, k); else memset(d, 0, k); }
}

// Every page of a new placed map is faulted in at once, while the map is still one mapping. The Adreno 840's kernel driver (kgsl) fills a page of its mapping on the first
// touch, and in a mapping that mprotect has split it takes the page at the touch's distance from the start of that piece, not from the start of the allocation: after the dirty
// tracker had write-protected a texture's pages (nvn_dirty.c; each protection splits the mapping), the first touch of a page past such a split read and wrote the allocation's
// first pages instead of its own. The game's writes went to the wrong memory, the GPU read zeros where the CPU had written, and the CPU read another texture's bytes: Donkey Kong
// Bananza's textures uploaded with blocks of other textures (ASTC 5x4 storage holding 8x8 blocks, which the Adreno decodes to NaN: black cores with white bloom on lamps, rocks
// and signs; magenta and wrong colours elsewhere). A page already in the page table keeps its page through any split, so none is left to be filled later (measured with
// DM_VK_NANSCAN's placed memory test, vka_tex.c ptest). The driver's memory is committed when allocated, so this commits nothing more
// No log line here: it runs inside the swap, with the dirty tracker held (nvn_dirty_hold), and a log line takes stderr's lock, which another thread may hold while it waits
// for the tracker: the game thread's frame statistics hold it while their arguments are read (the texture counts wait for the replay's texture lock), and the replay thread
// holds that lock while it waits for the tracker (nvn_dirty_protect). Pokemon Pokopia stopped there, every thread and the log with it. prefault_line logs after the swap
static uint64_t g_pf_ns, g_pf_bytes; static int g_pf_nlog, g_pf_refused;
static void prefault_line(void) {
    static int nr; if (g_pf_refused && !nr++) VLOGQ(mem, "placed memory: MADV_POPULATE_READ refused (errno %d): pages touched one by one", g_pf_refused);
    if (g_pf_nlog < 4 || !(g_pf_nlog & 255)) VLOGQ(mem, "placed memory: %.1f MiB faulted in so far, %.1f ms", g_pf_bytes / 1048576.0, g_pf_ns / 1e6); }   // (caller holds g_pl)
static void prefault(uintptr_t lo, uintptr_t hi) {
    uint64_t t0 = mono_ns();
#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif
    if (madvise((void *)lo, hi - lo, MADV_POPULATE_READ)) { g_pf_refused = errno ? errno : -1;
        for (uintptr_t a = lo; a < hi; a += 4096) (void)*(volatile const uint8_t *)a; }
    g_pf_ns += mono_ns() - t0; g_pf_bytes += hi - lo; g_pf_nlog++;
}

// The exported alias's GPU coherence, once at the first exported-alias placement (logged): vka_fd_probe checks only that the CPU sees the same bytes through the driver's
// map and the host's alias. Here the GPU fills a 64 KiB exported buffer and the CPU reads it through an alias, then the CPU writes through the alias and the GPU copies
// it into a host-visible buffer of the guest kind. A count under 16384 on either side means the alias does not see the GPU's writes (or the GPU the CPU's) without more:
// Kirby and the Forgotten Land on the Adreno 740's system driver never builds its title background (954 pipelines and 11 compute on Turnip at the title, 140 and 0
// there), as if a value the GPU writes and the game polls for never arrives (2026-11-13; open)
static void fd_alias_gpu_probe(void) {
    static int done; if (done) return; done = 1;
    const size_t n = 65536, nw = n / 4; vka_fd_memory ex; VkResult r = vka_fd_create(&vk, V.pd, V.dev, &V.memp, n, V.bda, V.vw_mask, UINT32_MAX, &ex);
    if (r) { VLOG("exported alias GPU probe: no allocation (%d)", r); return; }
    volatile uint32_t *al = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, ex.fd, 0);
    VkBuffer sb = VK_NULL_HANDLE; VkDeviceMemory sm = VK_NULL_HANDLE; volatile uint32_t *sp = NULL; VkCommandPool cp = VK_NULL_HANDLE; VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fe = VK_NULL_HANDLE;
    int gpu_seen = -1, drv_seen = -1, cpu_seen = -1;
    if (al == MAP_FAILED) { VLOG("exported alias GPU probe: alias mmap failed (errno %d)", errno); vka_fd_destroy(&vk, V.dev, &ex); return; }
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    r = vk.vkCreateBuffer(V.dev, &bi, NULL, &sb);
    VkMemoryRequirements mr = {0}; if (!r) vk.vkGetBufferMemoryRequirements(V.dev, sb, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (!r && t == UINT32_MAX) r = VK_ERROR_FEATURE_NOT_PRESENT;
    if (!r) r = vk.vkAllocateMemory(V.dev, &ai, NULL, &sm);
    if (!r) r = vk.vkBindBufferMemory(V.dev, sb, sm, 0);
    void *spv = NULL; if (!r) r = vk.vkMapMemory(V.dev, sm, 0, VK_WHOLE_SIZE, 0, &spv); sp = spv;
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = V.qf};
    if (!r) r = vk.vkCreateCommandPool(V.dev, &pi, NULL, &cp);
    VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (!r) r = vk.vkAllocateCommandBuffers(V.dev, &ca, &cb);
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!r) r = vk.vkCreateFence(V.dev, &fi, NULL, &fe);
    for (int pass = 0; pass < 2 && !r; pass++) {   // 0: the GPU fills, the CPU reads through the alias; 1: the CPU writes through the alias, the GPU copies
        if (pass == 0) for (size_t i = 0; i < nw; i++) al[i] = 0;
        else for (size_t i = 0; i < nw; i++) { al[i] = (uint32_t)i ^ 0x3c3c5a5au; sp[i] = 0; }
        VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vk.vkResetCommandBuffer(cb, 0); vk.vkBeginCommandBuffer(cb, &cbi);
        if (pass == 0) vk.vkCmdFillBuffer(cb, ex.buf, 0, n, 0xa5a5a5a5u);
        else { VkBufferCopy c = {0, 0, n}; vk.vkCmdCopyBuffer(cb, ex.buf, sb, 1, &c); }
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        vk.vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        vk.vkResetFences(V.dev, 1, &fe);
        pthread_mutex_lock(&V.qmu); r = vk.vkQueueSubmit(V.q, 1, &si, fe); pthread_mutex_unlock(&V.qmu);
        if (!r) r = vk.vkWaitForFences(V.dev, 1, &fe, VK_TRUE, 2000000000ull);
        if (r) break;
        if (pass == 0) { gpu_seen = drv_seen = 0; const volatile uint32_t *dm = ex.mapped; for (size_t i = 0; i < nw; i++) { gpu_seen += al[i] == 0xa5a5a5a5u; drv_seen += dm[i] == 0xa5a5a5a5u; } }
        else { cpu_seen = 0; for (size_t i = 0; i < nw; i++) cpu_seen += sp[i] == ((uint32_t)i ^ 0x3c3c5a5au); }
    }
    if (r) VLOG("exported alias GPU probe: failed (%d)", r);
    else if (gpu_seen == (int)nw && cpu_seen == (int)nw) VLOGQ(mem, "exported alias GPU probe: coherent both ways (the GPU's writes seen through the alias, the CPU's through the alias seen by the GPU; %zu words)", nw);
    else VRED("exported alias GPU probe: NOT coherent: the GPU's writes seen through the alias in %d of %zu words (through the driver's own map %d), the CPU's writes through the alias seen by the GPU in %d",
              gpu_seen, nw, drv_seen, cpu_seen);
    if (fe) vk.vkDestroyFence(V.dev, fe, NULL);
    if (sb) vk.vkDestroyBuffer(V.dev, sb, NULL);
    if (sm) vk.vkFreeMemory(V.dev, sm, NULL);
    munmap((void *)al, n); vka_fd_destroy(&vk, V.dev, &ex);   // (the pool and its command buffer stay: one of each for the run)
}
// Place [lo, hi) (no segment overlaps it; caller holds g_pl, and g_rw for writing only under DM_VK_MEM_LOCK_WHOLE). 1 = placed, 0 = failed with the range as it was; *grow = the size the driver wants when it is larger than the range
// Where a placement's time goes (logged every 256 placements): buffer and allocation, the protections read, the copy, the maps, the prefault, the protections put back
static uint64_t g_ph[6], g_ph_n;
static __thread uint64_t t_place_bytes, t_pend_ns;   // this thread's bytes placed and time in pend_wait (mtl_pool_add's attribution: other threads place while it waits)
#ifdef NX_VK_MALI
// Cherry Mali flavor: a driver without placed maps or an fd alias (Mali) cannot give the GPU the game's own pages, so each pool range gets a host-visible buffer of its own,
// a shadow: the guest pages are never remapped here. Guest -> shadow: at each submission, the pages the dirty tracker saw written since the last copy (vka_mali_to_gpu).
// Shadow -> guest: a GPU write's range once its submission is done (vka_mali_from_gpu, from the GPU write list of vka_tex.c). HOST_CACHED memory
// (DM_VK_MALI_HOST_CACHED=1) makes the CPU's reads back fast; it is flushed and invalidated by hand when it is not coherent
static void shadow_range(const seg_t *s, VkDeviceSize off, VkDeviceSize n, int flush) {
    if (!s->cached) return;
    VkDeviceSize atom = V.props.limits.nonCoherentAtomSize; if (atom < 1 || (atom & (atom - 1))) atom = 256;
    VkDeviceSize a = off & ~(atom - 1), e = (off + n + atom - 1) & ~(atom - 1);
    VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = s->mem, .offset = a, .size = e >= (VkDeviceSize)(s->hi - s->lo) ? VK_WHOLE_SIZE : e - a};
    static PFN_vkFlushMappedMemoryRanges fl; static PFN_vkInvalidateMappedMemoryRanges inv;   // (not in the function table: only this path uses them)
    if (!fl) { inv = (PFN_vkInvalidateMappedMemoryRanges)vk.vkGetDeviceProcAddr(V.dev, "vkInvalidateMappedMemoryRanges"); fl = (PFN_vkFlushMappedMemoryRanges)vk.vkGetDeviceProcAddr(V.dev, "vkFlushMappedMemoryRanges"); }
    if (flush && fl) fl(V.dev, 1, &mr); else if (!flush && inv) inv(V.dev, 1, &mr);
}
static int place_shadow(uintptr_t lo, uintptr_t hi) {
    VkDeviceSize n = hi - lo; seg_t s = {lo, hi, .refs = 1}; VkResult r;
    if (!(s.buf = seg_buffer(n))) { VRED("pool memory %#lx+%#llx: shadow buffer: vkCreateBuffer failed", (unsigned long)lo, (unsigned long long)n); return 0; }
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, s.buf, &mr);
    int want_cached = VKA_ENV("DM_VK_MALI_HOST_CACHED", 0) != 0; uint32_t mt = UINT32_MAX, mtc = UINT32_MAX;
    const VkMemoryPropertyFlags HV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, HC = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, CA = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    for (uint32_t i = 0; i < V.memp.memoryTypeCount; i++) {
        if (!(mr.memoryTypeBits >> i & 1)) continue;
        VkMemoryPropertyFlags f = V.memp.memoryTypes[i].propertyFlags;
        if (mtc == UINT32_MAX && (f & (HV | CA)) == (HV | CA)) mtc = i;
        if (mt == UINT32_MAX && (f & (HV | HC)) == (HV | HC)) mt = i;
    }
    if (want_cached && mtc != UINT32_MAX) { mt = mtc; s.cached = !(V.memp.memoryTypes[mt].propertyFlags & HC); }
    if (mt == UINT32_MAX) { VRED("pool memory %#lx+%#llx: shadow buffer: no host-visible coherent memory type (types %#x)", (unsigned long)lo, (unsigned long long)n, mr.memoryTypeBits); vk.vkDestroyBuffer(V.dev, s.buf, NULL); return 0; }
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = V.bda ? &af : NULL, .allocationSize = mr.size, .memoryTypeIndex = mt};
    if ((r = vk.vkAllocateMemory(V.dev, &ai, NULL, &s.mem))) { VRED("pool memory %#lx+%#llx: shadow buffer: vkAllocateMemory %d (%.2f GiB so far)", (unsigned long)lo, (unsigned long long)n, r, g_placed_bytes / 1073741824.0); vk.vkDestroyBuffer(V.dev, s.buf, NULL); return 0; }
    vk.vkBindBufferMemory(V.dev, s.buf, s.mem, 0);
    void *p = NULL;
    if ((r = vk.vkMapMemory(V.dev, s.mem, 0, VK_WHOLE_SIZE, 0, &p)) || !p) { VRED("pool memory %#lx+%#llx: shadow buffer: vkMapMemory %d", (unsigned long)lo, (unsigned long long)n, r); vk.vkDestroyBuffer(V.dev, s.buf, NULL); vk.vkFreeMemory(V.dev, s.mem, NULL); return 0; }
    s.shadow = p; s.span = nvn_dirty_span((const void *)lo, n);
    s.stamp = nvn_dirty_now();
    if (s.span) nvn_dirty_protect((const void *)lo, n);   // writes from here on fault and are copied at the next submission
    dm_guest_read_mapped(p, lo, n);
    shadow_range(&s, 0, n, 1);
    if (V.bda) { VkBufferDeviceAddressInfo bai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = s.buf}; s.bda = vk.vkGetBufferDeviceAddress(V.dev, &bai); }
    if (!lock_whole()) pthread_rwlock_wrlock(&g_rw);
    sg_insert(&s);
    g_placed_bytes += n; if (g_placed_bytes > g_placed_peak) g_placed_peak = g_placed_bytes; t_place_bytes += n;
    if (!lock_whole()) pthread_rwlock_unlock(&g_rw);
    static _Atomic int nl; if (atomic_fetch_add(&nl, 1) < 4) VLOG("pool memory %#lx+%#llx: shadow buffer (memory type %u, %s%s)", (unsigned long)lo, (unsigned long long)n, mt, s.cached ? "cached" : "coherent", s.span ? "" : ", not tracked: copied whole at each submission");
    vka_mem_grew(n);
    return 1;
}
void vka_mali_to_gpu(void) {
    if (!VKA_MALI_ON) return;
    uint64_t now = nvn_dirty_now(), bytes = 0;
    pthread_rwlock_rdlock(&g_rw);
    for (int i = 0; i < g_nsg; i++) {
        seg_t *s = &g_sg[i]; if (!s->shadow) continue;
        size_t n = s->hi - s->lo, a = 0, b = n;
        if (s->span && !nvn_dirty_bounds_since(s->span, (const void *)s->lo, n, s->stamp, &a, &b)) continue;
        if (b > n) b = n;
        if (a >= b) continue;
        s->stamp = now;
        if (s->span) nvn_dirty_protect((const void *)(s->lo + a), b - a);   // (protected before the copy: a write during it faults and is copied next time)
        dm_guest_read_mapped(s->shadow + a, s->lo + a, b - a);
        shadow_range(s, a, b - a, 1);
        bytes += b - a;
    }
    pthread_rwlock_unlock(&g_rw);
    static uint64_t tot, nsub; tot += bytes; if (!(++nsub & 1023)) VLOG("pool shadow buffers: %llu submissions, %.1f MB copied to the GPU", (unsigned long long)nsub, tot / 1048576.0);
}
void vka_mali_from_gpu(uint64_t addr, uint64_t n) {
    if (!VKA_MALI_ON || !n) return;
    pthread_rwlock_rdlock(&g_rw);
    for (int i = 0; i < g_nsg; i++) {
        seg_t *s = &g_sg[i]; if (!s->shadow || s->hi <= addr || s->lo >= addr + n) continue;
        uint64_t lo = addr > s->lo ? addr : s->lo, hi = addr + n < s->hi ? addr + n : s->hi;
        shadow_range(s, lo - s->lo, hi - lo, 0);
        memcpy((void *)(uintptr_t)lo, s->shadow + (lo - s->lo), hi - lo);   // (a protected page faults once here: the tracker marks it, so the next to_gpu copies the same bytes back)
    }
    pthread_rwlock_unlock(&g_rw);
}
#else
void vka_mali_to_gpu(void) {}
void vka_mali_from_gpu(uint64_t addr, uint64_t n) { (void)addr; (void)n; }
#endif
// 350: NVN physical pools (NVN_MEMORY_POOL_FLAGS_PHYSICAL) exist to back virtual pools, whose ranges across two of them the buffer windows bind into sparse buffers (vka_vwin_run).
// A driver whose sparse buffers take no memory type with the guest type's flags (Qualcomm 891.14 on the Adreno 830: sparse type 5 is DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT,
// guest memory type 6 adds HOST_CACHED) gets V.vw_type, the sparse-capable host-visible type, for those pools alone: the game asked NVN for GPU-side storage there, and the CPU
// keeps cached memory everywhere else. hle_nvn.c registers the physical pools before they are placed (vka_mem_phys_pool)
enum { PHYS_MAX = 4096 };
static struct { uintptr_t lo, hi; } g_phys[PHYS_MAX]; static int g_nphys; static pthread_mutex_t g_physmu = PTHREAD_MUTEX_INITIALIZER;
void vka_mem_phys_pool(const void *mem, uint64_t size, int add) {
    if (!mem || !size) return;
    pthread_mutex_lock(&g_physmu);
    uintptr_t lo = (uintptr_t)mem, hi = lo + size;
    if (add) { if (g_nphys < PHYS_MAX) { g_phys[g_nphys].lo = lo; g_phys[g_nphys].hi = hi; g_nphys++; } else VRED_ONCE("physical pools: more than %d registered: later ones take the guest memory type", PHYS_MAX); }
    else for (int i = 0; i < g_nphys; i++) if (g_phys[i].lo == lo && g_phys[i].hi == hi) { g_phys[i] = g_phys[--g_nphys]; break; }
    pthread_mutex_unlock(&g_physmu);
}
static int in_phys(uintptr_t lo, uintptr_t hi) {
    pthread_mutex_lock(&g_physmu);
    for (int i = 0; i < g_nphys && lo < hi; i++) if (lo >= g_phys[i].lo && lo < g_phys[i].hi) { lo = g_phys[i].hi; i = -1; }   // (parts joined over neighbouring physical pools count too)
    pthread_mutex_unlock(&g_physmu); return lo >= hi;
}
int vka_mem_in_phys(uint64_t lo, uint64_t hi) {   // [lo, hi) meets an NVN physical pool (vka_tex.c sp_gpu_landed)
    int r = 0; pthread_mutex_lock(&g_physmu);
    for (int i = 0; i < g_nphys && !r; i++) r = lo < g_phys[i].hi && hi > g_phys[i].lo;
    pthread_mutex_unlock(&g_physmu); return r;
}
static uint32_t seg_type(uintptr_t lo, uintptr_t hi, uint32_t bits) {   // the memory type a segment over [lo, hi) is allocated in
    // On for the profiles with ssbo_open: without it Qualcomm's driver refuses every window and Resident Evil 4's materials and later indices are cut (354v3 on 891.14: Leon and the ground black)
    static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_VWIN_TYPE", DM_GAME_SSBO_OPEN);
    if (on && V.vw_type != UINT32_MAX && (bits >> V.vw_type & 1) && in_phys(lo, hi)) return V.vw_type;
    return V.guest_type;
}
// A driver whose ordinary buffers do not take the sparse buffers' type (Qualcomm 891.14 on the Adreno 830, which places pools by placed maps: with DM_VK_VWIN_TYPE on, every physical
// pool still went to the guest type without a word, and no window was ever bound: Resident Evil 4 on 354v4, black materials and torn meshes) gets a sparse buffer for the segment
// itself, bound whole to memory of that type. The bind is queued with the windows' (vks_buf_bind), so it runs before the first submission that can name the buffer.
// Whether memory of the type takes a placed map and keeps its bytes there is asked once, on 64 KiB. VK_NULL_HANDLE: not possible, the guest type as before
static int vw_type_maps(void) {
    static _Atomic int known = -1; int v = atomic_load(&known); if (v >= 0) return v;
    const size_t n = 65536; size_t al = V.placed_align > 4096 ? (size_t)V.placed_align : 4096; v = 0;
    VkDeviceMemory m = VK_NULL_HANDLE; void *p = NULL, *res = MAP_FAILED; VkResult r = VK_ERROR_FEATURE_NOT_PRESENT;
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = V.bda ? &af : NULL, .allocationSize = n, .memoryTypeIndex = V.vw_type};
    if (V.placed && vk.vkMapMemory2KHR && vk.vkUnmapMemory2KHR && !(r = vk.vkAllocateMemory(V.dev, &ai, NULL, &m)) && !(r = vk.vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &p)) && p) {
        ((volatile uint32_t *)p)[0] = 0x5eed1234; ((volatile uint32_t *)p)[n / 4 - 1] = 0xc0ffee00; vk.vkUnmapMemory(V.dev, m);
        res = mmap(NULL, n + al, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (res != MAP_FAILED) {
            uintptr_t at = ((uintptr_t)res + al - 1) & ~(uintptr_t)(al - 1); void *q = NULL;
            VkMemoryMapPlacedInfoEXT pi = {VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)at};
            VkMemoryMapInfoKHR mi = {VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .pNext = &pi, .flags = VK_MEMORY_MAP_PLACED_BIT_EXT, .memory = m, .size = VK_WHOLE_SIZE};
            if (!(r = vk.vkMapMemory2KHR(V.dev, &mi, &q))) {
                v = q == (void *)at && ((volatile uint32_t *)q)[0] == 0x5eed1234 && ((volatile uint32_t *)q)[n / 4 - 1] == 0xc0ffee00;
                VkMemoryUnmapInfoKHR ui = {VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = m}; vk.vkUnmapMemory2KHR(V.dev, &ui);
            }
        }
    }
    if (m) vk.vkFreeMemory(V.dev, m, NULL);
    if (res != MAP_FAILED) munmap(res, n + al);
    if (!v) VRED("physical pools: memory type %u takes no placed map (%d): they stay in the guest type %u, buffers across two of them are cut", V.vw_type, r, V.guest_type);
    atomic_store(&known, v); return v;
}
static VkBuffer seg_sparse_buffer(uintptr_t lo, uintptr_t hi, uint32_t bits, VkMemoryRequirements *mr) {   // bits: the types the ordinary buffer over [lo, hi) takes
    if (V.vw_type == UINT32_MAX || bits >> V.vw_type & 1 || seg_type(lo, hi, 1u << V.vw_type) != V.vw_type || (hi - lo) % 65536 || !vks_timeline() || !vw_type_maps()) return VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT, .size = hi - lo, .usage = vka_guest_usage(V.bda)};
    VkBuffer b = VK_NULL_HANDLE; VkResult r = vk.vkCreateBuffer(V.dev, &bi, NULL, &b);
    if (r) { VRED_ONCE("physical pools: a sparse buffer over one is not made (%d): guest memory type, cut at its end", r); return VK_NULL_HANDLE; }
    vk.vkGetBufferMemoryRequirements(V.dev, b, mr);
    int ok = (mr->memoryTypeBits >> V.vw_type & 1) && mr->size == hi - lo && mr->alignment && 65536 % mr->alignment == 0;
    static _Atomic int said; if (!atomic_exchange(&said, 1))
        VLOG("physical pools: ordinary buffers take memory types %#x, not type %u: theirs are sparse buffers bound whole: %s (types %#x, alignment %llu)", bits, V.vw_type, ok ? "on" : "not possible",
             mr->memoryTypeBits, (unsigned long long)mr->alignment);
    if (!ok) { vk.vkDestroyBuffer(V.dev, b, NULL); return VK_NULL_HANDLE; }
    return b;
}
static int seg_sparse_ok(uint32_t type) { return type != UINT32_MAX && (V.vw_mask >> type & 1); }
// Exported memory may be bound to a sparse buffer made for the same handle type only: whether the driver has such buffers (asked once; vw_new makes the windows that way)
static int vw_external(void) {
    static _Atomic int on = -1; int v = atomic_load(&on); if (v >= 0) return v;
    v = 0;
    if (V.fd_alias && vk.vkGetPhysicalDeviceExternalBufferProperties) {
        VkPhysicalDeviceExternalBufferInfo qi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT,
            .usage = vka_guest_usage(0), .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
        VkExternalBufferProperties ep = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES}; vk.vkGetPhysicalDeviceExternalBufferProperties(V.pd, &qi, &ep);
        VkExternalMemoryFeatureFlags ef = ep.externalMemoryProperties.externalMemoryFeatures;
        v = (ef & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) && !(ef & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
        VLOG("virtual windows over exported guest memory: %s (features %#x)", v ? "on" : "not possible on this driver", ef);
    }
    atomic_store(&on, v); return v;
}
static int fd_sparse_ok(const vka_fd_memory *m) { return !m->dedicated && seg_sparse_ok(m->type) && vw_external(); }
// Exported memory for [lo, hi), n bytes: physical pools in the type seg_type gives them. The alias used to pick its own (cached) type, so DM_VK_VWIN_TYPE did nothing on a driver
// without placed maps (354v3 on 891.14)
static VkResult fd_make(uintptr_t lo, uintptr_t hi, VkDeviceSize n, vka_fd_memory *ex) {
    uint32_t want = seg_type(lo, hi, V.vw_mask);
    if (want == V.guest_type) return vka_fd_create(&vk, V.pd, V.dev, &V.memp, n, V.bda, V.vw_mask, UINT32_MAX, ex);
    VkResult r = vka_fd_create(&vk, V.pd, V.dev, &V.memp, n, V.bda, V.vw_mask, want, ex);
    if (r) { VRED_ONCE("exported memory of type %u for a physical pool: %d; the usual type is taken", want, r); r = vka_fd_create(&vk, V.pd, V.dev, &V.memp, n, V.bda, V.vw_mask, UINT32_MAX, ex); }
    else { static _Atomic int said; if (!atomic_exchange(&said, 1)) VLOG("exported memory of the physical pools: type %u asked, type %u taken, dedicated %d: windows %s", want, ex->type, ex->dedicated, fd_sparse_ok(ex) ? "possible" : "not possible"); }
    return r;
}
// Offset zero is all the normal alias probe covers. Check the exact offset and length on the new
// allocation before touching guest memory. The placement copy overwrites both probe words.
static int alias_tail_ok(const vka_fd_memory *ex, uint32_t head, size_t n) {
    size_t page = (size_t)getpagesize();
    if (n < 3 * page || ((head | n) & (page - 1))) return 0;
    void *at = mmap(NULL, n, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (at == MAP_FAILED) return 0;
    volatile uint32_t *tail = mmap(at, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ex->fd, head);
    if (tail == MAP_FAILED) { munmap(at, n); return 0; }
    volatile uint32_t *p = (volatile uint32_t *)((uint8_t *)ex->mapped + head);
    size_t last = n / sizeof *p - 1;
    p[0] = 0x16d57c39; p[last] = 0x701b35ac;
    int ok = tail[0] == p[0] && tail[last] == p[last];
    if (ok) {
        tail[0] = 0x97be637a;
        ok = p[0] == 0x97be637a && !mprotect((uint8_t *)at + page, page, PROT_READ) && tail[last] == p[last];
    }
    munmap((void *)tail, n);
    return ok;
}
static int place(uintptr_t lo, uintptr_t hi, VkDeviceSize *grow, uint32_t head) {
    VkDeviceSize n = hi - lo; seg_t s = {lo, hi, .refs = 1}; VkResult r; uint64_t p0 = mono_ns(), p1, p2, p3, p4, p5;
#ifdef NX_VK_MALI
    if (V.mali_staging) return place_shadow(lo, hi);
#endif
    vka_fd_memory exported = {.fd = -1}; int whole_bind = 0;   // whole_bind: s.buf is a sparse buffer (seg_sparse_buffer), bound below
    if (V.fd_alias) {
        fd_alias_gpu_probe();
        r = fd_make(lo, hi, n + head, &exported);
        if (head && (r || !alias_tail_ok(&exported, head, n))) {
            if (!r) vka_fd_destroy(&vk, V.dev, &exported);
            VLOGQ(mem, "pool join: ordinary placement (combined allocation %d or offset alias unavailable)", r);
            head = 0;
            r = fd_make(lo, hi, n, &exported);
        }
        if (r) { VRED("pool memory %#lx+%#llx: exported allocation %d", (unsigned long)lo, (unsigned long long)n, r); return 0; }
        s.buf = exported.buf; s.mem = exported.mem; s.fd_alias = 1; s.sparse_ok = fd_sparse_ok(&exported);
    } else {
        if (!(s.buf = seg_buffer(n))) { VRED("pool memory %#lx+%#llx: vkCreateBuffer failed", (unsigned long)lo, (unsigned long long)n); return 0; }
        VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, s.buf, &mr);
        uint32_t ty = seg_type(lo, hi, mr.memoryTypeBits);
        VkMemoryRequirements smr; VkBuffer sb = seg_sparse_buffer(lo, hi, mr.memoryTypeBits, &smr);
        if (sb) {   // (its memory first: without it the ordinary buffer and the guest type stay)
            VkMemoryAllocateFlagsInfo sf = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
            VkMemoryAllocateInfo sa = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = V.bda ? &sf : NULL, .allocationSize = smr.size, .memoryTypeIndex = V.vw_type};
            if (vk.vkAllocateMemory(V.dev, &sa, NULL, &s.mem)) { s.mem = VK_NULL_HANDLE; vk.vkDestroyBuffer(V.dev, sb, NULL); sb = VK_NULL_HANDLE; }
            else { vk.vkDestroyBuffer(V.dev, s.buf, NULL); s.buf = sb; mr = smr; ty = V.vw_type; }
        }
        if (ty == UINT32_MAX || !(mr.memoryTypeBits >> ty & 1)) {
            VRED("pool memory %#lx+%#llx: the buffer takes types %#x, not the guest type %u", (unsigned long)lo, (unsigned long long)n, mr.memoryTypeBits, ty);
            vk.vkDestroyBuffer(V.dev, s.buf, NULL); return 0;
        }
        if (mr.size > n && !V.placed_range) { if (grow) *grow = mr.size; vk.vkDestroyBuffer(V.dev, s.buf, NULL); return 0; }   // a whole-memory map would cover bytes past the range
        VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = V.bda ? &af : NULL, .allocationSize = mr.size, .memoryTypeIndex = ty};
        s.sparse_ok = seg_sparse_ok(ty); whole_bind = sb != VK_NULL_HANDLE;
        if (!whole_bind && (r = vk.vkAllocateMemory(V.dev, &ai, NULL, &s.mem))) {
            if (n <= V.max_alloc || !V.max_alloc) VRED("pool memory %#lx+%#llx: vkAllocateMemory %d (%.2f GiB placed so far)", (unsigned long)lo, (unsigned long long)n, r, g_placed_bytes / 1073741824.0);
            vk.vkDestroyBuffer(V.dev, s.buf, NULL); return 0;
        }
        if (!whole_bind) vk.vkBindBufferMemory(V.dev, s.buf, s.mem, 0);
    }
    p1 = mono_ns(); g_ph[0] += p1 - p0;
    prot_warm(lo, hi);
    nvn_dirty_hold((const void *)lo, n);   // (see the note above prot_known; released after swap_end)
    prun pr[MAXRUN]; int npr = prot_runs(lo, hi, pr, MAXRUN), exact = prot_known(pr, &npr, lo, hi);
    p2 = mono_ns(); g_ph[1] += p2 - p1; p1 = p2;
    void *p = NULL, *q_placed = NULL; int ok = 0, replaced = 0;   // (q_placed: where the driver says it mapped, for the log: p is the plain map taken down before it)
    swap_begin(lo, hi);
    prot_readonly(pr, npr);   // writers wait in the fault hook from here
    if ((s.fd_alias ? (p = (uint8_t *)exported.mapped + head, 0) : vk.vkMapMemory(V.dev, s.mem, 0, VK_WHOLE_SIZE, 0, &p)) == 0 && p) {
        copy_readable(p, lo, pr, npr);
        p3 = mono_ns(); g_ph[2] += p3 - p2; p2 = p3;
        replaced = 1;   // (from here the range's pages are replaced: the placed map, or anonymous pages with the bytes after a failed one)
        if (s.fd_alias) {
            void *q = (void *)syscall(__NR_mmap, lo, (size_t)n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, exported.fd, head);
            ok = q == (void *)lo; r = ok ? VK_SUCCESS : VK_ERROR_MEMORY_MAP_FAILED;
            if (!ok) { sw_hole_check(lo, n, 0, "exported pool memory"); if (sw_mmap_fixed(lo, n) != MAP_FAILED) memcpy((void *)lo, p, n); }
        } else {
            vk.vkUnmapMemory(V.dev, s.mem); unmap_note(p);
            VkMemoryMapPlacedInfoEXT pi = {VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)lo};
            VkMemoryMapInfoKHR mi = {VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .pNext = &pi, .flags = VK_MEMORY_MAP_PLACED_BIT_EXT, .memory = s.mem, .offset = 0, .size = V.placed_range ? n : VK_WHOLE_SIZE};
            void *q = NULL;
            r = vk.vkMapMemory2KHR(V.dev, &mi, &q); q_placed = q;
            if (!r && q == (void *)lo) ok = 1;   // (the driver's own mmap: not marked, see swap_end_ok below)
            else {   // the range may be gone now: put anonymous pages back with the bytes, which the memory still holds
                if (!r) unmap_placed(s.mem);
                sw_hole_check(lo, n, 0, "pool memory");
                void *a = sw_mmap_fixed(lo, n);
                if (a != MAP_FAILED && !vk.vkMapMemory(V.dev, s.mem, 0, VK_WHOLE_SIZE, 0, &p)) { memcpy((void *)lo, p, n); vk.vkUnmapMemory(V.dev, s.mem); }
            }
        }
    }
    if (ok && head) { s.head = head; s.join_fd = exported.fd; s.join_map = exported.mapped; }
    else if (exported.fd >= 0) close(exported.fd);
    static int pf = -1; if (pf < 0) { const char *e = getenv("DM_VK_PREFAULT"); pf = !(e && !strcmp(e, "0")); if (!pf) VLOG("DM_VK_PREFAULT=0: placed maps are not faulted in (a diagnostic: DM_VK_NANSCAN's placed memory test shows whether the driver needs it)"); }
    p3 = mono_ns();
    if (ok && pf) prefault(lo, hi);   // before any mprotect splits the mapping (see prefault)
    p4 = mono_ns();
    if (!ok) { for (int i = 0; i < npr; i++) if (pr[i].prot >= 0) sw_mprotect(pr[i].lo, pr[i].hi - pr[i].lo, pr[i].prot); }
    else prot_apply(pr, npr);   // the placed map is read-write: the protections the range had
    swap_end_ok(ok && exact);   // (marked if it failed, a call failed, the runs were not all known or a snapshot was read meanwhile)
    swap_end();
    nvn_dirty_unhold();
    if (ok && pf) prefault_line();
    if (replaced) fb_placed(lo, hi);   // (a file-backed piece under it: its pages were replaced with its bytes; its file range is punched)
    p5 = mono_ns();
    g_ph[3] += p3 - p2; g_ph[4] += p4 - p3; g_ph[5] += p5 - p4;
    if (!(++g_ph_n & 255)) VLOGQ(mem, "placed memory: %llu placements: allocation %.0f ms, protections read %.0f ms (%.0f lines of /proc/self/maps a read), copy %.0f ms, maps %.0f ms, prefault %.0f ms, protections back %.0f ms; %d memory maps of %d at the last count",
                               (unsigned long long)g_ph_n, g_ph[0] / 1e6, g_ph[1] / 1e6, (double)g_maps_lines / g_ph_n, g_ph[2] / 1e6, g_ph[3] / 1e6, g_ph[4] / 1e6, g_ph[5] / 1e6, atomic_load(&g_maps_n), atomic_load(&g_maps_max));
    if (vkplace_note(&g_pfail, ok, ok ? 0 : r))
        VRED("placed maps do not work on this driver: %u placements failed in a row (the last: %d%s), none has worked, so the GPU sees none of the game's memory and nothing is drawn; the extension is advertised, a map is refused. Another GPU driver (Settings > GPU driver) may map it (docs/reference/memory.md \"A driver that advertises placed maps and refuses them\")",
             g_pfail.row, g_pfail.result, g_pfail.result == VK_ERROR_MEMORY_MAP_FAILED ? ", VK_ERROR_MEMORY_MAP_FAILED" : "");
    if (!ok) { VRED("pool memory %#lx+%#llx: placed map %d, the driver mapped it at %p", (unsigned long)lo, (unsigned long long)n, r, s.fd_alias ? p : q_placed); if (s.fd_alias) vk.vkUnmapMemory(V.dev, s.mem); vk.vkDestroyBuffer(V.dev, s.buf, NULL); vk.vkFreeMemory(V.dev, s.mem, NULL); return 0; }
    if (V.bda) { VkBufferDeviceAddressInfo bai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = s.buf}; s.bda = vk.vkGetBufferDeviceAddress(V.dev, &bai); }
    if (s.bda) s.bda += s.head;
    if (whole_bind) {   // queued before the segment can be looked up, so before any submission that names its buffer
        s.uid = atomic_fetch_add(&g_uids, 1) + 1;
        if (!vks_buf_bind(s.buf, 0, n, s.mem, 0, s.uid)) VRED("pool memory %#lx+%#llx: the bind of its sparse buffer was not queued: the GPU reads nothing there", (unsigned long)lo, (unsigned long long)n);
    }
    if (!lock_whole()) pthread_rwlock_wrlock(&g_rw);
    sg_insert(&s);
    g_placed_bytes += n + s.head; if (g_placed_bytes > g_placed_peak) g_placed_peak = g_placed_bytes; t_place_bytes += n;
    if (!lock_whole()) pthread_rwlock_unlock(&g_rw);
    vka_mem_grew(n + s.head);   // (its log line outside the table's lock: no log line under a lock another logging thread may wait for)
    return 1;
}

// Segments taken out of the table, to be given back once the lock is dropped
typedef struct { seg_t *s; int n, cap; } segvec;
// Ranges detached and not yet given back (unplace_all runs without g_pl). A placement over one of them (a pool sharing an alignment granule with a finalized one, the
// grow path) would put new memory there that the pending give-back then copies from, unmaps and frees (the free takes the new placed range down). cover waits until the
// give-backs over its range end (pend_wait). It drops g_pl while it waits (a give-back waits for fences: other placements must not stall behind it) and cover looks at
// the table again afterwards. Lock order g_pl, g_rw, g_pendmu
static struct { uintptr_t lo, hi; } *g_pend; static int g_npend, g_pendcap;
static pthread_mutex_t g_pendmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_pendcv = PTHREAD_COND_INITIALIZER;
static int pend_overlaps(uintptr_t lo, uintptr_t hi) { for (int i = 0; i < g_npend; i++) if (g_pend[i].lo < hi && lo < g_pend[i].hi) return 1; return 0; }   // under g_pendmu
static void give_pend_wait(uintptr_t lo, uintptr_t hi);   // enters with g_pendmu held, returns with it released
// Caller holds g_pl (and g_rw for writing under DM_VK_MEM_LOCK_WHOLE); 1 = it waited, with both dropped meanwhile and taken again: the table may have changed
static int pend_wait(uintptr_t lo, uintptr_t hi) {
    pthread_mutex_lock(&g_pendmu); int busy = pend_overlaps(lo, hi); pthread_mutex_unlock(&g_pendmu);
    if (!busy) return 0;
    uint64_t t0 = mono_ns();
    if (lock_whole()) pthread_rwlock_unlock(&g_rw);
    pthread_mutex_unlock(&g_pl);
    pthread_mutex_lock(&g_pendmu);
    if (give_async()) give_pend_wait(lo, hi);
    else { while (pend_overlaps(lo, hi)) pthread_cond_wait(&g_pendcv, &g_pendmu); pthread_mutex_unlock(&g_pendmu); }
    pthread_mutex_lock(&g_pl);
    if (lock_whole()) pthread_rwlock_wrlock(&g_rw);
    uint64_t dt = mono_ns() - t0; t_pend_ns += dt;
    static int nl; if (nl++ < 8) VLOGQ(mem, "pool memory %#lx+%#lx: waited %.1f ms for the give-back of an overlapping segment before placing", (unsigned long)lo, (unsigned long)(hi - lo), dt / 1e6);
    return 1;
}
static void pend_done(uintptr_t lo, uintptr_t hi) {
    pthread_mutex_lock(&g_pendmu);
    for (int i = 0; i < g_npend; i++) if (g_pend[i].lo == lo && g_pend[i].hi == hi) { g_pend[i] = g_pend[--g_npend]; break; }
    pthread_cond_broadcast(&g_pendcv); pthread_mutex_unlock(&g_pendmu);
}
static void detach(int i, segvec *v) {   // caller holds g_pl, and g_rw for writing
    pthread_mutex_lock(&g_pendmu);
    if (g_npend == g_pendcap) { g_pendcap = g_pendcap ? 2 * g_pendcap : 16; g_pend = realloc(g_pend, (size_t)g_pendcap * sizeof *g_pend); }
    g_pend[g_npend].lo = g_sg[i].lo; g_pend[g_npend++].hi = g_sg[i].hi;
    pthread_mutex_unlock(&g_pendmu);
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 8; v->s = realloc(v->s, (size_t)v->cap * sizeof *v->s); }
    v->s[v->n++] = g_sg[i]; g_placed_bytes -= g_sg[i].hi - g_sg[i].lo + g_sg[i].head;
    atomic_fetch_add(&g_sg_gen, 1);
    memmove(&g_sg[i], &g_sg[i + 1], (size_t)(g_nsg - i - 1) * sizeof *g_sg); g_nsg--;
}
// Give a detached segment back: anonymous memory with its bytes and protection over its range. Called without g_rw (a submission being recorded may hold it while its fence
// is reserved). The Vulkan memory is freed before the anonymous pages move in: the Adreno driver's vkFreeMemory takes the placed range down even after an unmap with
// VK_MEMORY_UNMAP_RESERVE_BIT_EXT, so freeing it later (once the GPU was past it) unmapped the game's heap pages there and the next access faulted (DKB, after its
// accessibility screen). So the GPU is waited for first; the game finalizes a pool only once its GPU work is done, so the wait is short. It comes before the range turns
// read-only: the completion thread writes events and counter reports into pools, and one that faults on this range would wait for the swap while the swap waits for it.
// Memory the GPU is not known to be done with (the wait ran into the hang time, or a GPU hang was declared) is never freed: it stays allocated (leaked) behind the anonymous pages,
// since a free under work the GPU still runs faults the GPU (freed anyway after 2 s before, on the way to a system restart on the phone)
_Atomic uint32_t vka_seg_gen;   // bumped whenever a segment's buffer is destroyed: views made over segment buffers (vka_tbuf.c) are made again
static void seg_free(const seg_t *s, int waited, uint64_t fence) {
    if (s->head) close(s->join_fd);   // retired before promotion, or part of a different join
    atomic_fetch_add(&vka_seg_gen, 1);
    if (waited) vks_mem_gone(s->uid);   // (before the free: no queued bind may name it)
    if (waited) { if (s->fd_alias) vk.vkUnmapMemory(V.dev, s->mem); vk.vkDestroyBuffer(V.dev, s->buf, NULL); vk.vkFreeMemory(V.dev, s->mem, NULL); return; }
    static _Atomic int nk; if (atomic_fetch_add(&nk, 1) < 8) VRED("giving back pool memory %#lx+%#zx: the GPU is not known to be done with it (fence %llu%s): its Vulkan memory is kept, not freed",
                                                               (unsigned long)s->lo, (size_t)(s->hi - s->lo), (unsigned long long)fence, vka_hung() ? ", GPU hang" : " not reached in the hang time");
}
static void unplace_after(const seg_t *sp, uint64_t fence, int waited, int worker) {
    seg_t s = *sp; size_t n = s.hi - s.lo;
#ifdef NX_VK_MALI
    if (s.shadow) {   // a shadow: the guest pages were never touched, only the buffer goes (after the GPU is done with it)
        (void)n; (void)worker;
        if (waited) vk.vkUnmapMemory(V.dev, s.mem);
        seg_free(&s, waited, fence);
        return;
    }
#endif
    // A new lazy pool can start tracking this range after the finalizer returns.
    // Keep its protections stable until the swap ends, as in give_restore.
    if (worker) prot_warm(s.lo, s.hi);
    int untracked = worker ? nvn_dirty_give_hold((void *)s.lo, n) : 0;
    int sparse = VKA_ENV("DM_VK_UNPLACE_SPARSE", 0);
    size_t pages = ((n - 1) >> 12) + 1, words = (pages + 63) >> 6, copied = 0;
    prun local_runs[MAXRUN], *pr = local_runs;
    int npr = prot_runs(s.lo, s.hi, pr, MAXRUN);
    if (sparse && !npr) {
        // A fragmented segment may exceed MAXRUN. Only replace a mapping whose protections we can restore.
        if (pages > MAXRUN && pages <= INT_MAX) {
            pr = calloc(pages, sizeof *pr);
            if (pr) npr = prot_runs_text(s.lo, s.hi, pr, (int)pages);
        }
    }
    uint8_t *t = MAP_FAILED;
    if (sparse) {
        if (npr) t = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (t == MAP_FAILED) {
            if (pr != local_runs) free(pr);
            if (worker) nvn_dirty_give_unhold(untracked);
            atomic_fetch_add(&vka_seg_gen, 1);
            if (s.head) close(s.join_fd);
            VRED_ONCE("giving back pool memory %#lx+%#zx: %s unavailable, keeping the mapping", (unsigned long)s.lo, n, npr ? "staging memory" : "protections");
            return;
        }
    }
    int exact = prot_known(pr, &npr, s.lo, s.hi);
    uint64_t local[128], *bits = NULL, start = 0;
    if (sparse) {
        start = mono_ns();
        if (words <= 128) { bits = local; memset(bits, 0, words * sizeof *bits); }
        else bits = calloc(words, sizeof *bits);
    }
    swap_begin(s.lo, s.hi);
    prot_readonly(pr, npr);
    if (!sparse) t = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t != MAP_FAILED)
        for (int k = 0; k < npr; k++) {
            if (pr[k].prot < 0 || !(pr[k].prot & PROT_READ)) continue;
            if (bits) {
                for (uintptr_t a = pr[k].lo; a < pr[k].hi; a += 4096) {
                    uint64_t page[512];
                    size_t len = pr[k].hi - a < sizeof page ? pr[k].hi - a : sizeof page;
                    if (len & 7) page[len / 8] = 0;
                    memcpy(page, (const void *)a, len);
                    for (size_t j = 0; j < (len + 7) / 8; j++) if (page[j]) {
                        size_t i = (a - s.lo) >> 12;
                        memcpy(t + (a - s.lo), page, len);
                        bits[i >> 6] |= UINT64_C(1) << (i & 63);
                        copied++;
                        break;
                    }
                }
                continue;
            }
            if (sparse) {   // bitmap allocation failed: keep every readable byte
                memcpy(t + (pr[k].lo - s.lo), (const void *)pr[k].lo, pr[k].hi - pr[k].lo);
                continue;
            }
            for (uintptr_t a = pr[k].lo; a < pr[k].hi; a += 4096) {   // zero pages stay untouched (uncommitted)
                const uint64_t *w = (const uint64_t *)a; uint64_t o = 0; for (int j = 0; j < 512 && !o; j++) o |= w[j];
                if (o) memcpy(t + (a - s.lo), (const void *)a, 4096);
            }
        }
    if (!s.fd_alias) unmap_placed(s.mem);   // the exported alias is replaced below before its independent driver map is freed
    // DM_VK_UNPLACE_REMAP=1 (experiment, off): map the memory again where the driver likes, so that the address the driver keeps is outside the guest range, then move the
    // pages in before the free (no hole, if the driver's free takes down only its last map). Checked after the free: a range the free took down anyway is [RED]
    void *elsewhere = NULL;
    int restored = 0;
    if (!s.fd_alias && waited && t != MAP_FAILED && VKA_ENV("DM_VK_UNPLACE_REMAP", 0) && (vk.vkMapMemory(V.dev, s.mem, 0, VK_WHOLE_SIZE, 0, &elsewhere) || !elsewhere)) elsewhere = NULL;
    if (!s.fd_alias && !elsewhere) seg_free(&s, waited, fence);
    // Open: from the driver's vkFreeMemory, which takes the range down (above), to this mremap the guest range has a hole, and another thread's mmap(NULL) (the driver's,
    // libc's malloc: calls this library does not see) could be given part of it. The window is the few microseconds between the two calls, and it cannot be closed here:
    // anything mapped into the range before the free (a reservation, these pages) is taken down by the free, and the free cannot wait until after (the bug above). What
    // is done: sw_hole_check reserves the range and says so ([RED]) when another mapping took part of it, which the mremap then replaces. A driver that keeps the range
    // reserved after an unmap with VK_MEMORY_UNMAP_RESERVE_BIT_EXT, as the extension specifies (the application owns the range from the unmap on), has no hole: the
    // mremap replaces that reservation. DM_VK_UNPLACE_REMAP is the experiment for a driver that does not (not yet tried on the phone)
    if (!s.fd_alias && t != MAP_FAILED) sw_hole_check(s.lo, n, waited && !elsewhere, "giving back pool memory");
    if (t == MAP_FAILED) {
        VRED_ONCE("giving back pool memory %#lx+%#zx: no anonymous pages with its bytes: they are lost", (unsigned long)s.lo, n);
        sw_mmap_fixed(s.lo, n);
    } else {
        void *dst = sw_mmap_fixed(s.lo, n);
        restored = dst != MAP_FAILED;
        if (!restored) {
            VRED_ONCE("giving back pool memory %#lx+%#zx: fixed map failed (errno %d)", (unsigned long)s.lo, n, errno);
        } else if (bits && copied < pages) {
            for (size_t w = 0; w < words; w++) {
                for (uint64_t b = bits[w]; b; b &= b - 1) {
                    size_t off = (64 * w + __builtin_ctzll(b)) << 12;
                    memcpy((uint8_t *)dst + off, t + off, n - off < 4096 ? n - off : 4096);
                }
            }
        } else {
            memcpy(dst, t, n);
        }
        munmap(t, n);
    }
    if (s.fd_alias) seg_free(&s, waited, fence);
    if (elsewhere) {
        vk.vkUnmapMemory(V.dev, s.mem); seg_free(&s, waited, fence);
        if (msync((void *)s.lo, n, MS_ASYNC)) {   // the free took the range down after all: the bytes are lost
            static int nr; if (nr++ < 4) VRED("DM_VK_UNPLACE_REMAP: the driver's vkFreeMemory took down pool memory %#lx+%#zx after the anonymous pages moved in: the experiment fails on this driver (the bytes are lost)", (unsigned long)s.lo, n);
            restored = 0;
            sw_mmap_fixed(s.lo, n);
        } else { static int nl; if (!nl++) VLOG("DM_VK_UNPLACE_REMAP: pool memory %#lx+%#zx freed after the anonymous pages moved in, and the range stayed mapped", (unsigned long)s.lo, n); }
    }
    for (int k = 0; k < npr; k++) if (pr[k].prot >= 0 && pr[k].prot != (PROT_READ | PROT_WRITE)) sw_mprotect(pr[k].lo, pr[k].hi - pr[k].lo, pr[k].prot);
    swap_end_ok(t != MAP_FAILED && exact);   // (marked as well when a call failed, e.g. the mremap and its fallback map)
    swap_end();
    if (worker) nvn_dirty_give_unhold(untracked);
    if (pr != local_runs) free(pr);
    if (bits) {
        static _Atomic unsigned logs;
        if (restored && atomic_load(&logs) < 4 && atomic_fetch_add(&logs, 1) < 4)
            VLOGQ(mem, "pool give-back took %.1f ms, skipped %zu of %zu pages", (mono_ns() - start) / 1e6, pages - copied, pages);
        if (bits != local) free(bits);
    }
    uint64_t left = vka_mem_placed_bytes(NULL);
    static _Atomic unsigned nlog;
    if (atomic_load(&nlog) < 4 && atomic_fetch_add(&nlog, 1) < 4)
        VLOGQ(mem, "pool memory %#lx+%#zx given back as anonymous memory (%.2f GiB placed)", (unsigned long)s.lo, n, left / 1073741824.0);
}
static void unplace(const seg_t *s) {
    uint64_t fence = vka_fence_last();
    unplace_after(s, fence, vka_wait_done(fence, vka_hang_ns()) && !vka_hung(), 0);
}
static void unplace_all(segvec *v) { for (int i = 0; i < v->n; i++) { unplace(&v->s[i]); pend_done(v->s[i].lo, v->s[i].hi); } free(v->s); *v = (segvec){0}; }

// The pre-fence FIFO owns the detached segment vectors. The host pre-write hook
// sees only the ready FIFO's single active segment: vk-give stages and restores
// one segment at a time, and publishes it here only after its fence is done.
enum { GIVE_N = 1024, GIVE_BYTES = 256 << 20 };   // (64 segments ran full at area changes, and the thread that let the pool go waited up to 60 ms for the GPU)
typedef struct { segvec segs; uint64_t fence, queued; size_t bytes; } give_batch;
static give_batch g_give_pre[GIVE_N];   // under g_pendmu, including the batch being processed
static uint64_t g_give_in, g_give_out;
static size_t g_give_nseg, g_give_bytes;
static const seg_t *g_give_ready;   // under g_pendmu
static _Atomic int g_give_visible;
static struct { uintptr_t lo, hi; } g_give_region[2];   // heap and alias, set during guest address-space initialization

void dm_gfx_guest_region(void *base, size_t len, const char *name) {
    int i = !strcmp(name, "alias");
    g_give_region[i].lo = (uintptr_t)base; g_give_region[i].hi = (uintptr_t)base + len;
}

static int give_overlap(uintptr_t lo, uintptr_t hi) {   // under g_pendmu
    const seg_t *s = g_give_ready;
    return s && s->lo < hi && lo < s->hi;
}
static int give_wait(uintptr_t lo, uintptr_t hi) {
    if (!atomic_load(&g_give_visible) || hi <= lo) return 0;
    pthread_mutex_lock(&g_pendmu);
    int busy = give_overlap(lo, hi);
    while (give_overlap(lo, hi)) pthread_cond_wait(&g_pendcv, &g_pendmu);
    pthread_mutex_unlock(&g_pendmu);
    return busy;
}
static void give_prep(void *addr, size_t len) {
    uintptr_t lo = (uintptr_t)addr;
    give_wait(lo, lo + len);
    swap_prep(addr, len);
}
// Register a scheduler wait only when a placement or mapping caller is actually blocked.
// A waiter also depends on the earlier batches ahead of its range in the worker's FIFO.
// Admission wakes g_pendcv for a waiter that found the detach before it was queued.
static void give_pend_wait(uintptr_t lo, uintptr_t hi) {
    uint64_t want = 0;
    int cw = 0;
    while (pend_overlaps(lo, hi)) {
        uint64_t fence = 0, prefix = 0;
        for (uint64_t i = g_give_out; i != g_give_in; i++) {
            const give_batch *b = &g_give_pre[i % GIVE_N];
            if (b->fence > prefix) prefix = b->fence;
            for (int k = 0; k < b->segs.n; k++) {
                const seg_t *s = &b->segs.s[k];
                if (s->lo < hi && lo < s->hi) { fence = prefix; break; }
            }
        }
        if (fence > want && fence > vka_done()) {
            pthread_mutex_unlock(&g_pendmu);
            vka_worker_cpu_wait_end(cw);
            cw = vka_worker_cpu_wait(fence, 0);
            want = fence;
            pthread_mutex_lock(&g_pendmu);
        } else pthread_cond_wait(&g_pendcv, &g_pendmu);
    }
    pthread_mutex_unlock(&g_pendmu);
    vka_worker_cpu_wait_end(cw);
}
// Only an UnmapPhysicalMemory already committed under the guest mapping lock can
// discard bytes. Publish the exact host pages to its worker while the SVC waits.
// Other waiters (including new placements) cannot authorize or cancel a discard.
static struct { uintptr_t lo, hi; } g_give_drop;   // under g_pendmu

// Caller holds g_pl but not g_rw. Holding g_pl through a mapping change prevents a new
// detach from racing it. Wait for a give-back already detached, including one preparing
// to enter the FIFO. The worker needs neither g_pl nor the guest SVC's mapping lock.
static void give_map_wait(uintptr_t lo, uintptr_t hi, int release) {
    int drop = release && lo >= g_give_region[1].lo && hi <= g_give_region[1].hi &&
               vklr_strong(VKA_ENV("DM_VK_RAM_SAVER", 0));
    for (;;) {
        pthread_mutex_lock(&g_pendmu);
        if (!pend_overlaps(lo, hi)) {
            if (drop) g_give_drop.lo = g_give_drop.hi = 0;
            pthread_mutex_unlock(&g_pendmu);
            return;
        }
        if (drop) { g_give_drop.lo = lo; g_give_drop.hi = hi; }
        pthread_mutex_unlock(&g_pl);
        give_pend_wait(lo, hi);
        pthread_mutex_lock(&g_pl);
    }
}
int dm_gfx_guest_open(void *lo, size_t len) {
    const int async = give_async();
    if (async) { pthread_mutex_lock(&g_pl); give_map_wait((uintptr_t)lo, (uintptr_t)lo + len, 0); }
    int r = mprotect(lo, len, PROT_READ | PROT_WRITE);
    if (!r) dm_prot_known((uintptr_t)lo, len, PROT_READ | PROT_WRITE);   // (the game's pools go into memory it just mapped: their placement need not read it back)
    if (async) pthread_mutex_unlock(&g_pl);
    return r;
}

typedef struct { uint64_t start, locked, copied, published; size_t pages; int dropped; } give_times;
static give_times give_restore(const seg_t *s, void *stage, int discard) {
    size_t n = s->hi - s->lo;
    uint64_t t0 = mono_ns();
    // No fence waits under either lock. The tracker can neither open a write-protected
    // page nor add a new protection over this range while its bytes are copied.
    int untracked = nvn_dirty_give_hold((void *)s->lo, n);
    swap_begin(s->lo, s->hi);
    uint64_t locked = mono_ns();
    if (sw_mprotect(s->lo, n, PROT_READ))
        die("async pool give-back %#lx+%#zx: could not freeze writers (errno %d)", (unsigned long)s->lo, n, errno);
    // Keep the permission change, atomic publication and retirement even for a
    // fully discarded segment. The fresh staging VMA needs no resident pages.
    int dropped = untracked && discard;
    size_t copied = dropped ? 0 : vkg_copy(stage, (const void *)s->lo, n);
    uint64_t copy = mono_ns();
    // The exported fd alias is independent of the driver's CPU map. Replace the
    // read-only alias with the filled mapping in one syscall, without a driver hole.
    if (vkg_publish(stage, n, s->lo) == MAP_FAILED)
        die("async pool give-back %#lx+%#zx: could not publish staged bytes (errno %d)", (unsigned long)s->lo, n, errno);
    swap_end_ok(1);
    swap_end();
    nvn_dirty_give_unhold(untracked);
    return (give_times){t0, locked, copy, mono_ns(), copied, dropped};
}
static void *give_stage(const seg_t *s) {
    size_t n = s->hi - s->lo;
    if (!s->fd_alias) return MAP_FAILED;
    uintptr_t mask = (uintptr_t)getpagesize() - 1;
    if ((s->lo | s->hi) & mask) return MAP_FAILED;
    // Admit only a guest range that can move as one writable VMA. The pending entry
    // excludes permission SVCs, placements and file-backing from here through the move.
    prun pr[MAXRUN];
    if (prot_runs(s->lo, s->hi, pr, MAXRUN) != 1 || pr[0].prot != (PROT_READ | PROT_WRITE)) return MAP_FAILED;
    void *stage = vkfb_mmap(NULL, n, PLAT_GUEST_MAP, -1, 0);
    if (stage != MAP_FAILED) plat_mem_name_guest(stage, n);
    return stage;
}
static void give_segment(const seg_t *s, uint64_t fence, int waited) {
    uint64_t t0 = mono_ns();
    size_t n = s->hi - s->lo;
    void *stage = waited ? give_stage(s) : MAP_FAILED;
    uint64_t staged = mono_ns();
    if (stage == MAP_FAILED) {
        // A timeout or hang follows the old restore, which keeps the VkDeviceMemory
        // and buffer alive. The range never enters the host pre-write FIFO in this case.
        unplace_after(s, fence, waited, 1);
        pend_done(s->lo, s->hi);
        VLOGQ(mem, "async pool give-back %#lx+%#zx: setup %.1f ms, synchronous restore on worker %.1f ms, waited %d",
              (unsigned long)s->lo, n, (staged - t0) / 1e6, (mono_ns() - staged) / 1e6, waited);
        return;
    }

    pthread_mutex_lock(&g_pendmu);
    int discard = s->lo >= g_give_drop.lo && s->hi <= g_give_drop.hi;
    g_give_ready = s;
    atomic_store(&g_give_visible, 1);
    pthread_mutex_unlock(&g_pendmu);
    give_times t = give_restore(s, stage, discard);
    pthread_mutex_lock(&g_pendmu);
    g_give_ready = NULL;
    atomic_store(&g_give_visible, 0);
    pthread_mutex_unlock(&g_pendmu);
    pend_done(s->lo, s->hi);   // also wakes the host pre-write callers
    // Destroying the independent driver map cannot take down the new guest map.
    uint64_t retire = mono_ns();
    seg_free(s, !vka_hung(), fence);
    VLOGQ(mem, "async pool give-back %#lx+%#zx: setup %.1f ms, locks %.1f ms, protect and copy %.1f ms, publish %.1f ms, driver retire %.1f ms, skipped %zu of %zu pages, decommit %d",
          (unsigned long)s->lo, n, (staged - t0) / 1e6, (t.locked - t.start) / 1e6, (t.copied - t.locked) / 1e6,
          (t.published - t.copied) / 1e6, (mono_ns() - retire) / 1e6, n / VKFB_PG - t.pages, n / VKFB_PG, t.dropped);
}
static void *give_main(void *unused) {
    (void)unused; pthread_setname_np(pthread_self(), "vk-give");
    for (;;) {
        pthread_mutex_lock(&g_pendmu);
        while (g_give_in == g_give_out) pthread_cond_wait(&g_pendcv, &g_pendmu);
        give_batch b = g_give_pre[g_give_out % GIVE_N];
        pthread_mutex_unlock(&g_pendmu);

        // The reserved fence may still be recording. Replay and the encoder do not
        // place pools or change guest mappings, and completion writes the old map.
        // No segment-table, pending, swap or dirty-tracker lock is held here.
        uint64_t t0 = mono_ns();
        int waited = vka_wait_done_passive(b.fence, vka_hang_ns()) && !vka_hung();
        VLOGQ(mem, "pool give-back worker: fence %llu in %.1f ms, queue %.1f ms, waited %d, %d segments",
              (unsigned long long)b.fence, (mono_ns() - t0) / 1e6, (t0 - b.queued) / 1e6, waited, b.segs.n);
        for (int i = 0; i < b.segs.n; i++) give_segment(&b.segs.s[i], b.fence, waited && !vka_hung());

        pthread_mutex_lock(&g_pendmu);
        g_give_out++;
        g_give_nseg -= (size_t)b.segs.n;
        g_give_bytes -= b.bytes;
        pthread_mutex_unlock(&g_pendmu);
        free(b.segs.s);
    }
    return NULL;   // like vk-keep, the worker and device live until process exit
}
static int g_give_started;
static void give_start(void) {
    pthread_t th;
    if (!pthread_create(&th, NULL, give_main, NULL)) { pthread_detach(th); g_give_started = 1; }
}
// NULL transfers the entire batch. A reason leaves it with the caller for inline restore.
static const char *give_enqueue(segvec *v, uint64_t fence) {
    if (v->n > GIVE_N) return "batch exceeds queue limit";
    size_t bytes = 0;
    for (int i = 0; i < v->n; i++) {
        const seg_t *s = &v->s[i];
        // The heap and alias SVCs wait for pend. Other storage can be unmapped
        // directly after mtl_pool_del, as the Vulkan selftest does.
        if (!((s->lo >= g_give_region[0].lo && s->hi <= g_give_region[0].hi) ||
              (s->lo >= g_give_region[1].lo && s->hi <= g_give_region[1].hi))) return "mapping outside heap/alias";
        size_t n = s->hi - s->lo;
        if (n > GIVE_BYTES - bytes) return "batch exceeds queue limit";
        bytes += n;
    }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, give_start);
    if (!g_give_started) return "worker unavailable";

    pthread_mutex_lock(&g_pendmu);
    int room = (size_t)v->n <= GIVE_N - g_give_nseg && bytes <= GIVE_BYTES - g_give_bytes;
    if (room) {
        g_give_pre[g_give_in++ % GIVE_N] = (give_batch){*v, fence, mono_ns(), bytes};
        g_give_nseg += (size_t)v->n;
        g_give_bytes += bytes;
        *v = (segvec){0};
        pthread_cond_broadcast(&g_pendcv);
    }
    pthread_mutex_unlock(&g_pendmu);
    return room ? NULL : "queue full";
}
static void give_all(segvec *v, uint64_t start) {
    int total = v->n;
    uint64_t fence = vka_fence_last();
    const char *inline_reason = give_enqueue(v, fence);
    uint64_t dispatched = mono_ns(), done = dispatched;
    if (inline_reason) {
        int waited = vka_wait_done(fence, vka_hang_ns()) && !vka_hung();
        done = mono_ns();
        for (int i = 0; i < v->n; i++) {
            const seg_t *s = &v->s[i];
            unplace_after(s, fence, waited, 0);
            pend_done(s->lo, s->hi);
        }
        free(v->s); *v = (segvec){0};
    }
    uint64_t end = mono_ns();
    VLOGQ(mem, "pool give-back on tid %ld: guest %.1f ms, detach and dispatch %.1f ms, fence %llu in %.1f ms, synchronous restore %.1f ms, %d of %d segments queued%s%s",
          (long)gettid(), (end - start) / 1e6, (dispatched - start) / 1e6, (unsigned long long)fence,
          (done - dispatched) / 1e6, (end - done) / 1e6, inline_reason ? 0 : total, total,
          inline_reason ? ", inline: " : "", inline_reason ? inline_reason : "");
}

// The segments one pool holds references on (by start)
typedef struct { uintptr_t *lo; int n, cap; } seglist;
static void sl_add(seglist *l, uintptr_t lo) { if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 2; l->lo = realloc(l->lo, (size_t)l->cap * sizeof *l->lo); } l->lo[l->n++] = lo; }
static int sl_has(const seglist *l, uintptr_t lo) { for (int i = 0; i < l->n; i++) if (l->lo[i] == lo) return 1; return 0; }
// A placement can drop g_pl in pend_wait after growing its list. Keep the current list visible
// to joins until publication, including the window between table removal and uncover on deletion.
// Register and unregister under g_pmu. Only touch the entries under g_pl while registered.
typedef struct sl_work { seglist *list; struct sl_work *next; } sl_work;
static sl_work *g_sl_work;
static void sl_begin(sl_work *w, seglist *l) {
    *w = (sl_work){l, g_sl_work};
    g_sl_work = w;
}
static void sl_end(sl_work *w) {
    sl_work **p = &g_sl_work;
    while (*p != w) p = &(*p)->next;
    *p = w->next;
}
static int place_ref(uintptr_t lo, uintptr_t hi, VkDeviceSize *grow, seglist *l) { if (!place(lo, hi, grow, 0)) return 0; sl_add(l, lo); return 1; }
// Make [lo, hi) GPU-visible: segments over what no segment covers yet, references on the ones that do, all listed in l. 0 = some part is not placed. Caller holds g_pl
// (so the table changes under no one else here: it is read without g_rw, and written under it), except while pend_wait waits: then the step starts again at a.
// A segment l lists already (a pool placed by parts holds its earlier parts there) takes no second reference
static int cover(uintptr_t lo, uintptr_t hi, seglist *l) {
    int ok = 1;
    for (uintptr_t a = lo; a < hi;) {
        int k = sg_find(a);
        if (k >= 0 && a < g_sg[k].hi) {
            if (!sl_has(l, g_sg[k].lo)) { if (!lock_whole()) pthread_rwlock_wrlock(&g_rw); g_sg[k].refs++; if (!lock_whole()) pthread_rwlock_unlock(&g_rw); sl_add(l, g_sg[k].lo); }
            a = g_sg[k].hi; continue;
        }
        uintptr_t e = k + 1 < g_nsg && g_sg[k + 1].lo < hi ? g_sg[k + 1].lo : hi;   // the gap up to the next segment
        VkDeviceSize grow = 0;
        if (pend_wait(a, e)) continue;
        if (place_ref(a, e, &grow, l)) { a = e; continue; }
        if (grow) {   // the driver wants more than the gap: take the bytes after it too, when nothing placed is there
            uintptr_t g = a + ((grow + pg_align() - 1) & ~(VkDeviceSize)(pg_align() - 1));
            if (k + 1 >= g_nsg || g_sg[k + 1].lo >= g) { if (pend_wait(a, g)) continue; if (place_ref(a, g, NULL, l)) { a = g; continue; } }
            VRED("pool memory %#lx+%#lx: the driver wants %llu bytes, which would overlap placed memory: not placed", (unsigned long)a, (unsigned long)(e - a), (unsigned long long)grow);
            ok = 0; a = e; continue;
        }
        uintptr_t piece = V.max_alloc ? (uintptr_t)V.max_alloc & ~(pg_align() - 1) : 0;
        if (piece && e - a > piece) {   // larger than one allocation can be: pieces of maxMemoryAllocationSize (a lookup answers within one piece)
            VLOGQ(mem, "pool memory %#lx+%#lx is larger than one allocation: placed in pieces of %lu MiB", (unsigned long)a, (unsigned long)(e - a), (unsigned long)(piece >> 20));
            for (uintptr_t b = a; b < e; b += piece) ok &= place_ref(b, b + piece < e ? b + piece : e, NULL, l);
            a = e; continue;
        }
        ok = 0; a = e;
    }
    return ok;
}
// Drop a pool's references; segments no pool needs any more are given back. Caller holds g_pl and g_rw for writing
static void uncover(seglist *l, segvec *v) {
    for (int j = 0; j < l->n; j++) { int k = sg_find(l->lo[j]); if (k >= 0 && g_sg[k].lo == l->lo[j] && --g_sg[k].refs <= 0) detach(k, v); }
    free(l->lo); *l = (seglist){0};
}

// Without placed maps (an emulator's driver), host memory the GPU sees: one allocation of the guest type mapped wherever the driver maps it, entered as a segment at that address.
// For the selftest only (a game's pools must sit at their own addresses); it stays for the process's life
void *vka_mem_mapped(size_t n) {
    if (!vka_init()) return NULL;
    seg_t s = {.refs = 1 << 30}; void *p = NULL; VkMemoryRequirements mr;
    if (!(s.buf = seg_buffer(n))) return NULL;
    vk.vkGetBufferMemoryRequirements(V.dev, s.buf, &mr);
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = V.bda ? &af : NULL, .allocationSize = mr.size, .memoryTypeIndex = V.guest_type};
    if (V.guest_type == UINT32_MAX || !(mr.memoryTypeBits >> V.guest_type & 1) || vk.vkAllocateMemory(V.dev, &ai, NULL, &s.mem) || vk.vkBindBufferMemory(V.dev, s.buf, s.mem, 0)
        || vk.vkMapMemory(V.dev, s.mem, 0, VK_WHOLE_SIZE, 0, &p)) { vk.vkDestroyBuffer(V.dev, s.buf, NULL); if (s.mem) vk.vkFreeMemory(V.dev, s.mem, NULL); return NULL; }
    memset(p, 0, n);
    s.lo = (uintptr_t)p; s.hi = s.lo + n;
    if (V.bda) { VkBufferDeviceAddressInfo bdi = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = s.buf}; s.bda = vk.vkGetBufferDeviceAddress(V.dev, &bdi); }
    pthread_mutex_lock(&g_pl); pthread_rwlock_wrlock(&g_rw); sg_insert(&s); pthread_rwlock_unlock(&g_rw); pthread_mutex_unlock(&g_pl);
    return p;
}

// The host gives [lo, hi) back (heap shrink, UnmapPhysicalMemory). Pools live there are a game error: their segments are given back first (logged), then the host's own release runs
static void lazy_release_note(uintptr_t lo, uintptr_t hi);
int vka_mem_release(uintptr_t lo, uintptr_t hi) {
    if (!vka_ok() || hi <= lo) return 0;
    segvec v = {0};
    pthread_mutex_lock(&g_pl);
    if (give_async()) give_map_wait(lo, hi, 1);
    pthread_rwlock_wrlock(&g_rw);
    int k = sg_find(lo); if (k < 0 || g_sg[k].hi <= lo) k++;
    while (k < g_nsg && g_sg[k].lo < hi) {
        static _Atomic int nred; if (atomic_fetch_add(&nred, 1) < 8) VRED("guest memory %#lx+%#lx is given back under live pool memory %#lx+%#lx: that memory leaves the GPU", (unsigned long)lo, (unsigned long)(hi - lo), (unsigned long)g_sg[k].lo, (unsigned long)(g_sg[k].hi - g_sg[k].lo));
        detach(k, &v);
    }
    pthread_rwlock_unlock(&g_rw); pthread_mutex_unlock(&g_pl);
    unplace_all(&v);
    lazy_release_note(lo, hi);   // pools not placed yet (DM_VK_PLACE_LAZY) over the range: their storage leaves the guest too
    fb_gone(lo, hi, 0);          // file-backed pieces there: dropped (the host maps fresh pages over the range next)
    return 0;
}

// The segments this thread found, by address block (the draws look up their vertex and uniform buffers, ~10 lookups a draw): valid while g_sg_gen stands.
// A segment is unplaced only after the last fence reserved has completed (unplace), so one still in a cache that the generation has not caught yet is not freed under
// a submission that uses it
enum { NLC = 1024 };   // direct-mapped by 64 KiB block of the address: the level's ~8,000 draws read buffers in ~1,000 segments
// Keep ownership and mapping state out of the hot lookup cache. bda already points at the first visible byte.
typedef struct { uintptr_t lo, hi; VkBuffer buf; VkDeviceAddress bda; uint32_t head; } seg_view;
typedef struct { uint64_t gen; seg_view s[NLC]; } lcache;
static __thread lcache *t_lc;
// The recording thread's cache outside TLS: a __thread variable of a dlopen'ed library is reached through the dynamic TLS descriptor resolver at every access, and the
// lookups run ~10 times a draw (profile p2: the lookup 8 % of the replay thread, the resolver in it). The first thread that records a submission (vka_mem_rec_thread) owns it
// for the life of the process; any other thread keeps its own TLS cache, so the global one is only ever touched by its owner (DM_VK_LC_GLOBAL=0: TLS for every thread)
static lcache g_rlc; static _Atomic(void *) g_rlc_tp;
void vka_mem_rec_thread(void) {
    void *tp = __builtin_thread_pointer(), *none = NULL;
    if (!atomic_load_explicit(&g_rlc_tp, memory_order_relaxed) && VKA_ENV("DM_VK_LC_GLOBAL", 1)) atomic_compare_exchange_strong(&g_rlc_tp, &none, tp);
}
static const seg_view *lookup(uintptr_t a, seg_view *tmp) {   // the segment holding a, or NULL
    lcache *c;
    if (__builtin_thread_pointer() == atomic_load_explicit(&g_rlc_tp, memory_order_relaxed)) c = &g_rlc;
    else { c = t_lc; if (!c) c = t_lc = calloc(1, sizeof *c); }
    uint64_t gen = atomic_load_explicit(&g_sg_gen, memory_order_acquire);
    seg_view *e = c ? &c->s[(a >> 16) & (NLC - 1)] : NULL;
    if (e && c->gen == gen && a >= e->lo && a < e->hi) return e;
    if (pthread_rwlock_tryrdlock(&g_rw)) {   // contended: a table edit (or, under DM_VK_MEM_LOCK_WHOLE, a placement) holds it
        uint64_t t0 = mono_ns(); pthread_rwlock_rdlock(&g_rw);
        atomic_fetch_add_explicit(c == &g_rlc ? &g_lkw_rec_ns : &g_lkw_oth_ns, mono_ns() - t0, memory_order_relaxed);
    }
    gen = atomic_load_explicit(&g_sg_gen, memory_order_relaxed);
    int i = sg_find(a); const seg_view *r = NULL;
    if (i >= 0 && a < g_sg[i].hi) {
        const seg_t *s = &g_sg[i];
        *tmp = (seg_view){s->lo, s->hi, s->buf, s->bda, s->head}; r = tmp;
        if (c) { if (c->gen != gen) { memset(c->s, 0, sizeof c->s); c->gen = gen; } *e = *tmp; }
    }
    pthread_rwlock_unlock(&g_rw);
    return r;
}
uint64_t nvn_sparse_resolve(uint64_t a, uint64_t n);   // hle_nvn.c: a sparse pool's address → the physical memory behind it, 0 when none
int vka_addr(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off, VkDeviceAddress *bda) {
    seg_view tmp; const seg_view *g = lookup((uintptr_t)addr, &tmp);
    int ok = g && addr + len <= g->hi;
    // 350: an address in a sparse virtual pool is the physical pool's memory behind it (nvn_sparse_resolve: Android has no CPU alias of those pages)
    if (!ok) { uint64_t ph = nvn_sparse_resolve(addr, len ? len : 1); if (ph && ph != addr) { g = lookup((uintptr_t)ph, &tmp); ok = g && ph + len <= g->hi; if (ok) addr = ph; } }
    if (ok) { if (buf) *buf = g->buf; if (off) *off = addr - g->lo + g->head; if (bda) *bda = g->bda ? g->bda + (addr - g->lo) : 0; }
    // 350: a range across several physical pools of a virtual pool, as one range of a sparse buffer (vka_vwin_run; no device address of its own)
    else if (len && buf && off && vka_vwin_run(addr, len, buf, off) == len) { if (bda) *bda = 0; ok = 1; }
    return ok;
}

// Diagnostics (DM_VK_NANSCAN): the segment holding addr and its neighbours
void vka_mem_describe(uint64_t addr, char *out, size_t n) {
    pthread_rwlock_rdlock(&g_rw);
    int i = sg_find((uintptr_t)addr); size_t o = 0;
    o += (size_t)snprintf(out + o, n - o, "%d segments; ", g_nsg);
    for (int k = i - 1; k <= i + 1 && o < n; k++) if (k >= 0 && k < g_nsg)
        o += (size_t)snprintf(out + o, n - o, "%s[%#lx-%#lx refs %d mem %#llx] ", k == i ? "*" : "", (unsigned long)g_sg[k].lo, (unsigned long)g_sg[k].hi, g_sg[k].refs, (unsigned long long)(uintptr_t)g_sg[k].mem);
    pthread_rwlock_unlock(&g_rw);
}
uint64_t nvn_sparse_run(uint64_t addr, uint64_t len, uint64_t *physical);
uint64_t vka_vwin_run(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off);
// nvn_sparse_run, kept per thread while the pools' maps stand (nvn_sparse_gen): it walks the range page by page, and every draw asks for the same streams again
static uint64_t sparse_run_kept(uint64_t addr, uint64_t len, uint64_t *physical) {
    enum { SLOTS = 2048 };
    typedef struct { uint64_t a, n, gen, k, ph; } slot;
    static _Thread_local slot *c;
    if (!c && !(c = calloc(SLOTS, sizeof *c))) return nvn_sparse_run(addr, len, physical);
    uint64_t gen = nvn_sparse_gen() + 1; slot *e = &c[((addr >> 4) ^ (addr >> 15) ^ len * 0x9E3779B1u) % SLOTS];   // (+ 1: an empty slot is generation 0)
    if (e->a != addr || e->n != len || e->gen != gen) { uint64_t ph = 0, k = nvn_sparse_run(addr, len, &ph); *e = (slot){addr, len, gen, k, ph}; }
    *physical = e->ph; return e->k;
}
enum { VW_LEN_MAX = 256 << 20 };   // a longer range (a stream bound without a size) keeps its first run
uint64_t vka_addr_run(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off) {
    seg_view tmp; const seg_view *g = lookup((uintptr_t)addr, &tmp); uint64_t n = 0, at = addr, most = len;
    // A sparse pool's address (350, vka_addr): only the bytes up to the end of its first run follow on in physical memory. Past it the pool goes on elsewhere, and the physical
    // memory there is another resource's (The Witcher 3 Remastered: vertex streams over two runs of one physical pool drew spikes and stretched meshes, more the longer it ran)
    if (!g) {
        uint64_t ph = 0, k = len ? sparse_run_kept(addr, len, &ph) : 0; static _Atomic int split;
        if (k && ph && (g = lookup((uintptr_t)ph, &tmp))) { at = ph; most = k; }
        if (g && !VKA_ENV("DM_VK_VSPLIT", 1)) most = len;   // (diagnostic: the whole range taken as following on, as before)
        if (g && k < len) {   // (counted: how often a range the game binds in one piece is split)
            int c = atomic_fetch_add(&split, 1) + 1;
            if (c <= 8 || !(c & (c - 1))) VLOG("virtual pool range %#llx+%#llx: its first run is %#llx bytes (%d such lookups%s)", (unsigned long long)addr, (unsigned long long)len, (unsigned long long)k, c, len > VW_LEN_MAX ? "; bound without a size" : "");
        }
    }
    if (g) { n = g->hi - at; if (n > most) n = most; *buf = g->buf; *off = at - g->lo + g->head; }
    if (n < len && len <= VW_LEN_MAX) { VkBuffer wb; VkDeviceSize wo; if (vka_vwin_run(addr, len, &wb, &wo) == len) { *buf = wb; *off = wo; n = len; } }   // 350: a virtual pool range of several runs (vka_vwin_run)
    return n;
}

// GPU-only operands may name a sparse reservation. Keep CPU-visible lookups strict: success there
// also authorizes a direct load from the original address. Both the mapping and VkBuffer must cover the run.
extern uint64_t nvn_sparse_buffer_run(uint64_t a, uint64_t n, uint64_t *physical);
uint64_t vka_buffer_run(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off, uint64_t *physical) {
    // Cherry: vka_addr_run itself resolves a sparse pool's address (350), which would report the virtual address as the physical one; the pool's own run goes first
    // (nvn_sparse_buffer_run rejects an address outside the virtual pools cheaply), then the plain lookup and the windows across physical pools
    uint64_t p = addr, ph = 0, n = nvn_sparse_buffer_run(addr, len, &ph);
    if (n && ph) { p = ph; n = vka_addr_run(ph, n, buf, off); }
    if (!n) { p = addr; n = vka_addr_run(addr, len, buf, off); }
    if (physical) *physical = p;
    return n;
}

// Windows over a virtual pool (ported from Peanuts, MaliPeanutGPT vka_mem.c): a range the game gives the GPU in one piece (a storage, index, vertex or indirect buffer) whose bytes lie in
// several runs of physical memory, which nvn_sparse_resolve cannot make one buffer range. A virtual pool is built from the game's physical pools mapped at virtual offsets of their own,
// and each physical pool is placed as a segment (one VkDeviceMemory, one VkBuffer) of its own: Resident Evil 4 (RE Engine) builds a 64 GB virtual pool of 4 MB physical pools, and a
// buffer across two of them was "not in placed guest RAM" (storage buffers unbound, index buffers skipped: missing and black geometry, and its culling's indirect draws took 63 ms).
// The window is one sparse buffer over the range (sparse binding and residency), whose 64 KiB granules are bound, in virtual order, to the memory the segments already hold: no copy, and
// the GPU's writes to it are the game's. Binds go through vka_sparse.c's queue (before the next submission, which every later one waits for); the pieces are looked up again when the
// segment table or the virtual pools' maps change. A gap with nothing mapped stays unbound and reads 0. DM_VK_VWIN=0 turns it off (read once)
uint64_t nvn_sparse_run(uint64_t addr, uint64_t len, uint64_t *physical);   // hle_nvn.c: the first run of [addr, addr+len) mapped to consecutive physical memory
uint64_t nvn_sparse_gen(void);
void mtl_pool_need(const void *addr, uint64_t len, const char *why);
enum { VW_MAX = 512, VW_PIECES = 256, VW_GRAN = 65536, VW_ZERO = 1 << 20 };   // (350: Resident Evil 4 used all of 24 in its first gameplay frames)
typedef struct { uint64_t v, n; VkDeviceMemory mem; VkDeviceSize moff; uint64_t uid; } vpiece;   // uid: the segment's (seg_t; 0: the zeroed memory)
typedef struct { uint64_t lo, hi; VkBuffer buf; uint64_t sg, sp; int np, real, ready, wide, bad, idx; vpiece p[VW_PIECES]; uint64_t sh, size; int skipped, logged; uint64_t fsg, fsp; } vwin;   // (real: the pieces of physical memory, np with the zero ones; sh, size, skipped: vw_plan; fsg, fsp: sg and sp when its plan last failed)
static vwin g_vw[VW_MAX]; static int g_nvw; static pthread_mutex_t g_vwmu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t vw_up(uint64_t n) { return (n + VW_GRAN - 1) & ~(uint64_t)(VW_GRAN - 1); }
// The pieces of physical memory (each inside one segment) behind [lo, hi), by virtual address, merged where both the virtual and the memory offsets follow on; -1: a piece the granule
// cannot bind (its virtual start, its memory offset, or its rounded-up end past its segment)
// The whole segment (memory, number, sparse_ok), not lookup's short view of it: read through a seg_t the view gave a buffer's handle for the memory and a chance value for sparse_ok,
// so windows were refused or bound to a handle that is no memory (The Witcher 3 Remastered: buffers cut, and a SIGSEGV in vkQueueBindSparse)
static int seg_at(uintptr_t a, seg_t *out) {
    pthread_rwlock_rdlock(&g_rw);
    int i = sg_find(a), ok = i >= 0 && a < g_sg[i].hi; if (ok) *out = g_sg[i];
    pthread_rwlock_unlock(&g_rw); return ok;
}
static int vw_pieces(uint64_t lo, uint64_t hi, vpiece *out, int cap, char *why, size_t nw) {
    int np = 0; why[0] = 0;
    for (uint64_t pos = lo; pos < hi;) {
        uint64_t ph = 0, k = nvn_sparse_run(pos, hi - pos, &ph);
        if (!k) { pos = (pos + 4096) & ~4095ull; continue; }   // nothing mapped here
        mtl_pool_need((const void *)(uintptr_t)ph, k, "a buffer in an NVN virtual pool");
        for (uint64_t done = 0; done < k;) {
            seg_t tmp; const seg_t *g = &tmp;
            if (!seg_at((uintptr_t)(ph + done), &tmp)) break;   // not placed (it stays unbound)
            if (!g->sparse_ok) { snprintf(why, nw, "memory at %#llx is of a type sparse buffers do not take", (unsigned long long)(ph + done)); return -1; }
            uint64_t n = g->hi - (ph + done); if (n > k - done) n = k - done;
            VkDeviceSize moff = (ph + done) - g->lo + g->head, segsz = g->hi - g->lo + g->head;   // (a segment's buffer is bound to its memory at 0; head: the prefix a join will fill)
            uint64_t v = pos + done;
            if ((v - lo) % VW_GRAN || moff % VW_GRAN || moff + vw_up(n) > segsz) {
                snprintf(why, nw, "piece at virtual +%#llx (%#llx bytes) is %#llx into its segment of %#llx bytes (sparse granule %u)", (unsigned long long)(v - lo), (unsigned long long)n, (unsigned long long)moff, (unsigned long long)segsz, VW_GRAN); return -1; }
            if (np && out[np - 1].uid == g->uid && out[np - 1].v + out[np - 1].n == v && out[np - 1].moff + out[np - 1].n == moff && !(out[np - 1].n % VW_GRAN)) out[np - 1].n += n;
            else { if (np == cap) { snprintf(why, nw, "more than %d pieces", cap); return -1; } out[np++] = (vpiece){v, n, g->mem, moff, g->uid}; }
            done += n;
        }
        pos += k;
    }
    return np;
}
// A virtual pool that starts off the granule (mmap gives 4 KiB pages) makes every piece of a window start and end off the granule in
// virtual offsets and in memory offsets by the same amount, so vw_pieces refused it and the range stayed cut at its first run (Devil May Cry 5: 0x5000 / 0xd000 into a granule). DM_VK_VW_PHASE=1 (default, read once) makes each window's sparse buffer start sh bytes before lo, sh the phase of the piece
// at the address the window was made for, and binds every piece of that phase from the granule that holds its start; a piece at another phase reads the zeroed memory (vw_plan)
static int vw_phase_on(void) { static int on = -1; if (on < 0) on = VKA_ENV("DM_VK_VW_PHASE", 1); return on; }
// The pieces behind [lo, hi) as vw_pieces finds them, without its granule test, each with its segment's size; -1: more than cap pieces, or memory sparse buffers do not take
static int vw_runs(uint64_t lo, uint64_t hi, vpiece *out, uint64_t *segsz, int cap, char *why, size_t nw) {
    int np = 0; why[0] = 0;
    for (uint64_t pos = lo; pos < hi;) {
        uint64_t ph = 0, k = nvn_sparse_run(pos, hi - pos, &ph);
        if (!k) { pos = (pos + 4096) & ~4095ull; continue; }
        mtl_pool_need((const void *)(uintptr_t)ph, k, "a buffer in an NVN virtual pool");
        for (uint64_t done = 0; done < k;) {
            seg_t g;
            if (!seg_at((uintptr_t)(ph + done), &g)) break;
            if (!g.sparse_ok) { snprintf(why, nw, "memory at %#llx is of a type sparse buffers do not take", (unsigned long long)(ph + done)); return -1; }
            uint64_t n = g.hi - (ph + done), v = pos + done; if (n > k - done) n = k - done;
            VkDeviceSize moff = (ph + done) - g.lo + g.head;
            if (np && out[np - 1].uid == g.uid && out[np - 1].v + out[np - 1].n == v && out[np - 1].moff + out[np - 1].n == moff) out[np - 1].n += n;
            else { if (np == cap) { snprintf(why, nw, "more than %d pieces", cap); return -1; } segsz[np] = g.hi - g.lo + g.head; out[np++] = (vpiece){v, n, g.mem, moff, g.uid}; }
            done += n;
        }
        pos += k;
    }
    return np;
}
// The phase of the memory behind a: (its memory offset - (a - lo)) modulo the granule; 0 when a is not mapped or not placed
static uint64_t vw_phase_at(uint64_t lo, uint64_t a) {
    uint64_t ph = 0; seg_t g;
    if (!nvn_sparse_run(a, 1, &ph) || !seg_at((uintptr_t)ph, &g)) return 0;
    return (ph - g.lo + g.head - (a - lo)) & (VW_GRAN - 1);
}
// The pieces of a window whose buffer offset 0 is virtual lo - sh, each widened to the granules that hold it (granule-aligned in the buffer and in its memory, inside its
// segment). A piece at another phase, or whose widened range leaves its segment or reaches a byte of another piece, is not bound (*skipped: vw_fill gives its granules the
// zeroed memory), so no mapped byte is ever bound to another byte's memory. The pieces' v is the virtual address of their buffer offset; -1: as vw_runs
static int vw_plan(const vwin *w, vpiece *out, int cap, int *skipped, char *why, size_t nw) {
    static vpiece in[VW_PIECES]; static uint64_t sz[VW_PIECES];   // (the caller holds g_vwmu)
    int n = vw_runs(w->lo, w->hi, in, sz, VW_PIECES, why, nw), k = 0; uint64_t end = 0;
    *skipped = 0;
    if (n < 0) return -1;
    for (int i = 0; i < n; i++) {
        uint64_t x = in[i].v - w->lo + w->sh, r = in[i].moff & (VW_GRAN - 1), b = x - r, len = vw_up(in[i].n + r), v0 = in[i].v - r;
        int fit = (x & (VW_GRAN - 1)) == r && in[i].moff - r + len <= sz[i] && b >= end && b + len <= w->size &&
                  (!i || in[i - 1].v + in[i - 1].n <= v0) && (i + 1 == n || in[i + 1].v >= v0 + len);   // (pieces are in virtual order: the neighbours decide)
        if (!fit) { ++*skipped; continue; }
        if (k == cap) { snprintf(why, nw, "more than %d pieces", cap); return -1; }
        out[k++] = (vpiece){w->lo - w->sh + b, len, in[i].mem, in[i].moff - r, in[i].uid}; end = b + len;
    }
    return k;
}
// A window with skipped pieces serves a range only when it binds every mapped byte of [a, a + len) to that byte's own memory (the callers take a range whole or not at all);
// else the caller keeps the range's first run, as without the window
static int vw_holds(const vwin *w, uint64_t a, uint64_t len) {
    static vpiece in[VW_PIECES]; static uint64_t sz[VW_PIECES]; char why[200];   // (the caller holds g_vwmu)
    int n = vw_runs(a, a + len, in, sz, VW_PIECES, why, sizeof why);
    for (int i = 0; i < n; i++) {
        uint64_t x = in[i].v - w->lo + w->sh; int held = 0;
        for (int j = 0; j < w->np && !held; j++) {
            uint64_t b = w->p[j].v - (w->lo - w->sh);
            held = w->p[j].uid == in[i].uid && b <= x && x + in[i].n <= b + w->p[j].n && w->p[j].moff + (x - b) == in[i].moff;
        }
        if (!held) return 0;
    }
    return n > 0 && in[0].v == a;
}
// 350: the granules of a window that no piece covers (pages the game has not mapped, the room before addr and after its end) are bound to VW_ZERO bytes of zeroed memory,
// every one to the same memory: a range of a sparse buffer left unbound is not resident, and a GPU that reads there (Turnip on the Adreno 830: an index fetch past the
// draw's indices) faults and the device is lost (350test13/14: GPU hang at frame 3350, then at 1242 with more windows bound). Reads there give 0, as an unmapped page of a
// virtual pool on the console; writes land in the shared zero memory and are lost, as there
static VkDeviceMemory vw_zero(void) {
    static VkDeviceMemory m; static int tried;
    if (tried) return m;
    tried = 1;
    uint32_t t = UINT32_MAX, bits = V.vw_mask;
    for (uint32_t i = 0; i < V.memp.memoryTypeCount && t == UINT32_MAX; i++)
        if ((bits >> i & 1) && (V.memp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) t = i;
    if (t == UINT32_MAX) for (uint32_t i = 0; i < V.memp.memoryTypeCount && t == UINT32_MAX; i++) if (bits >> i & 1) t = i;   // (host-visible types are coherent on these GPUs; a cached non-coherent one is not flushed: no flush entry in vka_fns)
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = VW_ZERO, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &m)) { m = VK_NULL_HANDLE; VRED("virtual windows: no zeroed memory for their unmapped granules (types %#x): those stay unbound", bits); return m; }
    void *q = NULL;
    if ((V.memp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !vk.vkMapMemory(V.dev, m, 0, VK_WHOLE_SIZE, 0, &q) && q) {
        memset(q, 0, VW_ZERO);
        vk.vkUnmapMemory(V.dev, m);
    }
    VLOG("virtual windows: unmapped granules read %u KiB of zeroed memory of type %u%s", VW_ZERO >> 10, t, q ? "" : " (not host-visible: not cleared)");
    return m;
}
// The pieces with the gaps between them (granule-rounded, in [lo, hi)) filled by zero pieces; -1: more than cap
static int vw_fill(uint64_t lo, uint64_t hi, const vpiece *in, int n, vpiece *out, int cap) {
    VkDeviceMemory z = vw_zero(); int k = 0; uint64_t at = lo;
    for (int i = 0; i <= n; i++) {
        uint64_t end = i < n ? in[i].v : hi;   // (pieces start on granules, vw_pieces)
        while (z && at < end) {
            uint64_t m = end - at; if (m > VW_ZERO) m = VW_ZERO;
            if (k == cap) return -1;
            out[k++] = (vpiece){at, m, z, 0, 0}; at += m;
        }
        if (i < n) { if (k == cap) return -1; out[k++] = in[i]; at = in[i].v + vw_up(in[i].n); }
    }
    return k;
}
#define VW_SAME(a, b) ((a).v == (b).v && (a).n == (b).n && (a).mem == (b).mem && (a).uid == (b).uid && (a).moff == (b).moff)
// Make the window's binds current (caller holds g_vwmu): the pieces it has that are gone are unbound, the new ones bound (both queued: vks_buf_bind); 1 = current
static int vw_sync(vwin *w) {
    uint64_t sg = atomic_load_explicit(&g_sg_gen, memory_order_acquire), sp = nvn_sparse_gen();   // (read before the pieces: a change while they are looked up makes the next call look again)
    if (w->ready && w->sg == sg && w->sp == sp) return 1;
    if (w->fsg == sg && w->fsp == sp) return 0;   // (planned with these maps already: g_sg_gen starts at 1)
    vpiece pp[VW_PIECES], np[VW_PIECES]; char why[200]; int skipped = 0;
    int n = vw_phase_on() ? vw_plan(w, pp, VW_PIECES, &skipped, why, sizeof why) : vw_pieces(w->lo, w->hi, pp, VW_PIECES, why, sizeof why), real = n;
    uint64_t base = w->lo - w->sh;   // (the virtual address of the buffer's offset 0)
    if (n >= 0 && (n = vw_fill(base, base + w->size, pp, n, np, VW_PIECES)) < 0) snprintf(why, sizeof why, "more than %d pieces with its unmapped granules (%d of them memory)", VW_PIECES, real);
    if (n < 0) { w->fsg = sg; w->fsp = sp; static _Atomic int k; if (atomic_fetch_add(&k, 1) < 6) VRED("virtual window %#llx+%#llx: %s: the range stays cut at its first run", (unsigned long long)w->lo, (unsigned long long)(w->hi - w->lo), why); return 0; }
    if (w->wide && !w->ready && (skipped || real <= 0)) return 0;   // (a new wide window that does not fit: nothing is queued for it, so vka_vwin_run can give its place back)
    for (int i = 0; i < w->np; i++) {
        int keep = 0; for (int j = 0; j < n && !keep; j++) keep = VW_SAME(w->p[i], np[j]);
        if (!keep) vks_buf_bind(w->buf, w->p[i].v - base, vw_up(w->p[i].n), VK_NULL_HANDLE, 0, 0);
    }
    int nb = 0;
    for (int j = 0; j < n; j++) {
        int had = 0; for (int i = 0; i < w->np && !had; i++) had = VW_SAME(w->p[i], np[j]);
        if (!had) { vks_buf_bind(w->buf, np[j].v - base, vw_up(np[j].n), np[j].mem, np[j].moff, np[j].uid); nb++; }
    }
    static _Atomic int logged; if (nb && atomic_fetch_add(&logged, 1) < 16)
        VLOG("virtual window %#llx+%#llx: %d piece%s of physical memory bound as one buffer (%d new binds)", (unsigned long long)w->lo, (unsigned long long)(w->hi - w->lo), n, n == 1 ? "" : "s", nb);
    if (nb && real > 0) {   // (DM_VK_VW_PHASE: each line once a window, at most 64 of each kind)
        static _Atomic int ka, kb, kc; unsigned long long lo = w->lo, sz = w->hi - w->lo, sh = w->sh;
        if (sh && !(w->logged & 1) && atomic_fetch_add(&ka, 1) < 64) { w->logged |= 1; VLOG("virtual window %#llx+%#llx: shifted by %#llx (phase of %d pieces)", lo, sz, sh, real); }
        if (sh && !skipped && !(w->logged & 2) && atomic_fetch_add(&kb, 1) < 64) { w->logged |= 2; VLOG("virtual window %#llx+%#llx: shifted by %#llx, %d pieces, fully bound", lo, sz, sh, real); }
        if (skipped && !(w->logged & 4) && atomic_fetch_add(&kc, 1) < 64) { w->logged |= 4; VRED("virtual window %#llx+%#llx: %d of %d pieces at another phase than %#llx (or sharing a granule with another piece) are left out; ranges that reach them stay cut at their first run", lo, sz, skipped, skipped + real, sh); }
    }
    memcpy(w->p, np, (size_t)n * sizeof *np); w->np = n; w->real = real; w->skipped = skipped; w->sg = sg; w->sp = sp; w->ready = 1;
    return 1;
}
static vwin *vw_new(uint64_t lo, uint64_t hi, uint64_t sh) {
    if (g_nvw == VW_MAX) { VRED_ONCE("virtual windows: all %d in use, a range stays cut at its first run", VW_MAX); return NULL; }
    uint64_t size = hi - lo + (vw_phase_on() ? VW_GRAN : 0);   // (DM_VK_VW_PHASE: room for the shift, the granule after the range bound to the zeroed memory)
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                 VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT};
    VkExternalMemoryBufferCreateInfo ei = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    if (V.fd_alias && vw_external()) bi.pNext = &ei;   // (the guest memory it is bound to is exported)
    VkBuffer b = VK_NULL_HANDLE; VkResult r = vk.vkCreateBuffer(V.dev, &bi, NULL, &b);
    if (r) { VRED_ONCE("virtual window: vkCreateBuffer %d (%llu bytes): a range stays cut at its first run", r, (unsigned long long)(hi - lo)); return NULL; }
    VkMemoryRequirements mr; vk.vkGetBufferMemoryRequirements(V.dev, b, &mr);
    if (!mr.alignment || VW_GRAN % mr.alignment || !mr.memoryTypeBits) {
        VRED_ONCE("virtual window: the sparse buffer needs alignment %llu and memory types %#x, not the guest type %u at %u: ranges stay cut at their first run", (unsigned long long)mr.alignment, mr.memoryTypeBits, V.guest_type, VW_GRAN);
        vk.vkDestroyBuffer(V.dev, b, NULL); return NULL;
    }
    if (g_nvw && !(g_nvw & (g_nvw - 1))) VLOG("virtual windows: %d made", g_nvw);
    vwin *w = &g_vw[g_nvw++]; memset(w, 0, sizeof *w); w->lo = lo; w->hi = hi; w->buf = b; w->sh = sh; w->size = size; return w;
}
// [addr, addr + len) of a virtual pool as one range of a sparse buffer (*buf at *off), len bytes of it; 0: not possible (the caller keeps what it had)
uint64_t vka_vwin_run(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off) {
    static int on = -1; if (on < 0) on = V.sparse_buf && VKA_ENV("DM_VK_VWIN", 1) && vks_timeline();
    if (!on || !len || vka_hung()) return 0;
    uint64_t ph = 0; if (!nvn_sparse_run(addr, 1, &ph)) return 0;   // not in a virtual pool (or its first byte unmapped): nothing to window
    // The window starts at addr itself, not at its granule: a sparse buffer's offsets only have to follow the memory's (the pools are 2 MiB aligned)
    // 350: the window starts at addr's 64 KiB granule: a virtual pool maps its physical pools at granule offsets, so a piece's memory offset then lies on a granule too
    // (from addr itself, a buffer 0x2a0c30 into its pool was refused on Turnip: "piece ... is 0x2a0c30 into its segment")
    uint64_t lo = addr & ~(uint64_t)(VW_GRAN - 1), hi = lo + vw_up(addr + len - lo), r = 0;
    pthread_mutex_lock(&g_vwmu);
    // A window over whole 8 MiB steps first (wide): thousands of small vertex streams would each take one of the VW_MAX. One that cannot bind all its pieces gives
    // its place back if it is new, or is not used again after a later change of the maps (bad: its buffer may be in use), and the range gets a window of its own
    enum { VW_STEP = 8 << 20 };
    static int given;   // wide windows whose place was given back: they count for the number up to which wide ones are tried, so a game whose steps do not fit stops trying
    vwin *w = NULL;
    for (int i = 0; i < g_nvw && !w; i++) if (!g_vw[i].bad && g_vw[i].lo <= addr && addr + len <= g_vw[i].hi) {
        w = &g_vw[i];
        if (w->wide && (!vw_sync(w) || w->skipped || w->real <= 0)) { w->bad = 1; w = NULL; }
    }
    if (!w && g_nvw + given < VW_MAX / 2 && hi - lo <= VW_STEP && !vw_phase_at(lo, addr)) {
        uint64_t wl = lo & ~(uint64_t)(VW_STEP - 1), wh = (hi + VW_STEP - 1) & ~(uint64_t)(VW_STEP - 1);
        if ((w = vw_new(wl, wh, 0))) {
            w->wide = 1;
            if (!vw_sync(w)) { vk.vkDestroyBuffer(V.dev, w->buf, NULL); g_nvw--; given++; w = NULL; }
        }
    }
    if (!w) {
        // DM_VK_VW_PHASE: the shift is the phase of addr's own memory, kept for the window's life; one the descriptor offset alignments do not divide is not taken (the offsets
        // handed out keep addr's remainder by them: the storage buffers' DMSH_VK_SSBO_ALIGN rounding, index and texel buffer offsets)
        uint64_t sh = vw_phase_on() ? vw_phase_at(lo, addr) : 0, al = V.sb_align;
        if (V.ub_align > al) al = V.ub_align;
        if (V.props.limits.minTexelBufferOffsetAlignment > al) al = V.props.limits.minTexelBufferOffsetAlignment;
        if (sh && al && sh % al) { VRED_ONCE("virtual window %#llx+%#llx: a shift of %#llx is not a multiple of the descriptor offset alignment %llu: not shifted", (unsigned long long)lo, (unsigned long long)(hi - lo), (unsigned long long)sh, (unsigned long long)al); sh = 0; }
        w = vw_new(lo, hi, sh);
    }
    if (w && vw_sync(w) && w->real > 0 && (!w->skipped || vw_holds(w, addr, len))) { *buf = w->buf; *off = addr - w->lo + w->sh; r = len; }
    pthread_mutex_unlock(&g_vwmu);
    return r;
}

// A storage buffer whose bytes lie in several pieces of physical memory, as one range (DM_VK_SSBO_OPEN). A shader that reaches a buffer through an address in a uniform buffer
// (DMSH_VK_KIND_SBUF_UBO, vka_bind.c) gives no size, and the range ended with the first piece: the shader's stores past it were dropped and its loads read 0. Resident Evil 4 grows
// its material buffer in a virtual pool piece by piece: in two logs (2026-12-30) only the materials in the first piece held data, every one past it was zero, and their pixels
// sampled the 1x1 default texture. A sized range over several pieces was not bound at all. *windowed: *buf is a window's, and the range is not consecutive in physical memory
#include "vka_ssbo_open.h"
uint64_t vka_ssbo_run(uint64_t addr, uint64_t size, uint64_t most, VkBuffer *buf, VkDeviceSize *off, uint64_t *physical, int *windowed) {
    uint64_t want = size && size < most ? size : most, run = vka_buffer_run(addr, want, buf, off, physical);
    *windowed = 0;
    if (!run || run >= want || *physical == addr) return run;   // (*physical == addr: not a virtual pool's, or a window already)
    if (!VKA_ENV("DM_VK_SSBO_OPEN", DM_GAME_SSBO_OPEN)) return run;   // (the profile's ssbo_open: the RE Engine's games)
    uint64_t len = want;
    if (!size) {
        enum { SLOTS = 256 };
        static _Thread_local struct { uint64_t a, gen, n; } kept[SLOTS];
        uint64_t gen = nvn_sparse_gen() + 1; typeof(&kept[0]) e = &kept[((addr >> 4) ^ (addr >> 13)) % SLOTS];
        if (e->a != addr || e->gen != gen) { e->a = addr; e->gen = gen; e->n = vkso_extent(addr, nvn_sparse_run); }
        len = e->n < most ? e->n : most;
    }
    if (len <= run) return run;
    VkBuffer b; VkDeviceSize o;
    if (vka_vwin_run(addr, len, &b, &o) != len) return run;
    static _Atomic int nl; int c = atomic_fetch_add(&nl, 1) + 1;
    if (c <= 12 || !(c & (c - 1))) VLOG("storage buffer %#llx (%s): %#llx bytes bound over several pieces, the first one holds %#llx (%d such bindings; DM_VK_SSBO_OPEN)", (unsigned long long)addr,
                                        size ? "sized" : "no size", (unsigned long long)len, (unsigned long long)run, c);
    *buf = b; *off = o; *windowed = 1;
    return len;
}

// The index buffer of an indirect draw (DM_VK_INDEX_OPEN, live, default 1). Its first index and index count are on the GPU, so the draw names only an address, and only the
// first index was looked up: the buffer bound was the first piece's physical memory, and past that piece the GPU fetched whatever lies next there as indices (a mesh drawn
// with stretched triangles, another one each run, as the pools' pieces fall). When the pool goes on elsewhere the draw binds a window over the 16 MiB steps from its address
// on (as far as vkso_extent looks), one window a step for every mesh in it. 1: *buf at *off holds the indices; 0: one piece, not a virtual pool, or no window: as before
int vka_index_open(uint64_t addr, VkBuffer *buf, VkDeviceSize *off) {
    enum { SLOTS = 1024, SPAN = 3 * VKSO_STEP };
    typedef struct { uint64_t a, sp, sg; VkBuffer b; VkDeviceSize o; } slot;
    static int on = -1; if (on < 0) on = V.sparse_buf && VKA_ENV("DM_VK_VWIN", 1) && vks_timeline();
    if (!on || !VKA_ENV("DM_VK_INDEX_OPEN", 1) || vka_hung()) return 0;
    static _Thread_local slot *c; if (!c && !(c = calloc(SLOTS, sizeof *c))) return 0;
    uint64_t sp = nvn_sparse_gen(), sg = atomic_load_explicit(&g_sg_gen, memory_order_acquire); slot *e = &c[((addr >> 4) ^ (addr >> 14)) % SLOTS];
    if (e->a == addr && e->sp == sp && e->sg == sg) { *buf = e->b; *off = e->o; return e->b != VK_NULL_HANDLE; }
    *e = (slot){addr, sp, sg, VK_NULL_HANDLE, 0};
    uint64_t lo = addr & ~(uint64_t)(VKSO_STEP - 1), hi = lo + SPAN, ph = 0, run = nvn_sparse_run(addr, hi - addr, &ph), n = run ? vkso_extent(addr, nvn_sparse_run) : 0;
    if (n <= run) return 0;
    pthread_mutex_lock(&g_vwmu);
    vwin *w = NULL; uint64_t sh = vw_phase_on() ? vw_phase_at(lo, addr) : 0;
    for (int i = 0; i < g_nvw && !w; i++) if (g_vw[i].idx && g_vw[i].lo == lo && g_vw[i].sh == sh) w = &g_vw[i];
    if (!w && (w = vw_new(lo, hi, sh))) w->idx = 1;
    int ok = w && vw_sync(w) && w->real > 0 && (!w->skipped || vw_holds(w, addr, n));
    if (ok) { e->b = w->buf; e->o = addr - w->lo + w->sh; }
    pthread_mutex_unlock(&g_vwmu);
    static _Atomic int nl, nf;
    if (!ok) { if (atomic_fetch_add(&nf, 1) < 6) VRED("indirect draw: index buffer %#llx goes on in another piece of memory after %#llx bytes and no window holds it: its later indices are wrong", (unsigned long long)addr, (unsigned long long)run); return 0; }
    int k = atomic_fetch_add(&nl, 1) + 1;
    if (k <= 8 || !(k & (k - 1))) VLOG("indirect draw: index buffer %#llx bound over several pieces, %#llx bytes, the first one holds %#llx (%d such lookups; DM_VK_INDEX_OPEN)", (unsigned long long)addr, (unsigned long long)n, (unsigned long long)run, k);
    *buf = e->b; *off = e->o; return 1;
}

// Raw global memory's sink (dmsh_abi.h DMSH_GMEM_MAP_*, entry 0's words 6 and 7; vk_android_spv.py gmem_sink): the device address of a buffer of its own that the library's
// branchless helpers load from and store to when an address lies in no pool, so such an access touches no guest memory (the translator's helpers skipped it in a branch).
// The buffer is 16 KiB, the sink the 8 KiB-aligned address in it. Made once; 0 without buffer device addresses or when it could not be made (logged)
static VkBuffer g_sink_buf;
// DM_VK_SINK_FILL=<hex word> (live, diagnostic): the sink's buffer is filled with that word at each submission's texture prepare, so a draw whose loads by raw global
// memory fall in no pool reads it (a picture that changes with the word: those loads miss the table); 0 or unset: left alone
void vka_mem_sink_fill(VkCommandBuffer cb) {
    char e[24]; if (!g_sink_buf || !vka_env_str("DM_VK_SINK_FILL", e, sizeof e) || !*e) return;
    uint32_t v = (uint32_t)strtoul(e, NULL, 16); if (!v) return;
    vk.vkCmdFillBuffer(cb, g_sink_buf, 0, VK_WHOLE_SIZE, v);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    static _Atomic int n; if (atomic_fetch_add(&n, 1) < 3) VLOG("sink fill: raw global memory's sink filled with %#x (DM_VK_SINK_FILL)", v);
}
uint64_t vka_mem_sink(void) {
    static uint64_t bda; static int tried;
    if (tried || !V.bda) return bda;
    tried = 1;
    VkBuffer b; VkDeviceMemory mem; VkMemoryRequirements mr;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * VKA_GMEM_SINK_ALIGN, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vk.vkCreateBuffer(V.dev, &bi, NULL, &b)) { VRED("raw global memory sink: vkCreateBuffer failed"); return 0; }
    vk.vkGetBufferMemoryRequirements(V.dev, b, &mr);
    uint32_t t = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (t == UINT32_MAX) t = vka_mem_type(mr.memoryTypeBits, 0, 0);
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &af, .allocationSize = mr.size, .memoryTypeIndex = t};
    if (t == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &mem)) { VRED("raw global memory sink: no memory"); vk.vkDestroyBuffer(V.dev, b, NULL); return 0; }
    vk.vkBindBufferMemory(V.dev, b, mem, 0);
    VkBufferDeviceAddressInfo bdi = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b};
    bda = vka_gmem_sink_at(vk.vkGetBufferDeviceAddress(V.dev, &bdi));   // 8 KiB aligned inside the buffer: its low word never reads as a hint (vka_gmem.h)
    g_sink_buf = b;
    return bda;   // (kept for the process's life)
}

// The placed segments in address order (raw global memory's table, vka_draw.c gmem_map): at most max, the count returned
// 350 (ported from Peanuts, MaliPeanutGPT vka_mem.c chunks_walk): the placed runs of the sparse virtual pools too, at their virtual addresses with the device address of the physical
// memory behind them, merged into the table in address order. A shader that loads at an address of a virtual pool by raw global memory found no entry before and read the sink
// (zeros): Resident Evil 4's G-buffer pixel shaders load each instance's data that way (its 64 GB virtual pool of 4 MB physical pools), and drew black. A run whose physical memory
// is not placed is skipped (an access there reads the sink, as before)
int nvn_sparse_runs(uint64_t *vlo, uint64_t *vhi, uint64_t *plo, int max);
int vka_mem_chunks(uint64_t *lo, uint64_t *hi, uint64_t *bda, int max) {
    int vcap = max > 0 ? max : 0, nvr = 0;   // as many runs as the table has entries: a run left out reads the sink (zeros)
    uint64_t *vbuf = vcap ? malloc((size_t)vcap * 3 * sizeof(uint64_t)) : NULL;
    if (vbuf) nvr = nvn_sparse_runs(vbuf, vbuf + vcap, vbuf + 2 * vcap, vcap);
    static _Atomic int peak = 1024; int pk = atomic_load(&peak); if (nvr > pk) { atomic_store(&peak, nvr + 512); VLOG("raw global memory: %d runs of virtual pools (the table holds %d)", nvr, max); }
    uint64_t *tmp = nvr > 0 ? malloc((size_t)max * 6 * sizeof(uint64_t)) : NULL;
    uint64_t *dlo = tmp ? tmp : lo, *dhi = tmp ? tmp + max : hi, *dbda = tmp ? tmp + 2 * max : bda;
    pthread_rwlock_rdlock(&g_rw);
    int n = 0; for (int i = 0; i < g_nsg && n < max; i++) if (g_sg[i].bda) { dlo[n] = g_sg[i].lo; dhi[n] = g_sg[i].hi; dbda[n] = g_sg[i].bda; n++; }
    if (n == max && n < g_nsg) VRED_ONCE("more than %d placed segments: raw global memory sees the first %d", max, max);
    int nv = 0;
    if (tmp) {
        uint64_t *mlo = tmp + 3 * max, *mhi = tmp + 4 * max, *mbda = tmp + 5 * max, *vlo = vbuf, *vhi = vbuf + vcap, *plo = vbuf + 2 * vcap;
        for (int j = 0; j < nvr && nv < max; j++)
            for (uint64_t cv = vlo[j], cp = plo[j]; cv < vhi[j] && nv < max;) {
                int si = sg_find((uintptr_t)cp);
                if (si < 0 || cp >= g_sg[si].hi || !g_sg[si].bda) {   // not placed here: on to the next placed segment inside the run
                    int nx = si + 1; while (nx < g_nsg && !g_sg[nx].bda) nx++;
                    if (nx >= g_nsg || g_sg[nx].lo >= cp + (vhi[j] - cv)) break;
                    uint64_t skip = g_sg[nx].lo - cp; cv += skip; cp += skip; continue;
                }
                uint64_t take = g_sg[si].hi - cp; if (take > vhi[j] - cv) take = vhi[j] - cv;
                mlo[nv] = cv; mhi[nv] = cv + take; mbda[nv] = g_sg[si].bda + (cp - g_sg[si].lo); nv++;
                cv += take; cp += take;
            }
    }
    pthread_rwlock_unlock(&g_rw);
    if (tmp) {
        uint64_t *mlo = tmp + 3 * max, *mhi = tmp + 4 * max, *mbda = tmp + 5 * max;
        if (nv > 1) {   // (runs come by pool, then address: sorted for the merge)
            for (int a = 1; a < nv; a++) { uint64_t l = mlo[a], h = mhi[a], b = mbda[a]; int c = a - 1; while (c >= 0 && mlo[c] > l) { mlo[c + 1] = mlo[c]; mhi[c + 1] = mhi[c]; mbda[c + 1] = mbda[c]; c--; } mlo[c + 1] = l; mhi[c + 1] = h; mbda[c + 1] = b; }
        }
        int ia = 0, ib = 0, k = 0;   // two sorted tables into one, strictly sorted and disjoint
        while (k < max && (ia < n || ib < nv)) {
            int ta = ib >= nv || (ia < n && dlo[ia] <= mlo[ib]);
            uint64_t cl = ta ? dlo[ia] : mlo[ib], ch = ta ? dhi[ia] : mhi[ib], cb = ta ? dbda[ia] : mbda[ib];
            if (ta) ia++; else ib++;
            if (ch <= cl) continue;
            if (k && cl < hi[k - 1]) { if (ch <= hi[k - 1]) continue; cb += hi[k - 1] - cl; cl = hi[k - 1]; }
            lo[k] = cl; hi[k] = ch; bda[k] = cb; k++;
        }
        if (nv) { static _Atomic int logged; if (!atomic_exchange(&logged, 1)) VLOG("raw global memory: %d placed runs of virtual pools in the table (%d segments)", nv, n); }
        if (k == max && ia + ib < n + nv) VRED_ONCE("raw global memory: more than %d segments and virtual pool runs: the table holds the first %d", max, max);
        n = k; free(tmp);
    }
    if (vcap && nvr == vcap) VRED_ONCE("raw global memory: more than %d virtual pool runs: the table holds the first %d", vcap, vcap);
    free(vbuf);
    return n;
}

// ---------- Pools ----------
// A pool becomes placed memory when the GPU is first given an address in it (mtl_pool_need: a buffer made on it, its buffer address, a texture's address, a linear texture,
// whose GPU content is copied back into the storage), not when the game makes it. Until then it stays anonymous guest memory, committed page by page as the CPU writes it:
// the replay reads textures from guest memory on the CPU (uploads into images of their own), and NVN hands the GPU no other address of a pool. Mario Kart World 1.8.0 makes
// 4,641 MiB of pools before its first frame, of which 765 MiB hold anything that is not zero: a 2.37 GiB texture heap that holds 349 MiB of textures and no buffer,
// 1,183 MiB of physical pools (GPU_NO_ACCESS) that only back virtual pools, 371 MiB of CPU_NO_ACCESS texture pools; placed at Initialize, all of it was committed
// (docs/reference/memory.md "Placed pools commit what the game only reserved"). DM_VK_PLACE_LAZY=0 places every pool at Initialize, as before.
// Large pools are placed by parts (vka_place.h): a pool of at least DM_VK_PLACE_PART_MB (1024; 0 = whole pools, as before) becomes placed memory granule by granule
// (DM_VK_PLACE_GRANULE_MB, 16, counted from the pool's start): the granules the GPU is given an address in, not the whole pool. Pokemon Pokopia makes a 3.4 GiB pool
// before its first frame and gives the GPU a buffer 38 MiB into it: placed whole, its 3.4 GiB of driver memory (committed when allocated) and the rest made the low-memory
// killer end the game before its first frame. NVN gives the GPU an address only by a buffer, a texture or the pool's own address (which places the rest of the pool),
// so a granule no buffer or texture lies in is one the GPU is never sent to. A range given to the GPU across a granule placed earlier and one placed now lies in two
// segments, and lookups over the whole range would fail there (vka_addr: index buffers, indirect arguments, storage buffers): the segments are joined into one at the
// replay's next submission (Joining parts, below)
typedef struct { uintptr_t mem; uint64_t size; seglist segs; int lazy, part; uint64_t id, pbytes; uint32_t nparts, nspan; uint64_t *gmap; } pool_ent;   // gmap: a pool placed by parts, one bit a granule placed (under g_pmu)   // lazy: 1 not (wholly) placed yet, 2 being placed (mtl_pool_need); part: placed by parts (pbytes placed so far, in nparts placements); id: unique (two pools may share a start)
static pool_ent *g_pool; static int g_npool, g_poolcap;
static pthread_mutex_t g_pmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_lzcv = PTHREAD_COND_INITIALIZER;   // g_lzcv: a placement by mtl_pool_need ended
static _Atomic int g_nlazy; static uint64_t g_lazy_bytes, g_pool_id;   // pools not (wholly) placed yet and their bytes not placed (g_lazy_bytes, g_pool_id under g_pmu)
static _Atomic uint64_t g_lzgen = 1;   // bumped when a pool not placed yet comes (mtl_pool_add): mtl_pool_need's per-thread record of ranges with nothing left to place holds while it stands
static int lazy_on(void) { static int v = -1; if (v < 0) { v = VKA_ENV("DM_VK_PLACE_LAZY", 1) != 0; if (!v) VLOG("DM_VK_PLACE_LAZY=0: every memory pool is placed when it is made"); } return v; }
// The default is 1024, or the profile's low_ram_place_part_mb on a low-RAM device (vka_lowram.h)
static uint64_t part_min(void) {
    static int64_t v = -1;
    if (v < 0) {
        int lr = vka_low_ram_place_part_mb();
        v = (int64_t)VKA_ENV("DM_VK_PLACE_PART_MB", lr ? lr : 1024) << 20; if (v < 0) v = 0;
        if (!v) VLOG("DM_VK_PLACE_PART_MB=0: every memory pool is placed whole");
        else if (lr && v == (int64_t)lr << 20) VLOGQ(mem, "memory pools of %d MiB or more are placed by parts (the profile's low_ram_place_part_mb on a low-RAM device)", lr);
    }
    return (uint64_t)v;
}
static uint64_t part_gran(void) {
    static int64_t v = -1;
    if (v < 0) { int64_t m = VKA_ENV("DM_VK_PLACE_GRANULE_MB", 16); if (m < 1) m = 1; v = m << 20; uintptr_t al = pg_align(); v = (v + (int64_t)al - 1) & ~(int64_t)(al - 1); }
    return (uint64_t)v;
}
static int can_place(uint64_t size) { return size && vka_ok() && placed_on() && (V.placed || V.fd_alias || VKA_MALI_ON); }
// Place [mem, mem+size) (page aligned out): its segments into *l (which may list some already: they take no second reference). Caller holds g_pl. *lg: the placed total
// crossed a 256 MiB step since the last line (*tot). *mine: the bytes this call placed
static int place_pool(uintptr_t mem, uint64_t size, seglist *l, int *lg, uint64_t *tot, uint64_t *mine_out, uint32_t head) {
    uintptr_t al = pg_align(), lo = mem & ~(al - 1), hi = (mem + size + al - 1) & ~(al - 1);
    if (lock_whole()) pthread_rwlock_wrlock(&g_rw);
    // The placement's own time and bytes: from here (not the wait for another placement), less the time cover waited for give-backs (pend_wait, which lets other
    // placements run: their bytes are theirs)
    uint64_t b0 = t_place_bytes, tw = mono_ns(); t_pend_ns = 0;
    int placed;
    if (head) { placed = place(lo, hi, NULL, head); if (placed) sl_add(l, lo); }
    else placed = cover(lo, hi, l);
    *tot = g_placed_bytes;
    uint64_t mine = t_place_bytes - b0, waitns = t_pend_ns;
    if (*tot >= g_placed_logged + (256ull << 20) || *tot + (256ull << 20) <= g_placed_logged) { g_placed_logged = *tot; *lg = 1; }
    if (lock_whole()) pthread_rwlock_unlock(&g_rw);
    if (mine) { atomic_fetch_add(&g_place_bytes, mine); atomic_fetch_add(&g_place_n, 1); }
    atomic_fetch_add(&g_place_ns, mono_ns() - tw - waitns);
    if (mine_out) *mine_out = mine;
    return placed;
}
static void placed_line(uint64_t tot) {
    pthread_mutex_lock(&g_pmu); int n = g_npool, nl = atomic_load(&g_nlazy), np = 0; uint64_t lb = g_lazy_bytes;
    for (int i = 0; i < g_npool; i++) if (g_pool[i].lazy && g_pool[i].pbytes) np++;
    pthread_mutex_unlock(&g_pmu);
    VLOGQ(mem, "%.2f GiB of memory pools is placed Vulkan memory (%d pools whole, %d by parts; %d pools, %.2f GiB not placed: no GPU address taken in them yet)", tot / 1073741824.0, n - nl, np, nl, lb / 1073741824.0);
}
static void maps_start(void);
static void rss_start(void);
// 350: raw global memory (a shader that follows a 64-bit pointer it read from memory, vka_draw.c gmem_map) reaches every placed segment through the table, and only those:
// a pointer the game keeps in its own data, into a pool no NVN command named, reads the sink (zeros) while lazy placement (DM_VK_PLACE_LAZY) has not placed that pool.
// GPU-driven renderers (the RE Engine: Resident Evil 4's meshes, instances and lights) keep such pointers. nxnative fixed the case on Metal by tracing the pointers'
// sources into reflection (f15d65850, "discover raw pointer pools at binding time"); here, once a draw or dispatch binds raw global memory, every pool not placed yet is
// placed whole (pools placed by parts keep their parts: they are the gigabyte reservations lazy placement exists for), and pools made after it are placed when made.
// DM_VK_GMEM_PLACE_ALL=0 (restart): as before
static _Atomic int g_gm_eager;
static int gm_eager(void) { return atomic_load_explicit(&g_gm_eager, memory_order_relaxed); }
void vka_mem_gmem_used(void) {
    if (atomic_load_explicit(&g_gm_eager, memory_order_relaxed) || !lazy_on() || !VKA_ENV("DM_VK_GMEM_PLACE_ALL", 1) || atomic_exchange(&g_gm_eager, 1)) return;
    uintptr_t *m = NULL; uint64_t *sz = NULL; int n = 0;
    pthread_mutex_lock(&g_pmu);
    if (g_npool) { m = malloc((size_t)g_npool * sizeof *m); sz = malloc((size_t)g_npool * sizeof *sz); }
    for (int i = 0; m && sz && i < g_npool; i++) if (g_pool[i].lazy == 1 && !g_pool[i].part) { m[n] = g_pool[i].mem; sz[n] = g_pool[i].size; n++; }
    pthread_mutex_unlock(&g_pmu);
    uint64_t tot = 0, t0 = mono_ns();
    for (int i = 0; i < n; i++) { mtl_pool_need((const void *)m[i], sz[i], "raw global memory: a pool a shader's pointer may reach"); tot += sz[i]; }
    free(m); free(sz);
    VLOG("raw global memory in use: %d memory pools not placed yet placed now (%.1f MiB, %.1f ms), and pools made from now on placed when made: pointers the game keeps into them read them, not the sink (DM_VK_GMEM_PLACE_ALL=0: as before)",
         n, tot / 1048576.0, (mono_ns() - t0) / 1e6);
}
void mtl_pool_add(const void *mem, uint64_t size) {
    vka_init(); swap_hooks(); maps_start(); rss_start();
    int placed = 0, lg = 0, lazy = 0, part = 0; uint64_t t0 = mono_ns(), tot = 0; seglist l = {0};
    sl_work work = {0};
    if (can_place(size) && lazy_on()) { lazy = 1; part = vkp_by_parts(size, part_min(), part_gran());
        if (VKA_MALI_ON) part = 0;   // (Cherry Mali flavor: a pool is one shadow buffer, placed whole at its first use; parts would need joining, which copies cannot do)
        if (!part && gm_eager()) lazy = 0; }   // 350: raw global memory in use: placed now (vka_mem_gmem_used)
    if (!lazy && can_place(size)) {
        pthread_mutex_lock(&g_pmu); sl_begin(&work, &l); pthread_mutex_unlock(&g_pmu);
        pthread_mutex_lock(&g_pl); placed = place_pool((uintptr_t)mem, size, &l, &lg, &tot, NULL, 0); pthread_mutex_unlock(&g_pl);
    }
    else placed = vka_addr((uintptr_t)mem, size, NULL, NULL, NULL);   // the selftest's mapped allocation
    pthread_mutex_lock(&g_pmu);
    if (work.list) sl_end(&work);
    if (g_npool == g_poolcap) { g_poolcap = g_poolcap ? g_poolcap * 2 : 64; g_pool = realloc(g_pool, (size_t)g_poolcap * sizeof *g_pool); }
    g_pool[g_npool++] = (pool_ent){(uintptr_t)mem, size, l, lazy, part, ++g_pool_id, 0, 0, 0, part ? calloc((size_t)(size / part_gran() / 64 + 1), 8) : NULL};
    if (lazy) { atomic_fetch_add(&g_nlazy, 1); g_lazy_bytes += size; atomic_fetch_add(&g_lzgen, 1); }
    static int nlog; int first = nlog++ < 8;
    pthread_mutex_unlock(&g_pmu);
    if (lazy) {
        static _Atomic int once, oncep;
        if (!atomic_exchange(&once, 1)) VLOGQ(mem, "memory pool %p+%#llx: placed when the GPU is first given an address in it (DM_VK_PLACE_LAZY)", mem, (unsigned long long)size);
        if (part && !atomic_exchange(&oncep, 1)) VLOGQ(mem, "memory pool %p+%#llx: placed by parts of %llu MiB, those the GPU is given an address in (pools of %llu MiB and more; DM_VK_PLACE_PART_MB, DM_VK_PLACE_GRANULE_MB)",
                                                      mem, (unsigned long long)size, (unsigned long long)(part_gran() >> 20), (unsigned long long)(part_min() >> 20));
        return;
    }
    VkDeviceAddress bda = 0; vka_addr((uintptr_t)mem, 1, NULL, NULL, &bda);
    if (!placed) { static _Atomic int nred; if (size && atomic_fetch_add(&nred, 1) < 8) VRED("memory pool %p+%#llx is not in placed memory: the GPU does not see it", mem, (unsigned long long)size); }
    else if (first) VLOGQ(mem, "memory pool %p+%#llx placed at device address %#llx (%.1f ms)", mem, (unsigned long long)size, (unsigned long long)bda, (mono_ns() - t0) / 1e6);
    if (lg) placed_line(tot);
}
// The GPU is given [addr, addr+len) (why: by what): every pool not placed yet that overlaps it is placed now, whole (its other addresses follow from this one), or, for a
// pool placed by parts, the granules [addr, addr+len) touches. Returns once they are placed, also when another thread is placing one of them
// Ranges a thread asked for with nothing left to place (no pool not placed yet overlaps them, or the parts they touch are placed), while g_lzgen stands (direct-mapped by
// 64 KiB block): the asks that keep missing one placed segment (a buffer past its pool's end, one across two segments, a buffer of a sparse virtual pool) skip the scan of every pool
enum { NNEG = 64, NDONE = 8 };
// [a, e) of pool p (placed by parts) lies in granules all placed already: nothing to place, and no wait for a placement of another part (caller holds g_pmu)
static int parts_placed(const pool_ent *p, uintptr_t a, uintptr_t e) {
    if (!p->gmap) return 0;
    uint64_t g = part_gran(), s = a > p->mem ? a - p->mem : 0, t = (e < p->mem + p->size ? e : p->mem + p->size) - p->mem;
    if (t <= s) return 1;
    for (uint64_t k = s / g; k <= (t - 1) / g; k++) if (!(p->gmap[k >> 6] >> (k & 63) & 1)) return 0;
    return 1;
}
static void parts_mark(pool_ent *p, uintptr_t lo, uintptr_t hi) {   // caller holds g_pmu
    if (!p->gmap || hi <= lo) return;
    uint64_t g = part_gran();
    for (uint64_t k = (lo - p->mem) / g; k <= (hi - 1 - p->mem) / g; k++) p->gmap[k >> 6] |= 1ull << (k & 63);
}
// Joining parts. A range the GPU is given across a part placed earlier and one placed now lies in two segments (two VkDeviceMemory, two VkBuffers, device addresses
// that do not follow on), and lookups that need it in one piece fail: an index buffer or indirect arguments skip the draw, a storage buffer is cut at the first
// segment's end. Pokemon Pokopia's 3.4 GiB pool met it about once a run, and four draws a frame skipped for an index buffer in it 168 s in were a Pokemon with missing
// textures (v0.2.6). So the ask that makes such a range (mtl_pool_need) queues its segments to be joined: one new allocation over all of them, mapped placed over their
// range with their bytes, and the old ones freed. The join cannot be made where the ask is: the GPU may still read or write the old memory (a write after the copy
// would be lost, a CPU write after the swap unseen by work recorded before it), and the replay thread may be recording commands that name the old buffers. So it is
// made on the replay thread at the start of a submission (vka_mem_join_due from vka_rp_sub_begin), where nothing recorded is held back (every part, submission and
// upload batch was handed to the queue: commits are synchronous, the upload batch is flushed first) and the queue is waited idle. The game reaches the new range
// only by the buffer it just made, and its commands that name it come in a later submission, which begins with the join. Every cache of segment handles or device
// addresses (the lookup caches, raw global memory's table, the descriptor memo) is keyed by the table's generation, which the join bumps.
// Not taken: VK_EXT_map_memory_placed maps one allocation at one address, so a segment cannot grow in place; a sparse buffer over the whole pool (one VkBuffer, its
// parts bound granule by granule) needs sparseResidencyBuffer and queue binds ordered with the replay, which the drivers in use do not all have; copying the range into
// scratch for each draw would need render passes broken for the copy and still leave storage buffers written across the parts.
// Cost: a wait for the queue once per submission that has joins to make (they are rare: the parts are 16 MiB granules and most buffers are small), and for a moment the
// joined bytes twice (the new allocation before the old ones are freed): at most DM_VK_PLACE_JOIN_MB (256) a join; a larger run stays in parts ([RED], as before;
// 0 = no joins). Only segments the pool alone holds are joined (a segment shared with another pool keeps its own memory). Pools placed whole after parts are not
// joined either (a whole-pool ask: every range across the parts' ends; their bytes would be the whole pool twice)
enum { NJOIN = 32 };
static struct { uint64_t id; uintptr_t a, e; const char *why; } g_join[NJOIN];   // the asks across parts, by pool (under g_pmu)
static int g_njoin; static _Atomic int g_join_n;   // (g_join_n: the count, read without the lock by vka_mem_join_due)
static uint64_t join_cap(void) { static int64_t v = -1; if (v < 0) { v = (int64_t)VKA_ENV("DM_VK_PLACE_JOIN_MB", 256) << 20; if (v < 0) v = 0; if (!v) VLOG("DM_VK_PLACE_JOIN_MB=0: parts of a pool that a range given to the GPU lies across are not joined"); } return (uint64_t)v; }
static int join_queue(uint64_t id, uintptr_t a, uintptr_t e, const char *why) {   // caller holds g_pmu; 0 = not queued
    for (int j = 0; j < g_njoin; j++) if (g_join[j].id == id && g_join[j].a == a && g_join[j].e == e) return 1;   // (queued already)
    if (!join_cap() || g_njoin == NJOIN) return 0;
    g_join[g_njoin++] = (typeof(g_join[0])){id, a, e, why}; atomic_store(&g_join_n, g_njoin);
    return 1;
}
typedef struct { uint64_t gen; uintptr_t a, e; } negent;
static __thread negent t_neg[NNEG];
// [a, e) lies in parts of pool *p that were all placed by earlier asks (a buffer made over two parts that two other buffers placed): no placement, but it may lie across
// two of them as well. Called without the locks
static void join_placed(const pool_ent *p, uintptr_t a, uintptr_t e, const char *why) {
    uintptr_t sa = a > p->mem ? a : p->mem, se = e < p->mem + p->size ? e : p->mem + p->size;
    if (se <= sa || vka_addr(sa, se - sa, NULL, NULL, NULL)) return;
    pthread_mutex_lock(&g_pmu); int q = join_queue(p->id, sa, se, why); pthread_mutex_unlock(&g_pmu);
    static _Atomic int n; int k = atomic_fetch_add(&n, 1);
    if (q && (k < 4 || !(k & 63))) VLOGQ(mem, "memory pool %#lx+%#llx (placed by parts): the GPU is given %#lx+%#lx (%s) across parts placed earlier: they are joined into one at the replay's next submission",
                                        (unsigned long)p->mem, (unsigned long long)p->size, (unsigned long)a, (unsigned long)(e - a), why);
    else if (!q && k < 8) VRED("memory pool %#lx+%#llx (placed by parts): the GPU is given %#lx+%#lx (%s) across parts placed earlier, which are not joined (%s): lookups over the whole range fail (draws that need it in one piece are skipped)",
                               (unsigned long)p->mem, (unsigned long long)p->size, (unsigned long)a, (unsigned long)(e - a), why, join_cap() ? "more than 32 joins waiting" : "DM_VK_PLACE_JOIN_MB=0");
}
// A queued join already spans two private parts. A new buffer starts in the second and needs
// the untouched tail to the end of the pool. Place that tail in its final allocation now, without
// changing either live part until replay reaches queue idle. No speculative granules. Caller holds
// g_pl and owns the pool's placement (lazy 2), so the earlier request cannot be consumed here.
static uint32_t join_head(const pool_ent *p, const seglist *l, uintptr_t a, uintptr_t e, uintptr_t end) {
    // Reserve the prefix early only on Strong. If replay cancels the join, it stays reserved until release.
    if (!V.fd_alias || !vklr_strong(VKA_ENV("DM_VK_RAM_SAVER", 0)) || !p->part || l->n != 2 ||
        !p->pbytes || p->pbytes > UINT32_MAX ||
        end != p->mem + p->size || p->size <= 2 * p->pbytes || p->size > join_cap() ||
        (V.max_alloc && p->size > V.max_alloc) || ((p->mem | end) & (pg_align() - 1))) return 0;
    int k = sg_find(a);
    if (k < 1) return 0;
    const seg_t *x = &g_sg[k - 1], *y = &g_sg[k];
    if (x->lo != p->mem || x->hi != y->lo || y->hi != p->mem + p->pbytes || a >= y->hi || e <= y->hi ||
        !x->fd_alias || !y->fd_alias || x->head || y->head || x->refs != 1 || y->refs != 1 ||
        !sl_has(l, x->lo) || !sl_has(l, y->lo) || (k + 1 < g_nsg && g_sg[k + 1].lo < end)) return 0;
    pthread_mutex_lock(&g_pendmu); int busy = pend_overlaps(y->hi, end); pthread_mutex_unlock(&g_pendmu);
    if (busy) return 0;
    pthread_mutex_lock(&g_pmu);
    int queued = g_njoin == 1 && g_join[0].id == p->id && g_join[0].a >= x->lo &&
                 g_join[0].a < x->hi && g_join[0].e > y->lo && g_join[0].e <= y->hi;
    pthread_mutex_unlock(&g_pmu);
    return queued ? (uint32_t)p->pbytes : 0;
}
void mtl_pool_need(const void *addr, uint64_t len, const char *why) {
    if (!atomic_load_explicit(&g_nlazy, memory_order_relaxed)) return;
    uintptr_t a = (uintptr_t)addr, e = a + (len ? len : 1);
    if (e < a) e = UINTPTR_MAX;
    if (vka_addr(a, e - a, NULL, NULL, NULL)) return;   // placed already (the common case: one lookup, cached per thread)
    negent *ng = &t_neg[(a >> 16) & (NNEG - 1)];
    uint64_t gen = atomic_load_explicit(&g_lzgen, memory_order_acquire);
    if (ng->gen == gen && a >= ng->a && e <= ng->e) return;
    uint64_t done[NDONE]; int ndone = 0;   // pools placed by parts this call has placed its part of (each is still not wholly placed: the scan skips it)
    for (;;) {
        pthread_mutex_lock(&g_pmu);
        int k = -1, busy = 0; pool_ent cp = {0};   // cp: a pool whose parts [a, e) lies in are all placed (one segment, or a join to queue)
        for (int i = 0; i < g_npool; i++) if (g_pool[i].lazy && g_pool[i].mem < e && a < g_pool[i].mem + (g_pool[i].size ? g_pool[i].size : 1)) {
            int skip = 0; for (int j = 0; j < ndone; j++) if (done[j] == g_pool[i].id) skip = 1;
            if (skip) continue;
            if (parts_placed(&g_pool[i], a, e)) { if (!cp.id && g_pool[i].lazy == 1) cp = g_pool[i]; continue; }
            if (g_pool[i].lazy == 2) busy = 1; else { k = i; break; }
        }
        if (k < 0 && busy) { pthread_cond_wait(&g_lzcv, &g_pmu); pthread_mutex_unlock(&g_pmu); continue; }
        if (k < 0) { *ng = (negent){gen, a, e}; pthread_mutex_unlock(&g_pmu); if (cp.id) join_placed(&cp, a, e, why); return; }   // (gen read before the scan: a pool added since bumped it)
        if (ndone == NDONE) { pthread_mutex_unlock(&g_pmu); static _Atomic int nr; if (!atomic_fetch_add(&nr, 1)) VRED("the GPU is given %#lx+%#lx across more than %d memory pools placed by parts: the rest is not placed", (unsigned long)a, (unsigned long)(e - a), NDONE); return; }
        pool_ent pe = g_pool[k]; g_pool[k].lazy = 2;
        sl_work work;
        seglist l = pe.segs;
        g_pool[k].segs = (seglist){0};
        sl_begin(&work, &l);
        pthread_mutex_unlock(&g_pmu);
        uint64_t plo = pe.mem, phi = pe.mem + pe.size;
        int whole = !(pe.part && vkp_part(pe.mem, pe.size, a, e, part_gran(), &plo, &phi));
        int lg = 0, span = 0, joinq = 0; uint64_t tot = 0, t0 = mono_ns(), mine = 0;   // (l: the parts it holds already)
        uintptr_t sa = a > pe.mem ? a : pe.mem, se = e < pe.mem + pe.size ? e : pe.mem + pe.size;   // the ask in the pool
        if (whole && pe.part) VLOGQ(mem, "memory pool %#lx+%#llx (placed by parts): placing the rest of it whole (%.0f MiB) for %#lx+%#lx (%s)", (unsigned long)pe.mem, (unsigned long long)pe.size,
                                   (pe.size - pe.pbytes) / 1048576.0, (unsigned long)a, (unsigned long)(e - a), why);   // (before: it takes seconds for a pool of GiB)
        pthread_mutex_lock(&g_pl);
        uint32_t head = !whole && atomic_load(&g_join_n) ? join_head(&pe, &l, sa, se, phi) : 0;
        uintptr_t start = head ? pe.mem + head : plo;
        int placed = place_pool(start, phi - start, &l, &lg, &tot, &mine, head);
        if (placed && !whole) span = !vka_addr(sa, se - sa, NULL, NULL, NULL);
        pthread_mutex_unlock(&g_pl);
        pthread_mutex_lock(&g_pmu);   // (mtl_pool_del waits while the pool is being placed: it is still in the table)
        sl_end(&work);
        uint32_t nparts = 0, nspan = 0;
        for (int i = 0; i < g_npool; i++) if (g_pool[i].id == pe.id) {
            pool_ent *p = &g_pool[i]; p->segs = l;
            if (whole && (placed || !pe.part)) { g_lazy_bytes -= pe.size - (pe.pbytes < pe.size ? pe.pbytes : pe.size); p->lazy = 0; atomic_fetch_sub(&g_nlazy, 1); }
            else {   // a part, or a whole placement of a pool placed by parts that failed: it stays not wholly placed, what was placed counted
                uint64_t m = mine < pe.size - p->pbytes ? mine : pe.size - p->pbytes; p->pbytes += m; g_lazy_bytes -= m; p->lazy = 1;
                if (placed && !whole) parts_mark(p, plo, phi);
            }
            if (mine) p->nparts++;
            if (span) { p->nspan++; joinq = join_queue(pe.id, sa, se, why); }
            nparts = p->nparts; nspan = span ? p->nspan : 0;
            break;
        }
        if ((!whole || pe.part) && ndone < NDONE) done[ndone++] = pe.id;
        pthread_cond_broadcast(&g_lzcv);
        static int nlog; int first = nlog++ < 8 || (whole && (pe.pbytes || pe.part));   // (a pool placed by parts placed whole: always said, with the ask that did it)
        pthread_mutex_unlock(&g_pmu);
        if (!placed) { static _Atomic int nred; if (atomic_fetch_add(&nred, 1) < 8) VRED("memory pool %#lx+%#llx is not in placed memory: the GPU does not see it", (unsigned long)pe.mem, (unsigned long long)pe.size); }
        else if (whole && pe.pbytes) VLOGQ(mem, "memory pool %#lx+%#llx placed whole after %u parts (%.0f MiB) when the GPU was given %#lx+%#lx (%s; %.1f ms): ranges across the parts' ends lie in two segments",
                                         (unsigned long)pe.mem, (unsigned long long)pe.size, nparts, pe.pbytes / 1048576.0, (unsigned long)a, (unsigned long)(e - a), why, (mono_ns() - t0) / 1e6);
        else if (whole && first) VLOGQ(mem, "memory pool %#lx+%#llx placed when the GPU was given %#lx+%#lx (%s; %.1f ms)", (unsigned long)pe.mem, (unsigned long long)pe.size, (unsigned long)a, (unsigned long)(e - a), why, (mono_ns() - t0) / 1e6);
        else if (!whole && mine && (nparts <= 8 || !(nparts & 63)))
            VLOGQ(mem, "memory pool %#lx+%#llx: part %u, %#llx+%#llx (%.0f MiB), placed when the GPU was given %#lx+%#lx (%s; %.1f ms; %.0f MiB of the pool placed)", (unsigned long)pe.mem, (unsigned long long)pe.size, nparts,
                 (unsigned long long)plo, (unsigned long long)(phi - plo), mine / 1048576.0, (unsigned long)a, (unsigned long)(e - a), why, (mono_ns() - t0) / 1e6, (pe.pbytes + mine) / 1048576.0);
        if (span && joinq && (nspan <= 4 || !(nspan & 63))) VLOGQ(mem, "memory pool %#lx+%#llx (placed by parts): the GPU is given %#lx+%#lx (%s) across two of its parts: they are joined into one at the replay's next submission (%u so far)",
                                                               (unsigned long)pe.mem, (unsigned long long)pe.size, (unsigned long)a, (unsigned long)(e - a), why, nspan);
        else if (span && !joinq) { static _Atomic int nr; if (atomic_fetch_add(&nr, 1) < 8) VRED("memory pool %#lx+%#llx (placed by parts): the GPU is given %#lx+%#lx (%s) across two of its parts, which are not joined (%s): lookups over the whole range fail (draws that need it in one piece are skipped)",
                                     (unsigned long)pe.mem, (unsigned long long)pe.size, (unsigned long)a, (unsigned long)(e - a), why, join_cap() ? "more than 32 joins waiting" : "DM_VK_PLACE_JOIN_MB=0"); }
        if (lg) placed_line(tot);
    }
}
static void lazy_release_note(uintptr_t lo, uintptr_t hi) {
    pthread_mutex_lock(&g_pmu);   // pools not placed yet (DM_VK_PLACE_LAZY) over the range: their storage leaves the guest too
    for (int i = 0; i < g_npool; i++) if (g_pool[i].lazy && g_pool[i].mem < hi && lo < g_pool[i].mem + g_pool[i].size) {
        static _Atomic int nred; if (atomic_fetch_add(&nred, 1) < 8) VRED("guest memory %#lx+%#lx is given back under live pool memory %#lx+%#llx (not placed): its textures read zeros there", (unsigned long)lo, (unsigned long)(hi - lo), (unsigned long)g_pool[i].mem, (unsigned long long)g_pool[i].size);
    }
    pthread_mutex_unlock(&g_pmu);
}
void mtl_pool_del(const void *mem) {
    pool_ent e = {0}; sl_work work = {0};
    pthread_mutex_lock(&g_pmu);
    for (int i = 0; i < g_npool; i++) if (g_pool[i].mem == (uintptr_t)mem) {
        if (g_pool[i].lazy == 2) { pthread_cond_wait(&g_lzcv, &g_pmu); i = -1; continue; }   // being placed (mtl_pool_need): its segments are given back below once it is
        e = g_pool[i]; g_pool[i] = g_pool[--g_npool];
        if (e.segs.n) sl_begin(&work, &e.segs);
        if (e.lazy == 1) { atomic_fetch_sub(&g_nlazy, 1); g_lazy_bytes -= e.size - (e.pbytes < e.size ? e.pbytes : e.size); }   // (a pool placed by parts: its parts are in segs)
        break;
    }
    pthread_mutex_unlock(&g_pmu);
    free(e.gmap);
    if (!work.list) { free(e.segs.lo); fb_gone((uintptr_t)mem, (uintptr_t)mem + e.size, 1); return; }
    segvec v = {0}; uint64_t t0 = mono_ns();
    pthread_mutex_lock(&g_pl);
    pthread_mutex_lock(&g_pmu); sl_end(&work); pthread_mutex_unlock(&g_pmu);
    pthread_rwlock_wrlock(&g_rw); uncover(&e.segs, &v); pthread_rwlock_unlock(&g_rw); pthread_mutex_unlock(&g_pl);
    if (v.n && give_async()) give_all(&v, t0); else unplace_all(&v);
    atomic_fetch_add(&g_give_ns, mono_ns() - t0);
    fb_gone((uintptr_t)mem, (uintptr_t)mem + e.size, 1);
}
// Joining parts (see above). Segments k0..k1 (end to end) into one: a new allocation of the guest type mapped placed over their range with
// their bytes. Caller holds g_pl, on the replay thread at a submission's start with the queue idle (vka_mem_join_due). 1 = joined, 0 = not (the parts as they were)
static void join_finish(seg_t *sp, seg_t *old, int cnt);
static int join(int k0, int k1) {
    uintptr_t lo = g_sg[k0].lo, hi = g_sg[k1].hi; size_t n = hi - lo; int cnt = k1 - k0 + 1;
    seg_t s = {lo, hi, .refs = 1}; VkMemoryRequirements mr; VkResult r; void *p = NULL;
    if (VKA_MALI_ON) return 0;   // (Cherry Mali flavor: shadow buffers are not joined: the parts stay; a range across two is not one buffer)
    if (!(s.buf = seg_buffer(n))) return 0;
    vk.vkGetBufferMemoryRequirements(V.dev, s.buf, &mr);
    VkMemoryAllocateFlagsInfo af = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    uint32_t ty = seg_type(lo, hi, mr.memoryTypeBits); s.sparse_ok = seg_sparse_ok(ty);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = V.bda ? &af : NULL, .allocationSize = mr.size, .memoryTypeIndex = ty};
    if (ty == UINT32_MAX || !(mr.memoryTypeBits >> ty & 1) || (mr.size > n && !V.placed_range) || (r = vk.vkAllocateMemory(V.dev, &ai, NULL, &s.mem))) {
        VRED("joining pool memory %#lx+%#zx: no allocation for it (%.2f GiB placed): its %d parts stay apart", (unsigned long)lo, n, g_placed_bytes / 1073741824.0, cnt);
        vk.vkDestroyBuffer(V.dev, s.buf, NULL); return 0;
    }
    vk.vkBindBufferMemory(V.dev, s.buf, s.mem, 0);
    if (vk.vkMapMemory(V.dev, s.mem, 0, VK_WHOLE_SIZE, 0, &p) || !p) { VRED("joining pool memory %#lx+%#zx: vkMapMemory failed", (unsigned long)lo, n); vk.vkDestroyBuffer(V.dev, s.buf, NULL); vk.vkFreeMemory(V.dev, s.mem, NULL); return 0; }
    seg_t *old = malloc((size_t)cnt * sizeof *old); if (!old) { vk.vkUnmapMemory(V.dev, s.mem); vk.vkDestroyBuffer(V.dev, s.buf, NULL); vk.vkFreeMemory(V.dev, s.mem, NULL); return 0; }
    memcpy(old, &g_sg[k0], (size_t)cnt * sizeof *old);
    prot_warm(lo, hi);
    nvn_dirty_hold((const void *)lo, n);   // (as place: no protection of the tracker's in the range until the swap ends)
    prun pr[MAXRUN]; int npr = prot_runs(lo, hi, pr, MAXRUN);
    if (!prot_known(pr, &npr, lo, hi)) {   // every page is placed memory, so every run is mapped: runs not known are not copied blind (a page with no access would fault here)
        nvn_dirty_unhold(); free(old); vk.vkUnmapMemory(V.dev, s.mem); vk.vkDestroyBuffer(V.dev, s.buf, NULL); vk.vkFreeMemory(V.dev, s.mem, NULL);
        VRED("joining pool memory %#lx+%#zx: its protections could not be read: its %d parts stay apart", (unsigned long)lo, n, cnt); return 0;
    }
    // Out of the table first: a lookup meanwhile misses (and a CPU access waits in the swap's fault hook) rather than taking a buffer about to be freed
    pthread_rwlock_wrlock(&g_rw);
    atomic_fetch_add(&g_sg_gen, 1);
    memmove(&g_sg[k0], &g_sg[k1 + 1], (size_t)(g_nsg - k1 - 1) * sizeof *g_sg); g_nsg -= cnt;
    pthread_rwlock_unlock(&g_rw);
    swap_begin(lo, hi);
    prot_readonly(pr, npr);   // writers wait in the fault hook from here
    for (int i = 0; i < npr; i++) if (!(pr[i].prot & PROT_READ)) sw_mprotect(pr[i].lo, pr[i].hi - pr[i].lo, PROT_READ);   // (a page with no access: its bytes are the GPU's too)
    memcpy(p, (const void *)lo, n);
    vk.vkUnmapMemory(V.dev, s.mem); unmap_note(p);
    // The old memory freed before the new is mapped over its range: the Adreno driver's vkFreeMemory takes the placed range down even after an unmap with
    // VK_MEMORY_UNMAP_RESERVE_BIT_EXT (unplace), so freed later it would take the new map down. The queue is idle: nothing on the GPU uses it
    atomic_fetch_add(&vka_seg_gen, 1);   // (views over the old buffers are made again, vka_tbuf.c)
    for (int i = 0; i < cnt; i++) { vks_mem_gone(old[i].uid); unmap_placed(old[i].mem); vk.vkDestroyBuffer(V.dev, old[i].buf, NULL); vk.vkFreeMemory(V.dev, old[i].mem, NULL); }
    sw_hole_check(lo, n, 1, "joining pool memory");
    int ok = 0;
    for (int t = 0; t < 2 && !ok; t++) {
        VkMemoryMapPlacedInfoEXT pi = {VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)lo};
        VkMemoryMapInfoKHR mi = {VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .pNext = &pi, .flags = VK_MEMORY_MAP_PLACED_BIT_EXT, .memory = s.mem, .offset = 0, .size = V.placed_range ? n : VK_WHOLE_SIZE};
        void *q = NULL;
        if (!(r = vk.vkMapMemory2KHR(V.dev, &mi, &q)) && q == (void *)lo) ok = 1;
        else if (!r) unmap_placed(s.mem);
    }
    // The parts are freed and the bytes are only in the new memory: without its map the CPU would lose them (as compact)
    if (!ok) die("joining pool memory %#lx+%#zx: the placed map failed (%d) after its parts were freed", (unsigned long)lo, n, r);
    prefault(lo, hi);   // before any protection splits it (see prefault)
    prot_apply(pr, npr);
    swap_end_ok(0);   // (the read-only pass over pages with no access is not in a snapshot: marked)
    swap_end();
    nvn_dirty_unhold();
    prefault_line();
    join_finish(&s, old, cnt);
    return 1;
}
// The table and the pools' lists after a join: the new segment in, every pool that referenced a part referencing it instead (caller holds g_pl; frees old)
static void join_finish(seg_t *sp, seg_t *old, int cnt) {
    seg_t s = *sp; uintptr_t lo = s.lo;
    if (V.bda) { VkBufferDeviceAddressInfo bai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = s.buf}; s.bda = vk.vkGetBufferDeviceAddress(V.dev, &bai); }
    pthread_mutex_lock(&g_pmu);
    int nrefs = 0;
    sl_work *wip = g_sl_work;
    for (int p = 0; p < g_npool || wip; p++) {
        seglist *sl;
        if (p < g_npool) sl = &g_pool[p].segs;
        else { sl = wip->list; wip = wip->next; }
        int hit = 0, w = 0;
        for (int j = 0; j < sl->n; j++) {
            int gone = 0;
            for (int i = 0; i < cnt; i++) if (sl->lo[j] == old[i].lo) { gone = 1; hit = 1; break; }
            if (!gone) sl->lo[w++] = sl->lo[j];
        }
        sl->n = w;
        if (hit) { sl_add(sl, lo); nrefs++; }
    }
    pthread_mutex_unlock(&g_pmu);
    s.refs = nrefs > 0 ? nrefs : 1;
    pthread_rwlock_wrlock(&g_rw);
    for (int i = 0; i < cnt; i++) g_placed_bytes -= old[i].head;   // prefix no longer allocated twice
    sg_insert(&s);
    pthread_rwlock_unlock(&g_rw);
    free(old);
}
// Joining parts on a driver without placed maps (the exported alias, vka_fd_alias.h: the host maps the memory's fd at the guest address itself): one new exported
// allocation over the range, the bytes copied into its driver map, its fd mapped over the range (MAP_FIXED replaces the parts' own maps), then the parts freed (their
// driver maps live elsewhere, so freeing them takes nothing in the guest range down). The swap as in join. Before this, a range the GPU is given across two parts of a
// pool placed by parts stayed apart on such a driver: Kirby and the Forgotten Land on the Adreno 740's system driver skipped the draws of textures in its 1.4 GiB pool
// that lie across a 16 MiB part's end (missing background textures; `which are not joined (a part is an exported alias)`, 2026-11-13)
static int join_alias(int k0, int k1) {
    uintptr_t lo = g_sg[k0].lo, hi = g_sg[k1].hi; size_t n = hi - lo; int cnt = k1 - k0 + 1;
    const seg_t *tail = &g_sg[k1];
    int reuse = tail->head && tail->lo - lo == tail->head;
    size_t copy = reuse ? tail->head : n;
    vka_fd_memory ex; VkResult r = VK_SUCCESS;
    if (reuse) ex = (vka_fd_memory){.mem = tail->mem, .buf = tail->buf, .mapped = tail->join_map, .fd = tail->join_fd};
    else r = fd_make(lo, hi, n, &ex);
    if (r) { VRED("joining pool memory %#lx+%#zx (exported alias): no allocation for it (%d; %.2f GiB placed): its %d parts stay apart", (unsigned long)lo, n, r, g_placed_bytes / 1073741824.0, cnt); return 0; }
    seg_t s = {lo, hi, .mem = ex.mem, .buf = ex.buf, .refs = 1, .fd_alias = 1, .sparse_ok = reuse ? tail->sparse_ok : fd_sparse_ok(&ex)};
    seg_t *old = malloc((size_t)cnt * sizeof *old); if (!old) { if (!reuse) vka_fd_destroy(&vk, V.dev, &ex); return 0; }
    memcpy(old, &g_sg[k0], (size_t)cnt * sizeof *old);
    prot_warm(lo, hi);
    nvn_dirty_hold((const void *)lo, n);
    prun pr[MAXRUN]; int npr = prot_runs(lo, hi, pr, MAXRUN);
    if (!prot_known(pr, &npr, lo, hi)) {
        nvn_dirty_unhold(); free(old); if (!reuse) vka_fd_destroy(&vk, V.dev, &ex);
        VRED("joining pool memory %#lx+%#zx (exported alias): its protections could not be read: its %d parts stay apart", (unsigned long)lo, n, cnt); return 0;
    }
    pthread_rwlock_wrlock(&g_rw);
    atomic_fetch_add(&g_sg_gen, 1);
    memmove(&g_sg[k0], &g_sg[k1 + 1], (size_t)(g_nsg - k1 - 1) * sizeof *g_sg); g_nsg -= cnt;
    pthread_rwlock_unlock(&g_rw);
    swap_begin(lo, hi);
    prot_readonly(pr, npr);   // writers wait in the fault hook from here
    for (int i = 0; i < npr; i++) if (!(pr[i].prot & PROT_READ)) sw_mprotect(pr[i].lo, pr[i].hi - pr[i].lo, PROT_READ);
    // The live tail already aliases ex at its final offset, including writes since placement.
    memcpy(ex.mapped, (const void *)lo, copy);
    void *q = (void *)syscall(__NR_mmap, lo, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ex.fd, 0);
    // A failed MAP_FIXED may have taken the parts' maps down already, and the bytes are in the new memory only: as join, the host stops rather than lose them
    if (q != (void *)lo) die("joining pool memory %#lx+%#zx (exported alias): the map of the new memory over the range failed (errno %d)", (unsigned long)lo, n, errno);
    close(ex.fd);
    for (int i = 0; i < cnt - reuse; i++) seg_free(&old[i], 1, 0);   // (the queue is idle: vka_mem_join_due)
    prefault(lo, hi);
    prot_apply(pr, npr);
    swap_end_ok(0);
    swap_end();
    nvn_dirty_unhold();
    prefault_line();
    join_finish(&s, old, cnt);
    if (reuse) VLOGQ(mem, "pool join: reused %.1f MiB tail, copied %.1f MiB prefix", (n - copy) / 1048576.0, copy / 1048576.0);
    return 1;
}
// Contiguous segments are joined only under memory-map pressure: the process's maps at the last count (maps_tick) at DM_VK_COALESCE_PCT (default 40, the share where
// the dirty tracker starts coarsening) of vm.max_map_count or more; 0 = always, as before. A join saves one map a segment and costs a copy of all its bytes on the
// replay thread with the queue idle: Kirby and the Forgotten Land places its 1.4 GiB pool in 16 MiB parts as the player walks, and joining them (up to 256 MiB, 32 a
// submission) held the frame 100-700 ms at the same two spots of the first path at 7 % of the limit (130,000-770,000 page faults on the replay thread, 2026-11-13).
// Ocarina of Time's thousands of small pools, which the joins are for, pass the share long before the 75 % budget. Not counted yet (the first count, DM_VK_MAPS=0): no joins
static int coalesce_pressure(void) {
    int pct = VKA_ENV("DM_VK_COALESCE_PCT", 40); if (pct <= 0) return 1;
    int n = atomic_load(&g_maps_n), mx = atomic_load(&g_maps_max);
    return n > 0 && mx > 0 && (int64_t)n * 100 >= (int64_t)mx * pct;
}
static int contiguous_segs_due(void) {
    if (!coalesce_pressure()) return 0;
    pthread_rwlock_rdlock(&g_rw);
    int due = 0;
    for (int i = 0; i < g_nsg - 1; i++) {
        if (g_sg[i].hi == g_sg[i + 1].lo && !g_sg[i].fd_alias && !g_sg[i + 1].fd_alias) { due = 1; break; }
    }
    pthread_rwlock_unlock(&g_rw);
    return due;
}
// The time vka_mem_join_due waited for the queue (the upload batch's flush and vka_queue_idle; cumulative ns, the replay thread's): the pace cost line puts it apart
// from the joins' scan and work (vka_exec_begin_parts times the whole call)
static uint64_t g_join_idle_ns;
void vka_mem_join_stats(uint64_t *idle_ns) { *idle_ns = g_join_idle_ns; }
// At the start of a submission (vka_rp_sub_begin, the replay thread; nothing recorded is held back there): the joins the asks queued (Joining parts). The queue is
// waited idle once for all of them. A pool being placed (lazy 2) keeps its joins for the next submission; one finalized or placed whole since drops them
void vka_mem_join_due(void) {
    int has_join = atomic_load_explicit(&g_join_n, memory_order_relaxed);
    int has_contig = contiguous_segs_due();
    if (!has_join && !has_contig) return;
    if (has_join) {
        pthread_mutex_lock(&g_pmu);
        int any = 0;
        for (int j = 0; j < g_njoin && !any; j++) for (int i = 0; i < g_npool; i++) if (g_pool[i].id == g_join[j].id && g_pool[i].lazy == 1) { any = 1; break; }
        if (!any) {   // all for pools gone, placed whole, or being placed: drop the first two kinds
            int w = 0; for (int j = 0; j < g_njoin; j++) { int keep = 0; for (int i = 0; i < g_npool; i++) if (g_pool[i].id == g_join[j].id && g_pool[i].lazy == 2) keep = 1; if (keep) g_join[w++] = g_join[j]; }
            g_njoin = w; atomic_store(&g_join_n, w);
            pthread_mutex_unlock(&g_pmu);
            if (!has_contig) return;
        } else {
            pthread_mutex_unlock(&g_pmu);
        }
    }
    uint64_t t0 = mono_ns();
    vka_up_flush();   // an open upload batch to the queue: it may name a part's buffer
    int idle = vka_queue_idle(); g_join_idle_ns += mono_ns() - t0;
    if (!idle) return;   // (a GPU hang, or not idle in the hang time: tried again at the next submission)
    uint64_t t1 = mono_ns();
    for (;;) {
        pthread_mutex_lock(&g_pmu);
        int r = -1, pi = -1;
        for (int j = 0; j < g_njoin && r < 0;) {
            int k = -1; for (int i = 0; i < g_npool; i++) if (g_pool[i].id == g_join[j].id) { k = i; break; }
            if (k < 0 || !g_pool[k].lazy) { g_join[j] = g_join[--g_njoin]; continue; }   // finalized, or placed whole since
            if (g_pool[k].lazy == 1) { r = j; pi = k; } else j++;
        }
        if (r < 0) { atomic_store(&g_join_n, g_njoin); pthread_mutex_unlock(&g_pmu); break; }
        typeof(g_join[0]) q = g_join[r]; g_join[r] = g_join[--g_njoin]; atomic_store(&g_join_n, g_njoin);
        // Peek without consuming the next request. A failed combined allocation still leaves both original joins possible.
        typeof(q) next = r < g_njoin ? g_join[r] : q;
        pool_ent pe = g_pool[pi]; g_pool[pi].lazy = 2;   // (as a placement: mtl_pool_need and mtl_pool_del wait for it)
        pthread_mutex_unlock(&g_pmu);
        uintptr_t jlo = 0, jhi = 0; int k0 = 0, k1 = 0, c, done = 0, shared = 0, across = 0, alias = 0; uint64_t tj = mono_ns();
        pthread_mutex_lock(&g_pl);
        _Static_assert(sizeof(uintptr_t) == 8 && offsetof(seg_t, lo) == 0 && offsetof(seg_t, hi) == 8, "vkp_join reads a segment's bounds as two uint64_t");
        c = vkp_join(g_sg, sizeof *g_sg, g_nsg, q.a, q.e, &k0, &k1);
        // Two buffers can straddle opposite ends of the same part. Joining them separately would allocate and copy the
        // first run twice. Only combine private placed parts when the second request needs that same segment too.
        if (c > 1 && next.id == q.id && next.e > g_sg[k1].hi && next.a >= g_sg[k1].lo && next.a < g_sg[k1].hi) {
            int a, b;
            if (vkp_join(g_sg, sizeof *g_sg, g_nsg, next.a, next.e, &a, &b) > 1 && a == k1) {
                uintptr_t lo = g_sg[k0].lo, hi = g_sg[b].hi;
                int own = hi - lo <= join_cap() && (!V.max_alloc || hi - lo <= V.max_alloc);
                for (int k = k0; own && k <= b; k++)
                    own = g_sg[k].fd_alias == g_sg[k0].fd_alias && g_sg[k].refs == 1 && sl_has(&pe.segs, g_sg[k].lo);
                if (own && (g_sg[k0].fd_alias ? join_alias(k0, b) : join(k0, b))) {
                    done = 1; c = b - k0 + 1; jlo = lo; jhi = hi;
                }
            }
        }
        if (c > 1 && !done) {
            jlo = g_sg[k0].lo; jhi = g_sg[k1].hi;
            int nalias = 0; for (int k = k0; k <= k1; k++) { nalias += g_sg[k].fd_alias; if (g_sg[k].refs != 1 || !sl_has(&pe.segs, g_sg[k].lo)) shared = 1; }
            alias = nalias && nalias != c;   // (placed and exported-alias parts mixed: not joined)
            int fits = jhi - jlo <= join_cap() && (!V.max_alloc || jhi - jlo <= V.max_alloc);
            // A part shared with another pool is joined as the contiguous joins do (every pool that references the parts takes the new segment),
            // since the range is one the GPU is given now. These were left to the contiguous joins at each submission's start, which ran whatever the memory-map count
            // and are now kept for map pressure (DM_VK_COALESCE_PCT): without this, Kirby and the Forgotten Land's textures in a shader-code pool that lie across a
            // part shared with another pool were skipped (missing textures, `which are not joined (a part is shared with another pool)`, 2026-11-13)
            if (!alias && fits) { done = nalias ? join_alias(k0, k1) : join(k0, k1); across = done && shared; }
        }
        pthread_mutex_unlock(&g_pl);
        pthread_mutex_lock(&g_pmu);
        // join_finish updated this pool too. The snapshot shares its storage and still has the old length.
        for (int i = 0; i < g_npool; i++) if (g_pool[i].id == pe.id) { g_pool[i].lazy = 1; break; }
        pthread_cond_broadcast(&g_lzcv);
        pthread_mutex_unlock(&g_pmu);
        static uint64_t nj; static _Atomic int nred;
        if (done) { if (++nj <= 16 || !(nj & 63)) VLOGQ(mem, "memory pool %#lx+%#llx: %d parts joined into one%s, %#lx+%#lx, for %#lx+%#lx (%s; queue idle %.1f ms, join %.1f ms; %llu joins)", (unsigned long)pe.mem, (unsigned long long)pe.size, c,
                                                      across ? " with the other pools that share them" : "", (unsigned long)jlo, (unsigned long)(jhi - jlo), (unsigned long)q.a, (unsigned long)(q.e - q.a), q.why, (t1 - t0) / 1e6, (mono_ns() - tj) / 1e6, (unsigned long long)nj); }
        else if (c > 1 && atomic_fetch_add(&nred, 1) < 8)
            VRED("memory pool %#lx+%#llx: %#lx+%#lx (%s) lies across %d of its parts, %#lx+%#lx, which are not joined (%s): lookups over the whole range fail (draws that need it in one piece are skipped)",
                 (unsigned long)pe.mem, (unsigned long long)pe.size, (unsigned long)q.a, (unsigned long)(q.e - q.a), q.why, c, (unsigned long)jlo, (unsigned long)(jhi - jlo),
                 alias ? "placed and exported-alias parts mixed" : jhi - jlo > join_cap() ? "more than DM_VK_PLACE_JOIN_MB" : (V.max_alloc && jhi - jlo > V.max_alloc) ? "more than one allocation can be" : "the join failed");
    }
    if (contiguous_segs_due()) {
        pthread_mutex_lock(&g_pl);
        for (int it = 0; it < 32 && g_nsg > 1; it++) {
            int k0 = -1, k1 = -1;
            for (int i = 0; i < g_nsg - 1; i++) {
                if (g_sg[i].hi == g_sg[i + 1].lo && !g_sg[i].fd_alias && !g_sg[i + 1].fd_alias) {
                    k0 = i; k1 = i + 1;
                    while (k1 + 1 < g_nsg && g_sg[k1].hi == g_sg[k1 + 1].lo && !g_sg[k1 + 1].fd_alias
                           && (g_sg[k1 + 1].hi - g_sg[k0].lo) <= join_cap()
                           && (!V.max_alloc || (g_sg[k1 + 1].hi - g_sg[k0].lo) <= V.max_alloc)
                           && (k1 + 1 - k0 < 32)) {
                        k1++;
                    }
                    break;
                }
            }
            if (k0 < 0) break;
            uintptr_t clo = g_sg[k0].lo, chi = g_sg[k1].hi; int ccnt = k1 - k0 + 1;
            if (!join(k0, k1)) break;
            static uint64_t n_cjoin;
            if (++n_cjoin <= 16 || !(n_cjoin & 63))
                VLOGQ(mem, "placed memory coalesced: %d contiguous segments joined into one %#lx+%#lx (total: %llu)", ccnt, (unsigned long)clo, (unsigned long)(chi - clo), (unsigned long long)n_cjoin);
        }
        pthread_mutex_unlock(&g_pl);
    }
}
// The live memory pools (the frame capture's regions, vka_capture.c): at most max of them, the count returned
int vka_pools(uint64_t *lo, uint64_t *size, int max) {
    pthread_mutex_lock(&g_pmu);
    int n = g_npool; for (int i = 0; i < n && i < max; i++) { lo[i] = g_pool[i].mem; size[i] = g_pool[i].size; }
    pthread_mutex_unlock(&g_pmu);
    return n;
}
int vka_pool_bda(uint64_t addr, VkDeviceAddress *bda) { VkDeviceAddress b = 0; if (!vka_addr(addr, 1, NULL, NULL, &b) || !b) return 0; *bda = b; return 1; }
void mtl_alias_drop_pool(const void *pool) { vka_tex_drop_pool(pool); }
int mtl_addr(uint64_t addr, uint64_t len, void **buf, uint64_t *off) {
    VkBuffer b; VkDeviceSize o;
    if (!vka_addr(addr, len, &b, &o, NULL)) { if (off) *off = 0; return 0; }
    if (buf) *buf = (void *)b; if (off) *off = o; return 1;
}
uint64_t vka_mem_placed_nolock(void) { return g_placed_bytes; }
uint64_t vka_mem_placed_bytes(uint64_t *peak) { pthread_rwlock_rdlock(&g_rw); uint64_t n = g_placed_bytes; if (peak) *peak = g_placed_peak; pthread_rwlock_unlock(&g_rw); return n; }

// ---------- The process's memory maps ----------
// Linux lets a process have vm.max_map_count mappings (65,530); past it every mmap, mprotect or munmap that needs one more fails with ENOMEM, in any thread: the alias
// region's MapPhysicalMemory (hle_svc.c: FATAL SVC 0x2c mprotect … errno=12), scudo, the garbage collector. The dirty-page tracker's write protections split placed
// memory, and the GPU driver's mappings (kgsl) never merge again: each split stays until the segment goes. Blocks (nvn_dirty.c, DM_DIRTY_BLOCK_KB) bound the splits
// to a placed pool's bytes / 64 KiB, which is still more than the limit for a game with gigabytes of placed texture pools that it writes over a long session (Mario Kart
// World: 34-36k maps at its title, the limit after about seven minutes of racing). So a thread reads the count every DM_VK_MAPS_PERIOD_S seconds (5), with the pieces of
// each placed segment (vka_mapbudget.h vkmb_line), and
// - makes the tracker coarser as the count climbs (vkmb_block: blocks from 40 % of the limit, 4 times larger at 50, 60 and 70 %): new splits land on fewer boundaries;
// - past DM_VK_MAPS_BUDGET percent (75) makes the CPU map of the segments with the most pieces again in one piece (compact), down to 55 %. That is a swap like a
//   placement's: the tracker is held over the segment (its protected pages released and stamped: their textures upload again), the CPU map is taken down and the
//   same memory mapped placed again at the same address, faulted in before any protection splits it (see prefault), the range's other protections put back. The
//   memory, its buffer and its GPU address stay: the GPU does not see it. Threads that touch the range meanwhile wait in the swap's fault hook. At most every 20 s
//   and DM_VK_MAPS_COMPACT_N segments (8) a round. DM_VK_MAPS_COMPACT=0 turns it off; DM_VK_MAPS=0 the whole thread.
// Open: between the unmap and the placed map (microseconds) a system call that reads or writes the range (not through the host's pre-write hook) fails with EFAULT
// instead of waiting, as during a give-back (unplace)
typedef struct { long total, guest, placed, out_kgsl, adj_same, adj_touch; } mscan;   // adj_*: neighbours inside the guest block that touch (end = start) / that touch and have the same permissions and name (the kernel would have merged them but for their flags or offsets)
static uint64_t *g_ms_lo, *g_ms_hi; static int *g_ms_pc, *g_ms_fa, g_ms_cap;   // the segments as the scan saw them, their pieces, exported alias or not (the maps thread's own)
static vkmb_hist g_ms_ghist;   // the maps inside the guest block by (name, permissions, size), with g_ms_hist (the maps thread's own)
static vkmb_hist g_ms_hist;   // the maps outside the guest block by (name, permissions, size), when DM_VK_MAPS_HIST is on (the maps thread's own)
static int maps_scan(mscan *o, int nseg, uintptr_t glo, uintptr_t ghi, vkmb_hist *hist, vkmb_hist *ghist) {
    memset(o, 0, sizeof *o); if (nseg) memset(g_ms_pc, 0, (size_t)nseg * sizeof *g_ms_pc);
    if (hist) vkmb_hist_reset(hist);
    if (ghist) vkmb_hist_reset(ghist);
    uint64_t pv_hi = 0; char pv_perms[5] = ""; char pv_name[VKMB_NAME] = "";   // the previous map of the guest block
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC); if (fd < 0) return 0;
    static char b[131072]; size_t have = 0; ssize_t k = 0;
    for (;;) {
        if (have == sizeof b) { k = -1; break; }   // a line longer than the buffer: not the maps' text
        if ((k = read(fd, b + have, sizeof b - have)) <= 0) break;
        have += (size_t)k; size_t s = 0;
        for (size_t i = 0; i < have; i++) if (b[i] == '\n') {
            uint64_t a; int kg;
            if (vkmb_line(b + s, i - s, &a, &kg)) {
                o->total++;
                if (a >= glo && a < ghi) { o->guest++; int g = vkmb_seg(g_ms_lo, g_ms_hi, nseg, a); if (g >= 0) { o->placed++; g_ms_pc[g]++; }
                    if (ghist) {
                        vkmb_hist_add(ghist, b + s, i - s);
                        uint64_t lo, hi; char pm[5]; const char *nm; size_t nl; char key[VKMB_NAME];
                        if (vkmb_fields(b + s, i - s, &lo, &hi, pm, &nm, &nl)) {
                            vkmb_norm(nm, nl, key);
                            if (pv_hi == lo) { o->adj_touch++; if (!strcmp(pm, pv_perms) && !strcmp(key, pv_name)) o->adj_same++; }
                            pv_hi = hi; memcpy(pv_perms, pm, 5); memcpy(pv_name, key, VKMB_NAME);
                        }
                    } }
                else { o->out_kgsl += kg; if (hist) vkmb_hist_add(hist, b + s, i - s); }
            }
            s = i + 1;
        }
        memmove(b, b + s, have - s); have -= s;
    }
    close(fd);
    return k == 0;
}
// One segment's CPU map made again in one piece (see above). Caller holds g_pl. 1 = done, 0 = the segment is no longer there as the scan saw it
static int compact(uintptr_t lo, uintptr_t hi) {
    int k = sg_find(lo); if (k < 0 || g_sg[k].lo != lo || g_sg[k].hi != hi) return 0;   // given back (or placed again) since the scan
    // An exported alias (vka_fd_alias.h) is the host's own mmap of the memory's fd, and the driver's map of it lives elsewhere: unmap_placed would take that map
    // down and a placed map is not what the alias is (on a driver without placed maps it lands elsewhere and the host stops). The maps thread never picks one
    if (g_sg[k].fd_alias || VKA_MALI_ON) return 0;   // (nor a shadow buffer: the guest pages are not its map)
    VkDeviceMemory mem = g_sg[k].mem; size_t n = hi - lo;
    nvn_dirty_hold((const void *)lo, n);   // (as place: no protection of the tracker's in the range until the swap ends)
    prun pr[MAXRUN]; int npr = prot_runs(lo, hi, pr, MAXRUN), exact = prot_known(pr, &npr, lo, hi);
    swap_begin(lo, hi);
    unmap_placed(mem);   // (the bytes stay in the memory: nothing to copy, and a write before this is not lost)
    sw_hole_check(lo, n, 0, "compacting pool memory");
    int ok = 0; VkResult r = VK_SUCCESS;
    for (int t = 0; t < 2 && !ok; t++) {
        VkMemoryMapPlacedInfoEXT pi = {VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)lo};
        VkMemoryMapInfoKHR mi = {VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .pNext = &pi, .flags = VK_MEMORY_MAP_PLACED_BIT_EXT, .memory = mem, .offset = 0, .size = V.placed_range ? n : VK_WHOLE_SIZE};
        void *q = NULL;
        if (!(r = vk.vkMapMemory2KHR(V.dev, &mi, &q)) && q == (void *)lo) ok = 1;
        else if (!r) unmap_placed(mem);
    }
    // The memory was mapped at this address before; without its map the GPU and the CPU would see different bytes (the segment's lookups still name it)
    if (!ok) die("compacting pool memory %#lx+%#zx: the placed map at the same address failed (%d)", (unsigned long)lo, n, r);
    prefault(lo, hi);   // before any protection splits it (see prefault)
    prot_apply(pr, npr);
    swap_end_ok(exact);
    swap_end();
    nvn_dirty_unhold();
    return 1;
}
// The largest groups of maps outside the guest block (vka_mapbudget.h vkmb_hist), from DM_VK_MAPS_HIST percent of vm.max_map_count (40, the share where the dirty
// tracker starts coarsening; 0 off): when the count climbs past it, at each further 10 % step, and every 30 s while it stays over. The count falls and climbs again
// in cycles, so each climb past the share gets its own lines
static void maps_hist_log(const mscan *m, int pct, int step, int hist_pct, uint64_t now) {
    static int armed = 1, last_step = -1; static uint64_t last_ns;
    if (hist_pct <= 0) return;
    if (pct < hist_pct) { armed = 1; last_step = -1; return; }
    if (!armed && step <= last_step && now - last_ns < 30000000000ull) return;
    const vkmb_hist *h = &g_ms_hist; int idx[10], n = vkmb_hist_top(h, idx, 10), groups = 0;
    for (int i = 0; i < VKMB_HCAP; i++) groups += h->e[i].used;
    VLOGQ(mem, "memory maps outside the guest block: %ld of %ld in all (%d %% of the limit), %.0f MiB, in %d groups of (name, permissions, size)%s; the largest by maps (DM_VK_MAPS_HIST):",
         m->total - m->guest, m->total, pct, h->bytes / 1048576.0, groups, h->dropped ? ", some not sorted: the table is full" : "");
    for (int j = 0; j < n; j++) {
        const vkmb_hent *e = &h->e[idx[j]];
        VLOGQ(mem, "  maps outside #%d: %ld maps (%.1f %%), %.1f MiB: %s %s %s", j + 1, e->n, h->lines ? e->n * 100.0 / h->lines : 0.0, e->bytes / 1048576.0,
             e->perms, vkmb_bucket_name[e->bucket], e->name);
    }
    if (h->dropped) VLOGQ(mem, "  maps outside: %ld maps not sorted (more than %d groups)", h->dropped, VKMB_HCAP);
    {   // the guest block's own: what its maps are (a split from a protection, a fixed map of another flag set, a kgsl piece) and how many neighbours touch
        const vkmb_hist *g = &g_ms_ghist; int gi[10], gn = vkmb_hist_top(g, gi, 10);
        VLOGQ(mem, "memory maps inside the guest block: %ld, %.0f MiB; %ld touch the map before them, %ld of those with the same permissions and name (the kernel merges such neighbours unless their flags or file offsets differ); the largest by maps:",
             m->guest, g->bytes / 1048576.0, m->adj_touch, m->adj_same);
        for (int j = 0; j < gn; j++) {
            const vkmb_hent *e = &g->e[gi[j]];
            VLOGQ(mem, "  maps inside #%d: %ld maps (%.1f %%), %.1f MiB: %s %s %s", j + 1, e->n, g->lines ? e->n * 100.0 / g->lines : 0.0, e->bytes / 1048576.0, e->perms, vkmb_bucket_name[e->bucket], e->name);
        }
        if (g->dropped) VLOGQ(mem, "  maps inside: %ld maps not sorted (more than %d groups)", g->dropped, VKMB_HCAP);
    }
    void vka_pso_builds_log(void); vka_pso_builds_log();   // the compiles running now (the driver's compiler is the suspect for the scudo secondary maps)
    armed = 0; last_step = step; last_ns = now;
}
static void maps_tick(int *line_due) {
    static uint64_t last_compact_ns, last_line_ns; static int last_step = -1, nred_read, nred_cover;
    int mx = 0; plat_maps_count(&mx);   // (vm.max_map_count, read once)
    uint8_t *gb; size_t gs; void svc_guest_range(uint8_t **base, size_t *size); svc_guest_range(&gb, &gs);
    pthread_rwlock_rdlock(&g_rw);
    int nseg = g_nsg;
    if (nseg > g_ms_cap) { int c = nseg + nseg / 2 + 64; g_ms_lo = realloc(g_ms_lo, (size_t)c * 8); g_ms_hi = realloc(g_ms_hi, (size_t)c * 8); g_ms_pc = realloc(g_ms_pc, (size_t)c * sizeof *g_ms_pc); g_ms_fa = realloc(g_ms_fa, (size_t)c * sizeof *g_ms_fa); g_ms_cap = c; }
    for (int i = 0; i < nseg; i++) { g_ms_lo[i] = g_sg[i].lo; g_ms_hi[i] = g_sg[i].hi; g_ms_fa[i] = g_sg[i].fd_alias; }
    pthread_rwlock_unlock(&g_rw);
    int hist_pct = VKA_ENV("DM_VK_MAPS_HIST", 40);
    mscan m; uint64_t t0 = mono_ns();
    if (!maps_scan(&m, nseg, (uintptr_t)gb, (uintptr_t)gb + gs, hist_pct > 0 ? &g_ms_hist : NULL, hist_pct > 0 ? &g_ms_ghist : NULL) || !m.total) { if (!nred_read++) VRED("memory maps: /proc/self/maps could not be read: the maps budget is off"); return; }
    double scan_ms = (mono_ns() - t0) / 1e6;
    atomic_store(&g_maps_n, (int)m.total); atomic_store(&g_maps_max, mx);
    int pct = (int)(m.total * 100 / mx), step = pct / 10, act = 0;
    size_t want = vkmb_block(m.total, mx, 64 << 10), had = nvn_dirty_block_bytes();
    if (want > had) { nvn_dirty_block_at_least(want); act = 1; }
    long shed = vkmb_shed(m.total, mx, VKA_ENV("DM_VK_MAPS_BUDGET", VKMB_BUDGET_PCT), VKMB_TARGET_PCT);
    int npieced = 0; long inseg = 0; for (int i = 0; i < nseg; i++) if (g_ms_pc[i] > 1) { npieced++; inseg += g_ms_pc[i] - 1; }
    if (shed > 0 && VKA_ENV("DM_VK_MAPS_COMPACT", 1) && mono_ns() - last_compact_ns >= 20000000000ull) {
        int maxn = VKA_ENV("DM_VK_MAPS_COMPACT_N", 8); if (maxn < 1) maxn = 1; if (maxn > 256) maxn = 256;
        int idx[256]; long covered = 0, shed_done = 0; int k = vkmb_pick(g_ms_pc, g_ms_fa, nseg, shed, idx, maxn, &covered), done = 0;
        uint64_t c0 = mono_ns(), bytes = 0;
        for (int j = 0; j < k; j++) {
            pthread_mutex_lock(&g_pl);
            if (compact((uintptr_t)g_ms_lo[idx[j]], (uintptr_t)g_ms_hi[idx[j]])) { done++; shed_done += g_ms_pc[idx[j]] - 1; bytes += g_ms_hi[idx[j]] - g_ms_lo[idx[j]]; }
            pthread_mutex_unlock(&g_pl);
        }
        last_compact_ns = mono_ns(); act = 1;
        VLOGQ(mem, "memory maps: %ld of %d (%d %%), over the budget: %d placed segments (%.0f MiB) made one piece each again, about %ld maps fewer, %.1f ms (their textures upload again)",
             m.total, mx, pct, done, bytes / 1048576.0, shed_done, (mono_ns() - c0) / 1e6);
        if (covered < shed && nred_cover < 4) { nred_cover++;
            VRED("memory maps: %ld of %d, %ld over the target: placed memory's pieces cover only %ld of them (%ld maps in placed memory, %ld more in the guest block, %ld outside it)",
                 m.total, mx, shed, covered, m.placed, m.guest - m.placed, m.total - m.guest); }
        if (covered < shed && (m.guest - m.placed) > 2000) {
            nvn_dirty_release_all();
            act = 1;
            VLOGQ(mem, "memory maps: released dirty tracking protections across all pools to merge %ld guest anonymous maps", m.guest - m.placed);
        }
    }
    uint64_t now = mono_ns();
    if (*line_due || act || step != last_step || now - last_line_ns >= 60000000000ull) {
        VLOGQ(mem, "memory maps: %ld of %d (vm.max_map_count, %d %%): placed memory %ld in %d segments (%d split, %ld pieces more than one each), guest block anonymous %ld, outside the guest block %ld (%ld of them kgsl); dirty tracking by %s%zu KiB; read in %.1f ms (DM_VK_MAPS); the driver's CPU maps kept after vkUnmapMemory %llu of %llu",
             m.total, mx, pct, m.placed, nseg, npieced, inseg, m.guest - m.placed, m.total - m.guest, m.out_kgsl,
             nvn_dirty_block_bytes() ? "blocks of " : "pages of ", nvn_dirty_block_bytes() ? nvn_dirty_block_bytes() >> 10 : (size_t)getpagesize() >> 10, scan_ms,
             (unsigned long long)atomic_load(&g_um_kept), (unsigned long long)atomic_load(&g_um_n));
        void vka_hostmem_log(void); vka_hostmem_log();   // the live Vulkan objects and the heap beside the maps (vka_hostmem.c): who holds the scudo blocks and kgsl maps
        last_line_ns = now; last_step = step; *line_due = 0;
    }
    maps_hist_log(&m, pct, step, hist_pct, now);
}
static void *maps_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-maps");
    int line_due = 1;
    for (;;) {
        int s = VKA_ENV("DM_VK_MAPS_PERIOD_S", 5); if (s < 1) s = 1;
        sleep((unsigned)s);
        maps_tick(&line_due);
    }
    return NULL;
}
static void maps_start_once(void) {
    if (!VKA_ENV("DM_VK_MAPS", 1)) { VLOG("DM_VK_MAPS=0: the memory maps are not counted (no budget for the dirty tracker, no compaction)"); return; }
    pthread_t th; if (pthread_create(&th, NULL, maps_main, NULL)) { VRED("memory maps: the counting thread did not start"); return; }
    pthread_detach(th);
}
static void maps_start(void) { static pthread_once_t o = PTHREAD_ONCE_INIT; pthread_once(&o, maps_start_once); }

// The `[mem] rss:` line (vka_rsslog.h; docs/reference/memory.md "A per-category RSS line"): where the process's RAM is, by category, every DM_MEM_RSSLOG seconds (off unless set)
// and at the first frame the game presents. Its own thread, never the render thread: /proc/self/smaps costs tens of ms with tens of thousands of maps and holds the
// address space's lock for each read, so it is read once a minute, in one pass of 128 KiB reads with no allocation
static void rss_slurp(const char *path, char *b, size_t n) {
    b[0] = 0; int fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return;
    size_t have = 0; ssize_t k; while (have + 1 < n && (k = read(fd, b + have, n - 1 - have)) > 0) have += (size_t)k;
    close(fd); b[have] = 0;
}
static _Atomic uint64_t fresh_committed, fresh_calls, fresh_wait, fresh_failed;
static void rss_log(const char *why) {
    uint8_t *gb; size_t gs; void svc_guest_range(uint8_t **base, size_t *size); svc_guest_range(&gb, &gs);
    static char buf[131072], roll[2048], mi[4096], line[1536];
    vkrs_t st; vkrs_init(&st);
    int fd = open("/proc/self/smaps", O_RDONLY | O_CLOEXEC); if (fd < 0) return;
    size_t have = 0; ssize_t k; uint64_t t0 = mono_ns();
    for (;;) {
        if (have == sizeof buf) have = 0;   // a line longer than the buffer is not smaps' text: dropped
        if ((k = read(fd, buf + have, sizeof buf - have)) <= 0) break;
        have += (size_t)k; size_t s = 0;
        for (size_t i = 0; i < have; i++) if (buf[i] == '\n') { vkrs_line(&st, (uint64_t)(uintptr_t)gb, (uint64_t)(uintptr_t)gb + gs, buf + s, i - s); s = i + 1; }
        memmove(buf, buf + s, have - s); have -= s;
    }
    close(fd);
    double ms = (mono_ns() - t0) / 1e6;
    rss_slurp("/proc/self/smaps_rollup", roll, sizeof roll); rss_slurp("/proc/meminfo", mi, sizeof mi);
    vkrs_format(line, sizeof line, &st, roll, mi);
    LOGQ(mem, "[mem] rss: %s; read in %.0f ms (%s, DM_MEM_RSSLOG)", line, ms, why);
    if (atomic_load(&fresh_committed) || atomic_load(&fresh_failed))
        LOGQ(mem, "[mem] alias trial cumulative %llu KiB in %llu mappings, %llu failures, %.1f ms setup",
             (unsigned long long)atomic_load(&fresh_committed) / 1024, (unsigned long long)atomic_load(&fresh_calls),
             (unsigned long long)atomic_load(&fresh_failed), atomic_load(&fresh_wait) / 1e6);
}
// ---- Cherry Native diagnostics, on only with DM_MEM_RSSLOG: the system side of memory, which the per-category line cannot see (GPU memory the driver holds without a
// CPU mapping, zram, the kernel's own). Cheap reads only (no smaps): every second, logged when MemAvailable moved by 128 MiB or more, and every 5 s
static long long diag_kv(const char *b, const char *key) { const char *p = b ? strstr(b, key) : NULL; return p ? atoll(p + strlen(key)) : -1; }
static long long diag_num(const char *path) { char b[64]; rss_slurp(path, b, sizeof b); return b[0] ? atoll(b) : -1; }
static void diag_once(void) {
    char b[512], p1[96], p2[96]; const char *props[] = {"ro.lmk.use_minfree_levels", "ro.lmk.use_psi", "ro.lmk.swap_free_low_percentage", "ro.lmk.thrashing_limit", "ro.lmk.psi_partial_stall_ms",
        "ro.lmk.psi_complete_stall_ms", "ro.lmk.critical", "ro.lmk.low", "ro.lmk.medium", "ro.lmk.kill_heaviest_task", "ro.config.low_ram", "ro.product.model", "ro.build.fingerprint"};
    int n = 0; b[0] = 0;
    for (size_t i = 0; i < sizeof props / sizeof props[0]; i++) { p1[0] = 0; __system_property_get(props[i], p1); n += snprintf(b + n, sizeof b - (size_t)n > 0 ? sizeof b - (size_t)n : 0, "%s=%s ", props[i] + 3, p1[0] ? p1 : "-"); if ((size_t)n >= sizeof b) break; }
    LOG("[diag] system: %s", b);
    rss_slurp("/sys/block/zram0/disksize", p1, sizeof p1); rss_slurp("/sys/block/zram0/mm_stat", p2, sizeof p2);
    for (char *c = p1; *c; c++) if (*c == '\n') *c = 0; for (char *c = p2; *c; c++) if (*c == '\n') *c = 0;
    LOG("[diag] zram0 disksize %s; mm_stat %s; swappiness %lld; min_free_kbytes %lld; extra_free_kbytes %lld; watermark_scale %lld", p1[0] ? p1 : "?", p2[0] ? p2 : "?",
        diag_num("/proc/sys/vm/swappiness"), diag_num("/proc/sys/vm/min_free_kbytes"), diag_num("/proc/sys/vm/extra_free_kbytes"), diag_num("/proc/sys/vm/watermark_scale_factor"));
}
static void diag_tick(void) {
    static char mi[4096], st[4096], ps[256], ro[2048]; static long long last_av = -1; static uint64_t last_t;
    rss_slurp("/proc/meminfo", mi, sizeof mi);
    long long av = diag_kv(mi, "MemAvailable:");
    uint64_t now = mono_ns();
    if (last_av >= 0 && llabs(av - last_av) < 131072 && now - last_t < 5000000000ull) return;
    last_av = av; last_t = now;
    rss_slurp("/proc/self/status", st, sizeof st); rss_slurp("/proc/pressure/memory", ps, sizeof ps); rss_slurp("/proc/self/smaps_rollup", ro, sizeof ro);
    for (char *c = ps; *c; c++) if (*c == '\n') *c = ' ';
    long long kg = diag_num("/sys/class/kgsl/kgsl/page_alloc"), kgp = diag_num("/sys/class/kgsl/kgsl/page_alloc_max");
    uint64_t vka_frame(void);
    LOG("[diag] mem frame %llu: MemAvailable %lld MiB, MemFree %lld, Cached %lld, AnonPages %lld, Shmem %lld, Mapped %lld, Unevictable %lld, KReclaimable %lld, SwapFree %lld/%lld,"
        " Dirty %lld, Writeback %lld | process RssAnon %lld, RssFile %lld, RssShmem %lld, VmSwap %lld, Pss %lld, Pss_Anon %lld, Pss_File %lld, Pss_Shmem %lld | kgsl page_alloc %lld MiB (max %lld) | psi %s",
        (unsigned long long)vka_frame(), av / 1024, diag_kv(mi, "MemFree:") / 1024, diag_kv(mi, "\nCached:") / 1024, diag_kv(mi, "AnonPages:") / 1024, diag_kv(mi, "Shmem:") / 1024,
        diag_kv(mi, "Mapped:") / 1024, diag_kv(mi, "Unevictable:") / 1024, diag_kv(mi, "KReclaimable:") / 1024, diag_kv(mi, "SwapFree:") / 1024, diag_kv(mi, "SwapTotal:") / 1024,
        diag_kv(mi, "Dirty:") / 1024, diag_kv(mi, "Writeback:") / 1024, diag_kv(st, "RssAnon:") / 1024, diag_kv(st, "RssFile:") / 1024, diag_kv(st, "RssShmem:") / 1024,
        diag_kv(st, "VmSwap:") / 1024, diag_kv(ro, "\nPss:") / 1024, diag_kv(ro, "Pss_Anon:") / 1024, diag_kv(ro, "Pss_File:") / 1024, diag_kv(ro, "Pss_Shmem:") / 1024,
        kg >= 0 ? kg >> 20 : -1, kgp >= 0 ? kgp >> 20 : -1, ps[0] ? ps : "?");
}
static void *rss_main(void *arg) {
    int period = (int)(intptr_t)arg;
    pthread_setname_np(pthread_self(), "vk-rss");
    uint64_t vka_frame(void); int first = 0; uint64_t last = mono_ns();
    diag_once();
    for (;;) {
        sleep(1);
        diag_tick();
        uint64_t now = mono_ns();
        if (!first && vka_frame() > 0) { first = 1; last = now; rss_log("first frame"); }
        else if (now - last >= (uint64_t)period * 1000000000ull) { last = now; rss_log("periodic"); }
    }
    return NULL;
}
static void rss_start_once(void) {
    const char *e = getenv("DM_MEM_RSSLOG");
    int period = e ? atoi(e) : 0;
    if (period <= 0) return;
    pthread_t th;
    if (!pthread_create(&th, NULL, rss_main, (void *)(intptr_t)period)) pthread_detach(th);
}
static void rss_start(void) { static pthread_once_t o = PTHREAD_ONCE_INIT; pthread_once(&o, rss_start_once); }

// The hook hle_svc.c calls when it gives guest memory back (weak no-op there for the Apple builds; its region and open hooks stay the weak no-ops)
int dm_gfx_guest_release(uintptr_t lo, uintptr_t hi, int (*replace)(uintptr_t, uintptr_t)) {
    if (vka_mem_release(lo, hi)) return 1;
    if (!give_async()) return replace(lo, hi);
    pthread_mutex_lock(&g_pl);
    give_map_wait(lo, hi, 0);
    int r = replace(lo, hi);
    pthread_mutex_unlock(&g_pl);
    return r;
}
// A guest code address as module and offset (log lines; vka_draw.c's dispatch census): 0 = in no module
int vka_mod_off(uint64_t addr, const char **name, uint64_t *off) {
    module_t *m = addr ? module_of((const void *)(uintptr_t)addr) : NULL;
    if (!m) return 0;
    *name = m->name; *off = addr - (uint64_t)(uintptr_t)m->base; return 1;
}
// ---------- File-backed pools (DM_MEM_FILEBACK; vka_fileback.h) ----------
// From Anka Native (EddizEge's MIT fork, v0.2.2; NOTICE.md). DM_MEM_FILEBACK (read once; default 1, every game; 0 turns it off): a memory pool of the kinds
// DM_MEM_FILEBACK_KINDS names (default "shader,texture" with RAM saver or on a device of 12 GB or less, "shader" otherwise since 2026-12-11: Ocarina of Time's 14-minute route wrote 46 GB to flash, 0.6 GB
// with texture pools in RAM, and its worst frame fell from 90 to 67 ms on 16 GB; "shader" = shader code only, the launcher's Advanced › Textures in storage Off) becomes, at
// nvnMemoryPoolInitialize (hle_nvn.c, after mtl_pool_add), a MAP_SHARED mapping of an unlinked sparse file in TMPDIR (the app's cache folder) instead of private anonymous
// memory, by the swap the placements use: the range read-only (writers wait in the fault hook and the pre-write hook), the pages that hold data copied into the file's
// mapping elsewhere, that mapping moved over the range with mremap, the protections put back. Why: a pool the GPU is not given is written once and read rarely on the CPU
// (the host hashes shader code, vka_tex.c reads texture storage to make its images), and as anonymous memory under pressure it sits in zram, which keeps ~0.6-0.7 of each
// byte in RAM; as clean file pages the kernel drops it and reads it back from flash when touched. Only pools the GPU has not been given: one placed later (mtl_pool_need)
// has its pages replaced by the placed map as any pool's (the bytes copied first), and that part of the file is punched out (fb_placed). At nvnMemoryPoolFinalize
// (mtl_pool_del) what is still the file's goes back to anonymous memory with its bytes (the file's data extents) and the file range is punched; a release of guest memory
// under it (vka_mem_release) drops it (the host maps fresh pages there next). Kinds: shader = NVN_MEMORY_POOL_FLAGS_SHADER_CODE; texture = any other pool of
// DM_MEM_FILEBACK_MB (64) MiB or more that is neither virtual, physical nor compressible (a game's large texture pools: each area load writes what it streams into them to
// flash). Texture pools were a per-game choice until 2026-12-08; as anonymous memory they went to zram: Mario Kart World on the AYN Thor, 12 min in its menus, 4.6 GiB anonymous
// and 0.85 GiB swapped, against 3.1 GiB and none with them in the file (2.5 GiB of pools), frame times the same (docs/reference/memory.md). The shader kind needs a shader-code pool that stays unplaced: hle_nvn.c "Shader-code pools" (DM_VK_PLACE_SHADER_POOLS=0, the default)
// places one only for a command that hands the GPU data in it, not for the program addresses the game takes; with DM_VK_PLACE_SHADER_POOLS=1 its address places it and
// punches it out of the file at once, so the kind is off then (the copy and the flash writes would be for nothing). Shader code is written once per load and read on the
// CPU only (keys_hash), so its flash writes are about the game's shader code a boot. A failure
// leaves the range anonymous with its bytes ([RED] line), never half moved. Logged: each pool moved and given back (the first 8, then every 64th), the MiB moved and read
// back, the file's blocks on disk, the process's write_bytes since the first move (all of its writes to storage, not only these), the failures
static pthread_mutex_t g_fbmu = PTHREAD_MUTEX_INITIALIZER;   // the table and the file's size; lock order g_pl, then g_fbmu (never held across a swap)
static vkfb_tab g_fb; static _Atomic int g_fb_n;            // pieces still mapped from the file (g_fb_n: their count, read without the lock)
// Experimental storage for fully new alias pages on Strong. Unlinked, bounded, single-use extents. A placement or a
// release replaces the VMA normally. Nothing can reclaim or recycle a live file offset.
// Called under the SVC mapping lock. No storage reservation under the renderer lock.
static int fresh_alias_fd(void) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) return -1;
    char tmp[512];
    int len = snprintf(tmp, sizeof tmp, "%s/aw-alias-XXXXXX", dir);
    if (len <= 0 || (size_t)len >= sizeof tmp) return -1;
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return -1;
    struct statvfs st;
    if (unlink(tmp) || fstatvfs(fd, &st) || (uint64_t)st.f_bavail * st.f_frsize < (8ull << 30)) {
        close(fd);
        return -1;
    }
    return fd;
}
int dm_gfx_fresh_alias(uintptr_t lo, size_t n) {
    static int fd = -2;
    static uint64_t reserved, next;
    const uint64_t limit = 1280ull << 20;
    if (n < 65536 || n > limit - next || ((lo | n) & 4095) || lo < g_give_region[1].lo ||
        lo >= g_give_region[1].hi || n > g_give_region[1].hi - lo || !vka_ok()) return 0;
    if (fd == -2) fd = fresh_alias_fd();
    if (fd < 0) return 0;
    uint64_t t = mono_ns();
    if (next + n > reserved) {
        uint64_t block = 16ull << 20;
        uint64_t end = (next + n + block - 1) & ~(block - 1);
        if (vkfb_alloc(fd, &reserved, end - reserved) < 0) {
            close(fd); fd = -1;
            atomic_fetch_add(&fresh_failed, 1);
            return 0;
        }
    }
    uintptr_t hi = lo + n;
    pthread_mutex_lock(&g_pl);
    // A detached placement can still be publishing bytes, even with synchronous give-back.
    give_map_wait(lo, hi, 0);
    int si = sg_find(hi - 1);
    pthread_mutex_lock(&g_fbmu);
    int busy = (si >= 0 && g_sg[si].hi > lo) || vkfb_overlaps(&g_fb, lo, hi);
    pthread_mutex_unlock(&g_fbmu);
    int opened = 0;
    if (!busy) {
        void *p = mmap((void *)lo, n, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED, fd, (off_t)next);
        if (p == (void *)lo) {
            next += n;
            atomic_fetch_add(&fresh_committed, n);
            atomic_fetch_add(&fresh_calls, 1);
            opened = 1;
        } else {
            // MAP_FIXED failure may leave a hole. Only uncommitted host pages qualify.
            atomic_fetch_add(&fresh_failed, 1);
            close(fd); fd = -1;
            p = mmap((void *)lo, n, PROT_READ | PROT_WRITE, PLAT_GUEST_MAP | MAP_FIXED, -1, 0);
            opened = p == (void *)lo ? 1 : -1;
            if (opened > 0) plat_mem_name_guest(p, n);
        }
        if (opened > 0) dm_prot_known(lo, n, PROT_READ | PROT_WRITE);
    }
    int err = errno;
    pthread_mutex_unlock(&g_pl);
    atomic_fetch_add(&fresh_wait, mono_ns() - t);
    if (opened < 0) errno = err;
    return opened;
}
static vkfb_pages g_fb_pages;   // published with the first g_fb_n, for the memcpy counters only
static void fr_report(void);
static void fb_copy_init(void) {
    uint8_t *gb; size_t gs; void svc_guest_range(uint8_t **base, size_t *size); svc_guest_range(&gb, &gs);
    g_fb_pages.bits = calloc((gs / VKFB_PG + 63) / 64, sizeof *g_fb_pages.bits);
    if (g_fb_pages.bits) { g_fb_pages.lo = (uintptr_t)gb; g_fb_pages.hi = (uintptr_t)gb + gs; }
    else VRED("file-backed pools: no memory for the source and small copy counters");
}
static vkfb_tab g_fbk;   // with DM_MEM_KEEP: each moved pool's file range [lo, hi) and its kind in off (1 shader, 2 texture); file offsets are never reused (under g_fbmu)
static int g_fb_fd = -2, g_fb_pm = -2, g_fb_err; static uint64_t g_fb_next;
static struct { uint64_t pools, moved, kept, back, cut, fails, back_fails, gone; int64_t wb0; } g_fbs;   // kept: of moved, bytes left in memory at the move (fb_keep)
static int fb_kinds(void) {   // bit 1 shader, bit 2 texture; 0 off
    static int v = -1;
    if (v >= 0) return v;
    const char *e = getenv("DM_MEM_FILEBACK"), *k = getenv("DM_MEM_FILEBACK_KINDS");
    int on = e && *e ? atoi(e) > 0 : 1; v = 0;   // (default on: both kinds)
    const char *rs = getenv("DM_VK_RAM_SAVER");   // (the texture kind by default with RAM saver or on 12 GB or less; 16 GB keeps texture pools in RAM, since 2026-12-11)
    uint64_t mt = vka_mem_total(); int small = !mt || mt <= (13ull << 30);
    if (on) { const char *ks = k && *k ? k : (rs && atoi(rs) > 0) || small ? "shader,texture" : "shader"; v = (strstr(ks, "shader") ? 1 : 0) | (strstr(ks, "texture") ? 2 : 0);
              if ((v & 1) && !nvn_shader_pools_deferred()) { v &= ~1; VLOG("file-backed pools: shader kind off: DM_VK_PLACE_SHADER_POOLS=1 places shader-code pools for their address"); }
              if (v) VLOGQ(mem, "file-backed pools (DM_MEM_FILEBACK): %s%s%s (DM_MEM_FILEBACK_KINDS=%s), an unlinked file in %s", v & 1 ? "shader-code pools" : "", v == 3 ? " and " : "",
                   v & 2 ? "texture pools (large: flash writes at every area load)" : "", ks, getenv("TMPDIR") ? getenv("TMPDIR") : "(no TMPDIR: off)");
              if (!v && !strstr(ks, "shader") && !strstr(ks, "texture")) VRED("DM_MEM_FILEBACK_KINDS=%s names no kind (shader, texture): file-backed pools stay off", ks); }
    return v;
}
static int64_t proc_write_bytes(void) {   // /proc/self/io write_bytes, -1 unknown
    FILE *f = fopen("/proc/self/io", "re"); if (!f) return -1;
    char ln[128]; long long v = -1; while (fgets(ln, sizeof ln, f)) if (sscanf(ln, "write_bytes: %lld", &v) == 1) break;
    fclose(f); return v;
}
static void fb_line(char *b, size_t n) {   // (caller holds g_fbmu) the state for the log lines
    int64_t d = g_fb_fd >= 0 ? vkfb_disk(g_fb_fd) : -1, wb = proc_write_bytes();
    snprintf(b, n, "%d pieces, %.1f MiB file-backed; moved %.1f MiB in %llu pools (%.1f MiB of it kept in memory), read back %.1f MiB, %.1f MiB cut by placements or releases; file blocks %.1f MiB (reserved at each move, written or not); process write_bytes %.1f MiB since the first; %llu failures",
             g_fb.n, vkfb_tab_bytes(&g_fb) / 1048576.0, g_fbs.moved / 1048576.0, (unsigned long long)g_fbs.pools, g_fbs.kept / 1048576.0, g_fbs.back / 1048576.0, g_fbs.cut / 1048576.0, d >= 0 ? d / 1048576.0 : -1.0,
             wb >= 0 && g_fbs.wb0 >= 0 ? (wb - g_fbs.wb0) / 1048576.0 : -1.0, (unsigned long long)(g_fbs.fails + g_fbs.back_fails));
}
int dm_gfx_fileback_line(char *b, size_t n) {   // hle_nvn.c shp_report: the totals line (0: no pool was moved and none failed)
    pthread_mutex_lock(&g_fbmu);
    int any = g_fbs.pools || g_fbs.fails; if (any) fb_line(b, n);
    pthread_mutex_unlock(&g_fbmu);
    if (any) fr_report();   // also when all the copies were small or only read from the file
    return any;
}
// The file-backed pools' bytes, for the texture cache's RAM rule (vka_tex.c img_limit_update, under g_tmu): a trylock, so no lock order with g_fbmu is made; a busy table
// answers with the last value
uint64_t vka_fileback_bytes(void) {
    static _Atomic uint64_t last;
    if (!pthread_mutex_trylock(&g_fbmu)) { atomic_store(&last, vkfb_tab_bytes(&g_fb)); pthread_mutex_unlock(&g_fbmu); }
    return atomic_load(&last);
}
// The readable runs of a range (vka_fileback.h's copies): 0 = a run is not mapped or the runs were not read (not moved then)
static int fb_runs(uintptr_t lo, uintptr_t hi, prun *pr, int *npr, vkfb_run *rr, int *nrr) {
    *npr = prot_runs(lo, hi, pr, MAXRUN); *nrr = 0;
    if (!prot_known(pr, npr, lo, hi)) return 0;
    for (int i = 0; i < *npr; i++) if (pr[i].prot & PROT_READ) rr[(*nrr)++] = (vkfb_run){pr[i].lo, pr[i].hi};
    return 1;
}
// DM_MEM_FILEBACK_KEEP_MB (read once; default 2048; 0 = never, every move writes its pages out and drops them as before 2026-11-24): a pool moved to the file keeps its
// pages in memory when MemAvailable, less the pool's size (the file's copy stands beside the pool's own pages until the move), is at least this many MiB
// (vka_reskeep.h vkrk_keep_at_move). The drop was there for the RAM the copy doubled (vka_fileback.h vkfb_to_file) and it cost the move a wait for flash on the game's
// thread (Ocarina of Time on the AYN Thor: 217 MiB of a 232 MiB pool in 430 ms, and 1-16 ms for a shader-code pool of under a MiB) and every later reader a read back
// from flash: 506 of the 607 MiB moved in one session were placed afterwards (the placement's copy took them through major faults: 6,808 in the frame that placed a
// 214 MiB piece), and an image's first upload read the rest on the replay thread. Kept pages are clean file pages once written back, so the kernel still drops them
// when it needs the room, which is what the file is for. MemAvailable is read at most once a second (caller holds g_pl)
static int fb_keep(uint64_t size, int64_t *avail_out) {
    static int64_t mb = -1, avail = -1; static uint64_t t_read;
    if (mb < 0) { const char *e = getenv("DM_MEM_FILEBACK_KEEP_MB"); mb = e && *e && atoll(e) >= 0 ? atoll(e) : 2048; }
    uint64_t now = mono_ns();
    if (mb > 0 && (!t_read || now - t_read >= 1000000000ull)) { avail = rk_avail_mb(); t_read = now; }
    *avail_out = avail;
    return vkrk_keep_at_move(avail, size, mb);
}
void dm_gfx_pool_fileback(const void *mem, uint64_t size, int kind) {   // hle_nvn.c nvnMemoryPoolInitialize, after mtl_pool_add; kind 1 shader code, 2 other
    int k = fb_kinds(); if (!(k & kind) || !size) return;
    if (kind == 2) { static int64_t mb = -1; if (mb < 0) { const char *e = getenv("DM_MEM_FILEBACK_MB"); mb = e && *e ? atoll(e) : 64; } if (size < (uint64_t)mb << 20) return; }
    uintptr_t lo = (uintptr_t)mem, hi = lo + size; const char *what = kind == 1 ? "shader code" : "texture";
    if ((lo | size) & (VKFB_PG - 1)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 4) VLOGQ(mem, "file-backed pools: pool %#lx+%#llx is not page aligned: stays anonymous", (unsigned long)lo, (unsigned long long)size); return; }
    uint64_t t0 = mono_ns();
    pthread_mutex_lock(&g_pl);   // no placement over it meanwhile
    if (give_async()) give_map_wait(lo, hi, 0);
    int si = sg_find(hi - 1), placed = si >= 0 && g_sg[si].hi > lo;   // (the last segment starting below hi: segments are disjoint and sorted)
    pthread_mutex_lock(&g_fbmu);
    int over = vkfb_overlaps(&g_fb, lo, hi);
    if (g_fb_fd == -2) {
        fb_copy_init();
        const char *dir = getenv("TMPDIR"); g_fb_fd = dir && *dir ? vkfb_open(dir, &g_fb_err) : (g_fb_err = ENOENT, -1);
        g_fb_pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC); g_fbs.wb0 = proc_write_bytes();
        if (g_fb_fd < 0) VRED("file-backed pools: no unlinked file in TMPDIR %s (%s): pools stay anonymous memory", dir ? dir : "(unset)", strerror(g_fb_err));
        else VLOGQ(mem, "file-backed pools: unlinked file in %s (descriptor %d)%s", dir, g_fb_fd, g_fb_pm < 0 ? "; /proc/self/pagemap not readable: every readable page of a pool is looked at (zero pages still skipped)" : "");
    }
    // Reserve the entry before touching guest bytes. An allocation failure
    // from the staging mmap leaves the original range intact and the file empty.
    int no_slot = g_fb_fd >= 0 && !placed && !over && !vkfb_tab_room(&g_fb, 1);
    int64_t off = g_fb_fd < 0 || placed || over || no_slot ? -1 : vkfb_alloc(g_fb_fd, &g_fb_next, size);
    if (off >= 0) g_fb.reserved = 1;
    else if (g_fb_fd >= 0 && !placed && !over) g_fbs.fails++;
    pthread_mutex_unlock(&g_fbmu);
    if (off < 0) {
        pthread_mutex_unlock(&g_pl);
        if (g_fb_fd >= 0 && (placed || over)) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOGQ(mem, "file-backed pools: pool %#lx+%#llx (%s) %s: stays as it is", (unsigned long)lo, (unsigned long long)size, what,
                                                                                     placed ? "is placed memory already" : "may overlap a file-backed piece"); }
        else if (no_slot) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("file-backed pools: no room in the table: pool stays anonymous"); }
        else if (g_fb_fd >= 0) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VRED("file-backed pools: pool %#lx+%#llx (%s): the file did not grow (%s): stays anonymous memory", (unsigned long)lo, (unsigned long long)size, what, strerror((int)-off)); }
        return;
    }
    nvn_dirty_hold(mem, size);   // (as place: the tracker's protections must not change under the swap)
    prun pr[MAXRUN]; vkfb_run rr[MAXRUN]; int npr, nrr, r = -EFAULT, lost = 0; uint64_t copied = 0;
    int known = fb_runs(lo, hi, pr, &npr, rr, &nrr), exact = known; int64_t avail = -1; int keep = known && fb_keep(size, &avail);
    if (known) {
        swap_begin(lo, hi);
        prot_readonly(pr, npr);   // writers wait in the fault hook from here
        // A clean, reclaimed file page may have neither the present nor the swap bit.
        // Preserve the data even if the trial stopped reserving storage earlier.
        int trial = atomic_load(&fresh_committed) && lo < g_give_region[1].hi && hi > g_give_region[1].lo;
        r = vkfb_to_file(g_fb_fd, (uint64_t)off, lo, size, rr, nrr, trial ? -1 : g_fb_pm, keep, &copied, &lost);
        if (lost > 0) plat_mem_name_guest((void *)lo, size);   // (mapped again as anonymous memory from the copy)
        if (!r || lost > 0) prot_apply(pr, npr);   // the new mapping is read-write: the protections the range had
        else if (!lost) for (int i = 0; i < npr; i++) sw_mprotect(pr[i].lo, pr[i].hi - pr[i].lo, pr[i].prot);   // not moved: the old pages, their protections back
        swap_end_ok(exact && !lost);
        swap_end();
    }
    // Publish before allowing a placement to replace these pages.
    pthread_mutex_lock(&g_fbmu);
    g_fb.reserved = 0;
    if (!r) {
        vkfb_tab_insert(&g_fb, lo, hi, (uint64_t)off);
        vkfb_mark(&g_fb_pages, lo, hi, 1);
    }
    int nlog = 0; if (!r) { g_fbs.pools++; g_fbs.moved += copied; if (keep) g_fbs.kept += copied; atomic_store(&g_fb_n, g_fb.n); nlog = g_fbs.pools <= 8 || !(g_fbs.pools & 63); } else g_fbs.fails++;
    if (!r && rk_on()) vkfb_tab_add(&g_fbk, (uintptr_t)off, (uintptr_t)off + size, (uint64_t)kind);   // (the keeper's log by kind; a table that cannot grow only loses the kind)
    if (r && lost >= 0) vkfb_punch(g_fb_fd, (uint64_t)off, size);
    pthread_mutex_unlock(&g_fbmu);
    nvn_dirty_unhold();
    pthread_mutex_unlock(&g_pl);
    char st[400];
    if (r || nlog) { pthread_mutex_lock(&g_fbmu); fb_line(st, sizeof st); pthread_mutex_unlock(&g_fbmu); }
    if (lost < 0) VRED("file-backed pools: guest range %#lx+%#llx unmapped after failed recovery (%s), file extent retained at %#llx",
                       (unsigned long)lo, (unsigned long long)size, strerror(-r), (unsigned long long)off);
    else if (r) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8)
        VRED("file-backed pools: pool %#lx+%#llx (%s) not moved: %s%s; it stays anonymous memory with its bytes. %s", (unsigned long)lo, (unsigned long long)size, what,
             known ? strerror(-r) : "its protections were not read or a page of it is not mapped", lost ? " (the range was taken down by the failed mremap and mapped again from the copy)" : "", st); }
    else if (nlog) VLOGQ(mem, "file-backed pools: pool %#lx+%.1f MiB (%s): %.1f MiB of data moved to the file (%.1f ms; %s, MemAvailable %lld MiB); %s", (unsigned long)lo, size / 1048576.0, what, copied / 1048576.0, (mono_ns() - t0) / 1e6,
                   keep ? "its pages kept in memory" : "its pages written out and dropped", (long long)avail, st);
    if (!r) sync_file_range(g_fb_fd, off, (off64_t)size, SYNC_FILE_RANGE_WRITE);   // its dirty pages start to go to flash now (no wait), so they are clean, and droppable, sooner
    if (!r) rk_start();
}
// Remove one piece at a time under g_fbmu. A release cannot depend on
// allocating a list of old mappings: the guest can reuse these addresses.
static int fb_take(uintptr_t lo, uintptr_t hi, int back, vkfb_piece *piece) {
    uintptr_t end;
    int r = vkfb_take(&g_fb, lo, hi, back, piece, &end);
    if (r <= 0) return r;
    vkfb_mark(&g_fb_pages, piece->lo, end, 0);
    if (end > piece->hi) VRED("file-backed pools: split allocation failed, tail %#lx-%#lx remains mapped but untracked",
                              (unsigned long)piece->hi, (unsigned long)end);
    if (!back) {
        vkfb_punch(g_fb_fd, piece->off, piece->hi - piece->lo);
        g_fbs.cut += piece->hi - piece->lo;
    }
    return 1;
}
// A placement replaced [lo, hi) (caller holds g_pl).
static void fb_placed(uintptr_t lo, uintptr_t hi) {
    if (!atomic_load_explicit(&g_fb_n, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_fbmu);
    vkfb_piece piece; int k = 0;
    while (fb_take(lo, hi, 0, &piece) > 0) k++;
    atomic_store(&g_fb_n, g_fb.n);
    pthread_mutex_unlock(&g_fbmu);
    if (k) { static _Atomic int n; if (atomic_fetch_add(&n, 1) < 8) VLOGQ(mem, "file-backed pools: placement %#lx-%#lx took %d file-backed piece%s (punched out of the file)", (unsigned long)lo, (unsigned long)hi, k, k == 1 ? "" : "s"); }
}
// [lo, hi) finalized (back: its pieces go back to anonymous memory, with their bytes) or released by the host (back 0: dropped, the host maps fresh pages there)
static void fb_gone(uintptr_t lo, uintptr_t hi, int back) {
    if (!atomic_load_explicit(&g_fb_n, memory_order_relaxed) || hi <= lo) return;
    uint64_t t0 = mono_ns(), rb = 0;
    int k = 0, failed = 0, lostn = 0, unmapped = 0;
    if (back) pthread_mutex_lock(&g_pl);
    pthread_mutex_lock(&g_fbmu);
    uintptr_t cursor = lo;
    vkfb_piece piece;
    while (cursor < hi) {
        int taken = fb_take(cursor, hi, back, &piece);
        if (taken < 0) {
            g_fbs.back_fails++;
            VRED("file-backed pools: no slot to restore %#lx-%#lx, remaining pieces stay file-backed", (unsigned long)cursor, (unsigned long)hi);
            break;
        }
        if (!taken) break;
        k++;
        cursor = piece.hi;   // never retry a failed move in this pass
        if (!back) continue;
        atomic_store(&g_fb_n, g_fb.n);
        pthread_mutex_unlock(&g_fbmu);
        uintptr_t a = piece.lo, e = piece.hi; prun pr[MAXRUN]; vkfb_run rr[MAXRUN]; int npr, nrr, l = 0, r = -EFAULT; uint64_t c = 0;
        int known = fb_runs(a, e, pr, &npr, rr, &nrr);
        if (known) {
            swap_begin(a, e); prot_readonly(pr, npr);
            r = vkfb_to_anon(g_fb_fd, piece.off, a, e - a, rr, nrr, &c, &l);
            if (!r || l > 0) plat_mem_name_guest((void *)a, e - a);   // (named as the guest block again, as sw_mmap_fixed does: it merges with its neighbours)
            if (!r || l > 0) prot_apply(pr, npr); else if (!l) for (int j = 0; j < npr; j++) sw_mprotect(pr[j].lo, pr[j].hi - pr[j].lo, pr[j].prot);
            swap_end_ok(!r && !l); swap_end();
        }
        pthread_mutex_lock(&g_fbmu);
        g_fb.reserved--;
        if (l < 0) { unmapped++; VRED("file-backed pools: guest range %#lx-%#lx unmapped after failed recovery (%s), file extent retained at %#llx",
                        (unsigned long)a, (unsigned long)e, strerror(-r), (unsigned long long)piece.off); }
        else if (!r || l > 0) { vkfb_punch(g_fb_fd, piece.off, e - a); rb += c; lostn += l; }
        else { failed++; vkfb_tab_insert(&g_fb, a, e, piece.off); vkfb_mark(&g_fb_pages, a, e, 1); }
    }
    atomic_store(&g_fb_n, g_fb.n);
    pthread_mutex_unlock(&g_fbmu);
    if (back) pthread_mutex_unlock(&g_pl);
    if (!k) return;
    char st[400]; pthread_mutex_lock(&g_fbmu); g_fbs.back += rb; g_fbs.back_fails += (uint64_t)(failed + unmapped); g_fbs.gone++; uint64_t ng = g_fbs.gone; fb_line(st, sizeof st); pthread_mutex_unlock(&g_fbmu);
    if (failed) VRED("file-backed pools: %#lx-%#lx: %d of %d pieces did not go back to anonymous memory (a mapping or the protections failed): they stay file-backed with their bytes. %s", (unsigned long)lo, (unsigned long)hi, failed, k, st);
    else if (!unmapped && (ng <= 8 || !(ng & 63) || lostn)) VLOGQ(mem, "file-backed pools: %#lx-%#lx %s: %d piece%s, %.1f MiB read back (%.1f ms)%s; %s", (unsigned long)lo, (unsigned long)hi, back ? "finalized, back to anonymous memory" : "released (dropped)",
                                                  k, k == 1 ? "" : "s", rb / 1048576.0, (mono_ns() - t0) / 1e6, lostn ? " (a failed mremap took a range down: mapped again from the copy)" : "", st);
}

// ---------- Fresh writes (DM_MEM_FILEBACK_FRESH) ----------
// A game that streams textures copies each over an old one's bytes. Where the kernel had dropped those pages, the copy's faults first read the old bytes back from flash, with
// up to 512 KiB around each (read_ahead_kb), only to overwrite them: Ocarina of Time in what an 8 GB phone has re-read 36 GB of file pages in 4 minutes, half of the page faults
// were the game's texture thread in memcpy, and Android ended the game for the stall (2026-12-11). So the game's memcpy is bound to this one (loader.c bind_sym): for a copy of
// FR_MIN bytes or more into a file-backed piece, the whole pages it covers that are not in memory become unwritten file blocks first (vkfb_fresh), and the faults read nothing
enum { FR_MIN = 32 << 10 };
typedef struct { _Atomic uint64_t n, bytes; } fr_count;
static struct { _Atomic uint64_t n, bytes, fresh, ns; fr_count src, small, runs; } g_fr;
static inline void fr_add(fr_count *c, size_t bytes) {
    if (!bytes) return;
    atomic_fetch_add_explicit(&c->bytes, bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&c->n, 1, memory_order_relaxed);
}
static void fr_report(void) {
    if (!atomic_load(&g_fr.n) && !atomic_load(&g_fr.src.n) && !atomic_load(&g_fr.small.n)) return;
    VLOGQ(mem, "fresh writes: %llu copies, %.1f MiB into file-backed pools, %.1f MiB of it not read back first; %.1f ms; source %llu copies %llu bytes, <32 KiB %llu copies %llu bytes, runs <4 pages %llu copies %llu bytes",
          (unsigned long long)atomic_load(&g_fr.n), atomic_load(&g_fr.bytes) / 1048576.0, atomic_load(&g_fr.fresh) / 1048576.0, atomic_load(&g_fr.ns) / 1e6,
          (unsigned long long)atomic_load(&g_fr.src.n), (unsigned long long)atomic_load(&g_fr.src.bytes),
          (unsigned long long)atomic_load(&g_fr.small.n), (unsigned long long)atomic_load(&g_fr.small.bytes),
          (unsigned long long)atomic_load(&g_fr.runs.n), (unsigned long long)atomic_load(&g_fr.runs.bytes));
}
static void fb_fresh(uintptr_t d, uintptr_t s, size_t n) {
    const uintptr_t end = d + n;
    if (end <= d || (s < end && s + n > d)) return;
    size_t skipped = 0;
    uint64_t t0 = 0, f = 0;
    for (uintptr_t at = d; at < end;) {
        // Pieces are sorted and disjoint. Look up each by address because a
        // release can change the table while mincore runs outside the lock.
        pthread_mutex_lock(&g_fbmu);
        int lo = 0, hi = g_fb.n;
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            if (g_fb.p[mid].hi <= at) lo = mid + 1;
            else hi = mid;
        }
        if (lo == g_fb.n || g_fb.p[lo].lo >= end) {
            pthread_mutex_unlock(&g_fbmu);
            if (at == d) return;
            break;
        }
        vkfb_piece p = g_fb.p[lo];
        int more = lo + 1 < g_fb.n && g_fb.p[lo + 1].lo < end;
        pthread_mutex_unlock(&g_fbmu);
        if (at == d) t0 = mono_ns();
        f += vkfb_fresh(g_fb_fd, &p, at, s + (at - d), end - at, &skipped);
        if (!more) break;
        at = p.hi;
    }
    atomic_fetch_add(&g_fr.bytes, n); atomic_fetch_add(&g_fr.fresh, f); atomic_fetch_add(&g_fr.ns, mono_ns() - t0);
    fr_add(&g_fr.runs, skipped);   // once per copy even if several short runs were left alone
    uint64_t k = atomic_fetch_add(&g_fr.n, 1) + 1;
    if (k <= 4 || !(k & 1023)) fr_report();
}
static void *fresh_memcpy(void *d, const void *s, size_t n) {
    if (atomic_load_explicit(&g_fb_n, memory_order_acquire)) {
        // No mincore on the source or small writes: that would add a system call to the copies we only count.
        fr_add(&g_fr.src, vkfb_covered(&g_fb_pages, (uintptr_t)s, n));
        if (__builtin_expect(n >= FR_MIN, 0)) fb_fresh((uintptr_t)d, (uintptr_t)s, n);
        else fr_add(&g_fr.small, vkfb_covered(&g_fb_pages, (uintptr_t)d, n));
    }
    return memcpy(d, s, n);
}
// Trace of whole-tile guest memcpy relocations. Size is a candidate filter,
// not a texture ID. Join on addresses, timestamps and the raw upload source hash.
enum { GRID_CPU_BYTES = 0x34600, GRID_CPU_LIMIT = 4096 };
typedef struct { uint64_t hash; int nz; } grid_cpu_digest;

static grid_cpu_digest grid_cpu_sample(const void *p) {
    // Don't dereference guest pointers, hold pool locks, or wait on another copier.
    // An inaccessible/short read (-1) or busy scratch (-2) is never a zero tile.
    static struct { _Atomic int busy; uint64_t words[GRID_CPU_BYTES / 8]; } slots[2];
    for (unsigned i = 0; i < 2; ++i) {
        if (atomic_exchange_explicit(&slots[i].busy, 1, memory_order_acquire)) continue;
        grid_cpu_digest out = {0, -1};
        if (!plat_mem_read((uintptr_t)p, slots[i].words, GRID_CPU_BYTES)) {
            uint64_t any = 0, h = 0x43b0d7e5u;
            for (size_t j = 0; j < GRID_CPU_BYTES / 8; ++j) {
                uint64_t x = slots[i].words[j];
                any |= x;
                h = (h ^ x) * 0x100000001b3ull;
            }
            out = (grid_cpu_digest){h, !!any};
        }
        atomic_store_explicit(&slots[i].busy, 0, memory_order_release);
        return out;
    }
    return (grid_cpu_digest){0, -2};
}

static __attribute__((noinline)) void *grid_cpu_copy(void *d, const void *s, size_t n, void *pc) {
    static _Atomic uint64_t issued;
    uint64_t seq = atomic_fetch_add_explicit(&issued, 1, memory_order_relaxed) + 1;
    if (seq > GRID_CPU_LIMIT) return fresh_memcpy(d, s, n);
    int saved = errno;
    uint64_t start = mono_ns();
    grid_cpu_digest src = grid_cpu_sample(s);
    errno = saved;
    void *ret = fresh_memcpy(d, s, n);
    saved = errno;
    grid_cpu_digest dst = grid_cpu_sample(d);
    VLOG("gridcpu seq=%llu ns=%llu end=%llu pc=%p src=%p dst=%p n=%#zx snz=%d dnz=%d srcHash=%016llx dstHash=%016llx",
         (unsigned long long)seq, (unsigned long long)start, (unsigned long long)mono_ns(), pc, (void *)s, d, n,
         src.nz, dst.nz, (unsigned long long)src.hash, (unsigned long long)dst.hash);
    if (seq == GRID_CPU_LIMIT) VLOG("gridcpu limit reached (%d)", GRID_CPU_LIMIT);
    errno = saved;
    return ret;
}

static void *grid_cpu_memcpy(void *d, const void *s, size_t n) {
    if (__builtin_expect(n == GRID_CPU_BYTES || n == 0x35000, 0))
        return grid_cpu_copy(d, s, n, __builtin_return_address(0));
    return fresh_memcpy(d, s, n);
}

void *dm_gfx_guest_memcpy(void) {
    const char *e = getenv("DM_MEM_FILEBACK_FRESH");
    if (e && *e && !atoi(e)) return NULL;   // the SDK's
    const char *mode = getenv("DM_VK_GRID_TRACE");
    if (mode && atoi(mode) == 2) {
        static _Atomic int announced;
        if (!atomic_exchange(&announced, 1)) VLOG("gridcpu armed bytes=%#x rounded=0x35000 limit=%d", GRID_CPU_BYTES, GRID_CPU_LIMIT);
        return (void *)grid_cpu_memcpy;
    }
    return (void *)fresh_memcpy;
}

// ---------- Resident keeper (DM_MEM_KEEP; vka_reskeep.h) ----------
// A page of a file-backed pool the kernel dropped while it was cold, or a page of the guest's anonymous memory it swapped to zram, comes back synchronously on the thread
// that touches it next: after Ocarina of Time stood still for 9 minutes on the AYN Thor, the first steps were five frames of 93-126 ms, each with 16,000-21,500 major faults
// while the game's thread waited (docs/reference/memory.md "Evicted pool and guest pages read back on the game's threads"). The keeper brings such pages back off the game's
// threads: one thread, vk-keep, started at the first moved pool, every RK_TICK_MS looks at up to RK_SCAN bytes in RK_WIN windows, round robin, first the
// file-backed pieces (vka_reskeep.h's cursor over a copy of g_fb), then the guest block (svc_guest_range). mincore says which pages are not in memory; a page is wanted back
// only when it holds something: in a piece, when the file has data there (SEEK_DATA: a never-written part reads as zero pages, no read saved); in the guest block, when
// pagemap says swapped (bit 62: mincore reads 0 for an untouched page too, and a piece's pages there are neither). For each run of wanted pages madvise(MADV_WILLNEED), in
// calls of at most RK_CALL (it holds the address space's lock for reading while zram decompresses): asynchronous readahead for the file, swap-in into the swap cache for
// anonymous memory (a piece's runs are asked through the file instead, after the lock: rk_piece). At most DM_MEM_KEEP_MB (32) MiB a second; nothing is asked while MemAvailable (read at most once a second) is under DM_MEM_KEEP_FLOOR_MB (4096; 1024 until 2026-11-24: in a play session of Ocarina of Time on the AYN Thor the keeper asked 5.2 GiB back in 5 minutes for 3.0 GiB of file-backed pools, at its cap for the last three with 3.4-3.7 GiB available, so the kernel took the same pages again, while with 4.7 GiB and more what it asked back stayed: 18-150 MiB in 40 s), so the
// keeper never pushes the phone toward the low-memory killer, and it does not look then. Below DM_MEM_COOL_BELOW_MB (0 off) the keeper starts writeback and marks
// file-backed texture pages cold, up to DM_MEM_COOL_MB (256) MiB a second. Its floor for asking back is at least the cooling threshold. DM_MEM_KEEP (read once; default
// 1 on Android; 0 off: no thread, nothing recorded). Logged every RK_LOG_S seconds when something was missing or held off; the [longframe] line has the last pass's MiB
enum { RK_WIN = 8 << 20, RK_TICK_MS = 250, RK_SCAN = 256 << 20, RK_CALL = 1 << 20, RK_LOG_S = 5, RK_RUNS = 64 };
static int g_rk_mb = 32, g_rk_floor = 4096;
static _Atomic uint64_t g_rk_last = UINT64_MAX;   // bytes found missing in the last pass; UINT64_MAX while no keeper runs, or it is held off
uint64_t vka_mem_keep_last(void) { return atomic_load_explicit(&g_rk_last, memory_order_relaxed); }   // vka_perf.c mtl_frame_extra ([longframe])
typedef struct { uint64_t miss[3], asked, res, wins, held, ticks, cooled, cool_wins, cool_ns; } rkst;   // miss by kind: 0 guest (swapped), 1 shader pools, 2 texture pools
static int rk_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DM_MEM_KEEP"); v = e && *e ? atoi(e) > 0 : 1;
                 const char *m = getenv("DM_MEM_KEEP_MB"), *f = getenv("DM_MEM_KEEP_FLOOR_MB");
                 if (m && *m && atoi(m) > 0) g_rk_mb = atoi(m);
                 if (f && *f && atoi(f) >= 0) g_rk_floor = atoi(f); }
    return v;
}
static int64_t rk_avail_mb(void) { char b[4096]; rss_slurp("/proc/meminfo", b, sizeof b); const char *p = strstr(b, "MemAvailable:"); return p ? atoll(p + 13) / 1024 : -1; }
static int fbk_kind(uint64_t off) {   // (caller holds g_fbmu) the kind of the pool whose file range holds off; 0 when not known
    int a = 0, b = g_fbk.n - 1;
    while (a <= b) { int m = (a + b) / 2; if (g_fbk.p[m].hi <= off) a = m + 1; else if (g_fbk.p[m].lo > off) b = m - 1; else return (int)g_fbk.p[m].off; }
    return 0;
}
// Copy the next live texture window. Try the placement lock because a placement may have replaced a map before removing its file-backed piece.
// 1 = found, 0 = no more windows, -1 = busy. Both locks are released before any advice or writeback.
static int rk_texture_window(uintptr_t cur, uintptr_t end, size_t win, vkfb_piece *out) {
    if (pthread_mutex_trylock(&g_pl)) return -1;
    if (pthread_mutex_trylock(&g_fbmu)) {
        pthread_mutex_unlock(&g_pl);
        return -1;
    }
    int found = 0;
    for (int i = 0; i < g_fb.n && g_fb.p[i].lo < end; i++) {
        vkfb_piece p = g_fb.p[i];
        if (p.hi <= cur || fbk_kind(p.off) != 2) continue;
        uintptr_t lo = p.lo > cur ? p.lo : cur, hi = p.hi < end ? p.hi : end;
        if (hi - lo > win) hi = lo + win;
        if (in_swap(lo, hi)) continue;
        *out = (vkfb_piece){lo, hi, p.off + (lo - p.lo)};
        found = 1;
        break;
    }
    pthread_mutex_unlock(&g_fbmu);
    pthread_mutex_unlock(&g_pl);
    return found;
}
static void rk_cool(uintptr_t *cur, size_t budget, rkst *s) {
    uintptr_t start = *cur, end = UINTPTR_MAX;
    while (budget && *cur < end) {
        vkfb_piece w;
        int found = rk_texture_window(*cur, end, budget < RK_WIN ? budget : RK_WIN, &w);
        if (found < 0) break;
        if (!found) {
            if (end != UINTPTR_MAX || !start) break;
            end = start; *cur = 0;   // wrap at most once and visit each byte at most once per pass
            continue;
        }
        size_t len = w.hi - w.lo;
        *cur = w.hi;
        budget -= len;
        s->cool_wins++;
        uint64_t t = mono_ns();
        sync_file_range(g_fb_fd, (off64_t)w.off, (off64_t)len, SYNC_FILE_RANGE_WRITE);
        s->cool_ns += mono_ns() - t;
        // Writeback may take time. Recheck the whole window and its file offset before advising the address.
        vkfb_piece live;
        if (rk_texture_window(w.lo, w.hi, len, &live) != 1 || live.lo != w.lo || live.hi != w.hi || live.off != w.off) continue;
        t = mono_ns();
        if (!madvise((void *)w.lo, len, MADV_COLD)) s->cooled += len;
        s->cool_ns += mono_ns() - t;
    }
}
static void rk_holes(uint64_t off, size_t npg, unsigned char *v) {   // pages of the file's [off, off + npg pages) with no data: not wanted (bit 0 set)
    uint64_t end = off + (uint64_t)npg * VKFB_PG, o = off;
    while (o < end) {
        off_t d = lseek(g_fb_fd, (off_t)o, SEEK_DATA);
        if (d < 0 && errno != ENXIO) return;   // (SEEK_DATA not known: every page counts)
        uint64_t de = d < 0 || (uint64_t)d > end ? end : (uint64_t)d & ~(uint64_t)(VKFB_PG - 1);
        for (uint64_t q = o; q < de; q += VKFB_PG) v[(q - off) / VKFB_PG] |= 1;
        if (de >= end) return;
        off_t h = lseek(g_fb_fd, (off_t)de, SEEK_HOLE);
        o = h < 0 ? end : ((uint64_t)h + VKFB_PG - 1) & ~(uint64_t)(VKFB_PG - 1);
    }
}
static void rk_swapped(int pm, uintptr_t lo, size_t npg, unsigned char *v) {   // pages not in memory and not swapped (untouched, a piece's, a placed map's): not wanted
    uint64_t e[512];
    for (size_t i = 0; i < npg; i += 512) {
        size_t m = npg - i < 512 ? npg - i : 512, j = 0;
        for (; j < m && (v[i + j] & 1); j++) {}
        if (j == m) continue;   // (all in memory: no read)
        if (pread(pm, e, m * 8, (off_t)((lo / VKFB_PG + i) * 8)) != (ssize_t)(m * 8)) { memset(v + i, 1, m); continue; }
        for (j = 0; j < m; j++) if (!((e[j] >> 62) & 1)) v[i + j] |= 1;
    }
}
static size_t rk_ask(const unsigned char *v, size_t npg, uintptr_t lo, size_t budget, int ask, uintptr_t *stop) {   // the runs, asked back unless held off; bytes missing
    vkrk_run r[RK_RUNS]; int n;
    size_t miss = vkrk_runs(v, npg, lo, budget, ask ? r : NULL, RK_RUNS, &n, stop);
    for (int i = 0; ask && i < n; i++) for (uintptr_t a = r[i].lo; a < r[i].hi; a += RK_CALL) madvise((void *)a, r[i].hi - a < RK_CALL ? r[i].hi - a : RK_CALL, MADV_WILLNEED);
    return miss;
}
static uint64_t rk_resident(const unsigned char *v, size_t npg) { uint64_t k = 0; for (size_t i = 0; i < npg; i++) k += v[i] & 1; return k * VKFB_PG; }
// Snapshot the file offset and kind under g_fbmu, then check residency and ask for readahead outside the lock.
// File offsets grow monotonically for the life of the file. A concurrent cut or hole punch can only make the advice unnecessary.
static size_t rk_piece(uintptr_t lo, uintptr_t hi, size_t budget, int ask, unsigned char *v, rkst *s, uintptr_t *stop) {
    *stop = hi;
    pthread_mutex_lock(&g_fbmu);
    int i = 0;
    while (i < g_fb.n && g_fb.p[i].hi <= lo) i++;
    if (i == g_fb.n || g_fb.p[i].lo > lo) {
        pthread_mutex_unlock(&g_fbmu);
        return 0;
    }
    vkfb_piece p = g_fb.p[i];
    int kind = fbk_kind(p.off) == 1 ? 1 : 2;
    pthread_mutex_unlock(&g_fbmu);

    if (hi > p.hi) hi = p.hi;
    *stop = hi;
    if (in_swap(lo, hi) || mincore((void *)lo, hi - lo, v)) return 0;
    size_t npg = (hi - lo) / VKFB_PG;
    s->res += rk_resident(v, npg);
    uint64_t foff = p.off + (lo - p.lo);
    rk_holes(foff, npg, v);

    vkrk_run runs[RK_RUNS];
    int count;
    size_t miss = vkrk_runs(v, npg, lo, budget, ask ? runs : NULL, RK_RUNS, &count, stop);
    s->miss[kind] += miss;
    for (int k = 0; ask && k < count; k++)
        posix_fadvise(g_fb_fd, (off_t)(foff + (runs[k].lo - lo)),
                      (off_t)(runs[k].hi - runs[k].lo), POSIX_FADV_WILLNEED);
    return miss;
}
static size_t rk_guest(int pm, uintptr_t lo, uintptr_t hi, size_t budget, int ask, unsigned char *v, rkst *s, uintptr_t *stop) {   // one window of the guest block
    size_t npg = (hi - lo) / VKFB_PG; *stop = hi;
    if (pm < 0 || in_swap(lo, hi) || mincore((void *)lo, hi - lo, v)) return 0;   // (ENOMEM: a hole in the block's maps: skipped)
    s->res += rk_resident(v, npg); rk_swapped(pm, lo, npg, v);
    size_t miss = rk_ask(v, npg, lo, budget, ask, stop); s->miss[0] += miss;
    return miss;
}
// One pass over at most scan bytes of the regions from *cur (pm -2: the file-backed pieces); *budget: bytes left to ask; *looked: bytes looked at. Bytes missing
static uint64_t rk_walk(const vkrk_reg *rg, int n, int pm, uintptr_t *cur, size_t scan, size_t *budget, int ask, unsigned char *v, rkst *s, size_t *looked) {
    uint64_t tot = 0, miss = 0; size_t done = 0; for (int i = 0; i < n; i++) tot += rg[i].hi - rg[i].lo;
    if (scan > tot) scan = (size_t)tot;   // (a pass looks at each byte once at most)
    while (done < scan && (!ask || *budget)) {
        uintptr_t lo, hi, stop; if (vkrk_window(rg, n, *cur, RK_WIN, &lo, &hi) < 0) break;
        size_t m = pm == -2 ? rk_piece(lo, hi, *budget, ask, v, s, &stop) : rk_guest(pm, lo, hi, *budget, ask, v, s, &stop);
        miss += m; if (ask) { *budget -= m; s->asked += m; }
        s->wins++; done += stop > lo ? stop - lo : VKFB_PG; *cur = stop > lo ? stop : hi;
    }
    *looked = done; return miss;
}
static void rk_log(rkst *s, double secs, int64_t avail, int floor, int cool_below) {
    if (!s->miss[0] && !s->miss[1] && !s->miss[2] && !s->held) return;
    char cold[160] = "";
    if (cool_below) snprintf(cold, sizeof cold, "; %.1f MiB advised cold (%llu cooling windows, %.1f ms in writeback and advice)",
                            s->cooled / 1048576.0, (unsigned long long)s->cool_wins, s->cool_ns / 1e6);
    VLOGQ(mem, "resident keeper: %.1f MiB of texture pools, %.1f MiB of shader pools and %.1f MiB of swapped guest memory were found not in memory in the last %.0f s; %.1f MiB asked back in the background (%llu windows scanned, %.1f MiB resident, held off %llu of %llu passes for low memory: MemAvailable %lld MiB, floor %d MiB, DM_MEM_KEEP)%s",
         s->miss[2] / 1048576.0, s->miss[1] / 1048576.0, s->miss[0] / 1048576.0, secs, s->asked / 1048576.0, (unsigned long long)s->wins, s->res / 1048576.0,
         (unsigned long long)s->held, (unsigned long long)s->ticks, (long long)avail, floor, cold);
    memset(s, 0, sizeof *s);
}
static void *rk_main(void *arg) {
    (void)arg; pthread_setname_np(pthread_self(), "vk-keep");
    // (at the process's own priority: its work is a few ms a second, and a thread at nice 19 that holds g_fbmu or the address space's lock keeps every thread that wants it waiting)
    static unsigned char v[RK_WIN / VKFB_PG];
    uint8_t *gb; size_t gs; void svc_guest_range(uint8_t **base, size_t *size); svc_guest_range(&gb, &gs);
    vkrk_reg guest = {((uintptr_t)gb + VKFB_PG - 1) & ~(uintptr_t)(VKFB_PG - 1), ((uintptr_t)gb + gs) & ~(uintptr_t)(VKFB_PG - 1)};
    int pm = gb && gs ? open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC) : -1;
    const char *cb = getenv("DM_MEM_COOL_BELOW_MB"), *cm = getenv("DM_MEM_COOL_MB");
    int cool_below = cb && *cb ? atoi(cb) : 0, cool_mb = cm && *cm ? atoi(cm) : 256;
    if (cool_below < 0) cool_below = 0;
    if (cool_mb < 0) cool_mb = 256;
    int floor = cool_below > g_rk_floor ? cool_below : g_rk_floor, cooling = 0;
    size_t cool_budget = vkrk_cool_budget((unsigned)cool_mb, 1000 / RK_TICK_MS);
    VLOGQ(mem, "resident keeper (DM_MEM_KEEP): on, up to %d MiB a second asked back (DM_MEM_KEEP_MB), none while MemAvailable is under %d MiB (DM_MEM_KEEP_FLOOR_MB%s); file-backed pools%s",
         g_rk_mb, floor, floor > g_rk_floor ? ", raised by DM_MEM_COOL_BELOW_MB" : "", pm >= 0 ? " and the guest block's swapped pages" : " only (no guest block or /proc/self/pagemap not readable)");
    vkrk_reg *rg = NULL; int cap = 0; uintptr_t cur_f = 0, cur_g = 0; rkst s = {{0}};
    uintptr_t cur_cool = 0;
    uint64_t t_log = mono_ns(), t_mem = 0; int64_t avail = -1; size_t tick_budget = (size_t)g_rk_mb * (1u << 20) / (1000 / RK_TICK_MS);
    for (;;) {
        usleep(RK_TICK_MS * 1000);
        uint64_t now = mono_ns();
        if (now - t_mem >= 1000000000ull) { avail = rk_avail_mb(); t_mem = now; }
        int cool = vkrk_cool_active(avail, cool_below);
        if (cool != cooling) {
            cooling = cool;
            VLOGQ(mem, "resident keeper: texture pool cooling %s (MemAvailable %lld MiB, threshold %d MiB, up to %d MiB a second)",
                 cooling ? "on" : "off", (long long)avail, cool_below, cool_mb);
        }
        int ask = avail >= floor;   // (MemAvailable not read: held off)
        s.ticks++; if (!ask) s.held++;
        uint64_t miss = UINT64_MAX;
        if (ask) {   // (held off, a look could ask for nothing: on a 12 GB device each took ~50 ms of CPU, with the address space's lock held in turn)
            pthread_mutex_lock(&g_fbmu);   // the pieces' ranges, copied (each window checks its piece again under the lock)
            int n = g_fb.n;
            if (n > cap) { void *q = realloc(rg, (size_t)n * sizeof *rg); if (q) { rg = q; cap = n; } }
            if (n > cap) n = cap;
            for (int i = 0; i < n; i++) rg[i] = (vkrk_reg){g_fb.p[i].lo, g_fb.p[i].hi};
            pthread_mutex_unlock(&g_fbmu);
            size_t budget = tick_budget, looked = 0, gl;
            miss = rk_walk(rg, n, -2, &cur_f, RK_SCAN / 2, &budget, 1, v, &s, &looked);   // the pieces first, half the pass at most; the guest block the rest
            if (pm >= 0) miss += rk_walk(&guest, 1, pm, &cur_g, RK_SCAN - looked, &budget, 1, v, &s, &gl);
        }
        atomic_store_explicit(&g_rk_last, miss, memory_order_relaxed);
        if (cooling) rk_cool(&cur_cool, cool_budget, &s);
        if (now - t_log >= RK_LOG_S * 1000000000ull) { rk_log(&s, (now - t_log) / 1e9, avail, floor, cool_below); t_log = now; }
    }
    return NULL;
}
static void rk_start_once(void) {
    if (!rk_on()) { VLOG("DM_MEM_KEEP=0: no resident keeper (evicted pool and guest pages come back on the thread that touches them)"); return; }
    pthread_t th; if (pthread_create(&th, NULL, rk_main, NULL)) { VRED("resident keeper: the thread did not start"); return; }
    pthread_detach(th);
}
static void rk_start(void) { static pthread_once_t o = PTHREAD_ONCE_INIT; pthread_once(&o, rk_start_once); }
#endif
