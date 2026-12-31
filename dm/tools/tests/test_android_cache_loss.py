"""Exercise the Vulkan cache saver's real control flow and file publication with a deterministic driver."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
VK = REPO / 'dm/gfx/vk_android'

DRIVER = r'''#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/resource.h>
static int lost, fail_sync, lose_during_sync;
static int snapshot_sync(int fd) {
    if (fail_sync) { errno = EIO; return -1; }
    if (lose_during_sync) lost = 1;
    return fsync(fd);
}
#define fsync snapshot_sync
#include "vka_cachefile.h"
#undef fsync
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef int VkResult;
enum { VK_SUCCESS = 0, VK_INCOMPLETE = 5, VK_ERROR_DEVICE_LOST = -4, VK_ERROR_OUT_OF_HOST_MEMORY = -1, VK_ERROR_UNKNOWN = -13 };
enum scenario { HEALTHY, LOST_BEFORE, LOST_AFTER_SIZE, LOST_AFTER_COPY, DRIVER_LOST_SIZE,
                DRIVER_LOST_COPY, INCOMPLETE_ONCE, INCOMPLETE_ALWAYS, LOST_AFTER_INCOMPLETE,
                SAME_BYTES, EMPTY_SUCCESS, BAD_HEADER, BUSY_STAGE, STALE_STAGE, OVERSIZE_SUCCESS, RESERVE_FAIL, SYNC_FAIL, LOST_BEFORE_RENAME, NOT_GROWN };
static int fileback;
static size_t query_size(void) { return fileback ? VKA_CACHE_FILE_THRESHOLD : 36; }
static unsigned char good[36] = {32, 0, 0, 0, 1, [32] = 0x42};
#define VK_PIPELINE_CACHE_HEADER_VERSION_ONE 1
static enum scenario mode;
static int reports, queries, copies, recipe_calls;
static uint64_t clock_ns;
static _Atomic uint64_t g_made = 2;
static _Atomic uint64_t g_saved_at = 1, g_save_ns_total;
static int g_pc = 1, g_pc_lib = 1, g_pc_persisted = 1;
static size_t g_pc_size;
static char g_pc_path[1024] = "cache";
typedef int vka_pck_ent;
static struct { int n, dead; vka_pck_ent *ent; } g_pck;
static struct { int dev; struct { uint32_t vendorID, deviceID; unsigned char pipelineCacheUUID[16]; } props; } V = {.dev = 1};
static void note(const char *format, ...) { (void)format; }
#define VLOG note
#define VLOGQ(g, ...) note(__VA_ARGS__)
#define VRED note
static uint64_t now_ns(void) { return ++clock_ns; }
static int vka_hung(void) { return lost; }
static void vka_device_lost(const char *why) {
    assert(!strcmp(why, "pipeline cache read"));
    reports++; lost = 1;
}
static int g_pred_on;   // the boot predictor (vka_prediction.inc): off here
static void pred_files_save(void) {}
static void pc_map_prefetch(void) {}   // (the mapped file of a by-reference load: none here)
static void pc_map_release(void) {}
static int pw_save(void) {
    recipe_calls++;
    assert(vka_cache_replace("cache.keys", "CPU", 3) == 1);
    return 1;
}
static vka_pck_ent *vka_shader_made(size_t *count) { *count = 0; return NULL; }
static char *vka_pck_format(int lib, int dead, vka_pck_ent *prior, size_t nprior,
                            vka_pck_ent *run, size_t nrun, size_t *len) {
    (void)lib; (void)dead; (void)prior; (void)nprior; (void)run; (void)nrun;
    assert(!lost); *len = 3;
    char *out = malloc(3); assert(out); memcpy(out, "NEW", 3); return out;
}
static VkResult driver_read(int device, int cache, size_t *size, void *out) {
    assert(device == 1 && cache == 1 && !lost);
    if (!out) {
        queries++;
        if (mode == DRIVER_LOST_SIZE) return VK_ERROR_DEVICE_LOST;
        if (mode == LOST_AFTER_SIZE) lost = 1;
        *size = query_size();
        return VK_SUCCESS;
    }
    copies++;
    assert(*size == (copies == 1 ? query_size() : query_size() + query_size()/4));
    // The driver's output itself is shared with the staging file, before publication.
    if (fileback) {
        int fd = open("cache.snapshot", O_RDONLY);
        struct stat st;
        assert(fd >= 0 && !fstat(fd, &st) && (uint64_t)st.st_size == *size);
        ((unsigned char *)out)[*size-1] = 0x53;
        unsigned char observed;
        assert(pread(fd, &observed, 1, *size-1) == 1 && observed == 0x53);
        close(fd);
    } else assert(access("cache.snapshot", F_OK));
    if (mode == OVERSIZE_SUCCESS) { ++*size; return VK_SUCCESS; }
    if (mode == EMPTY_SUCCESS) { *size = 0; return VK_SUCCESS; }
    if (mode == DRIVER_LOST_COPY) return VK_ERROR_DEVICE_LOST;
    if (mode == LOST_AFTER_COPY) lost = 1;
    if ((mode == INCOMPLETE_ONCE && copies == 1) || mode == INCOMPLETE_ALWAYS || mode == LOST_AFTER_INCOMPLETE) {
        if (mode == LOST_AFTER_INCOMPLETE) lost = 1;
        *size = 2; memcpy(out, "NO", 2);
        return VK_INCOMPLETE;
    }
    *size = sizeof good; memcpy(out, good, *size);
    if (mode == BAD_HEADER) ((unsigned char *)out)[0] = 64;
    return VK_SUCCESS;
}
static struct { VkResult (*vkGetPipelineCacheData)(int, int, size_t *, void *); } vk = { driver_read };
'''

CASES = r'''
int main(int argc, char **argv) {
    assert(argc == 3); mode = (enum scenario)atoi(argv[1]); fileback = atoi(argv[2]);
    const void *old = mode == SAME_BYTES ? (void *)good : (void *)"PREVIOUS";
    size_t old_size = mode == SAME_BYTES ? sizeof good : 8;
    assert(vka_cache_replace("cache", old, old_size));
    int held = -1;
    if (mode == BUSY_STAGE || mode == STALE_STAGE) {
        assert(fileback);
        held = open("cache.snapshot", O_RDWR | O_CREAT, 0600);
        assert(held >= 0 && write(held, "KEEP", 4) == 4);
        if (mode == BUSY_STAGE) assert(!flock(held, LOCK_EX));
        else { close(held); held = -1; }
    }
    struct stat before, after;
    assert(!stat("cache", &before));
    assert(vka_cache_replace("cache.lib", "OLD", 3));
    assert(vka_cache_replace("cache.keys", "OLD", 3));
    if (mode == RESERVE_FAIL) {
        struct rlimit limit;
        assert(!getrlimit(RLIMIT_FSIZE, &limit));
        limit.rlim_cur = 4096;
        signal(SIGXFSZ, SIG_IGN);
        assert(!setrlimit(RLIMIT_FSIZE, &limit));
    }
    fail_sync = mode == SYNC_FAIL;
    lose_during_sync = mode == LOST_BEFORE_RENAME;
    lost = mode == LOST_BEFORE;
    // The driver reports the size it had when the file was read: the file is the cache, nothing is copied, the stamp is still brought up to date
    if (mode == NOT_GROWN) g_pc_size = query_size();
    int success = mode == HEALTHY || mode == INCOMPLETE_ONCE || mode == SAME_BYTES || mode == STALE_STAGE || mode == NOT_GROWN, wrote = success && mode != NOT_GROWN;
    assert(save_now() == success);
    assert(g_pc_size == (success ? (mode == NOT_GROWN ? query_size() : sizeof good) : 0));   // the size a later save compares with
    assert(recipe_calls == 1 && vka_cache_equal("cache.keys", "CPU", 3));
    assert(vka_cache_equal("cache", wrote ? (void *)good : old, wrote ? sizeof good : old_size));
    assert(vka_cache_equal("cache.lib", success ? "NEW" : "OLD", 3));
    assert(g_saved_at == (success ? 2 : 1));
    assert(!stat("cache", &after));
    if (!wrote || mode == SAME_BYTES) assert(before.st_ino == after.st_ino);
    assert(reports == (mode == DRIVER_LOST_SIZE || mode == DRIVER_LOST_COPY));
    int expected_queries = mode == LOST_BEFORE ? 0 : mode == INCOMPLETE_ONCE ? 2 : mode == INCOMPLETE_ALWAYS ? 3 : 1;
    int expected_copies = mode == LOST_AFTER_SIZE || mode == DRIVER_LOST_SIZE || mode == BUSY_STAGE || mode == RESERVE_FAIL || mode == NOT_GROWN ? 0 : expected_queries;
    assert(queries == expected_queries && copies == expected_copies);
    if (held >= 0) {
        assert(vka_cache_equal("cache.snapshot", "KEEP", 4));
        close(held);
    } else assert(access("cache.snapshot", F_OK));
    return 0;
}
'''


class CacheLoss(unittest.TestCase):
    def test_open_and_schedule(self):
        text = (VK / 'vka_pso.c').read_text()
        opening = text[text.index('#define VKA_PC_REF_STYPE'):text.index('static void pc_open(void) {')]
        opening += text[text.index('static const char *hc_game_reason('):text.index('static void hc_destroy(')]
        scheduling = text[text.index('void vka_pso_save(int force) {'):text.index('// Import must distinguish')]
        driver = r'''
#include <assert.h>
#include <stdatomic.h>
#include <vulkan/vulkan_core.h>
#include "vka_cachefile.h"
#include "vka_pckeep.h"
#include "vka_pso_saver.h"
#define VKA_ENV(key, value) (value)
#include "vka_fpenv.h"
static void note(const char *format, ...) { (void)format; }
#define VLOG note
#define VLOGQ(g, ...) note(__VA_ARGS__)
#define VRED note
static int vka_fp_guest(void) { return 0; }
static const char *vka_driver_tag(void) { return "test"; }
static uint64_t clock_ns = 100000000000ull, g_pc_lib, g_pc_carried_from;
static _Atomic uint64_t g_made = 1;
static _Atomic int g_prep;   // (vka_pso.c: the boot hold; 0 here, outside it)
static _Atomic uint64_t g_saved_at, g_save_ns;
static uint64_t now_ns(void) { return clock_ns; }
static uint64_t vka_shader_lib_id(void) { return 1; }
static uint64_t pck_hash_of(void *ctx, uint64_t k) { (void)ctx; return k; }
static char g_pc_path[1024], g_pw_path[1100], g_pw_shared[1100];
static void unf_load(void) {} static void deadly_load(void) {}
static int g_pc_persisted, g_sv_up, creates, snapshots, reject;
static size_t g_pc_size;
static VkPipelineCache g_pc;
static vka_pck_stamp g_pck;
static struct { VkDevice dev; VkPhysicalDeviceProperties props; int driver_id, pc_merge, sysmem_cache; } V;
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT MADV_DONTNEED   // (Linux only; the test's host may not have it)
#endif
static vka_save_queue g_save_queue = VKA_SAVE_QUEUE_INIT;
static pthread_mutex_t g_save_mu = PTHREAD_MUTEX_INITIALIZER;
static void pw_load(void) {}
static void pw_start(void) {}
static int g_pred_on;   // the boot predictor (vka_prediction.inc): off here
static void pred_conf(int fresh) { (void)fresh; }
static void pred_poke(uint64_t t) { (void)t; }
static void *saver_main(void *a) { return a; }
static int save_now(void) { snapshots++; return 1; }
static void vka_compute_report_log(void) {}
static size_t expect_size;
static int honour, asked;   // the patched Turnip (android/tools/thor-turnip/pcache-ref.patch): keeps the initial data by reference when asked
static VkResult create(VkDevice d, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *p) {
    (void)d; (void)a;
    assert(ci->initialDataSize == expect_size);
    if (ci->pNext) {
        struct { VkStructureType sType; const void *pNext; uint32_t requested, honoured; } *r = (void *)ci->pNext;
        assert(r->sType == (VkStructureType)0x41575043 && r->requested && ci->initialDataSize);
        asked++; if (honour) r->honoured = 1;
    }
    if (expect_size) {
        assert(((const unsigned char *)ci->pInitialData)[32] == (expect_size == 36 ? 0 : 0x42));
        expect_size = 0;
    } else assert(!ci->pInitialData);
    creates++;
    if (reject && creates == 1) return VK_ERROR_INITIALIZATION_FAILED;
    *p = (VkPipelineCache)1;
    return VK_SUCCESS;
}
static VkResult size_query(VkDevice d, VkPipelineCache c, size_t *n, void *out) {
    (void)d; (void)c;
    if (out) { assert(*n >= 36); *n = expect_size = 36; memset(out, 0, *n); }
    else *n = 4096;
    return VK_SUCCESS;
}
static void destroy(VkDevice d, VkPipelineCache c, const VkAllocationCallbacks *a) { (void)d; (void)c; (void)a; }
static PFN_vkCreatePipelineCache dummy_create = create;
static struct { PFN_vkCreatePipelineCache vkCreatePipelineCache; PFN_vkGetPipelineCacheData vkGetPipelineCacheData; PFN_vkDestroyPipelineCache vkDestroyPipelineCache; } vk;
'''
        cases = r'''
int main(int argc, char **argv) {
    assert(argc == 2);
    int mode = atoi(argv[1]);
    (void)pc_map_prefetch;   // (the save's, stubbed here)
    setenv("DM_VK_PCACHE", "cache", 1);
    vk.vkCreatePipelineCache = dummy_create; vk.vkGetPipelineCacheData = size_query; vk.vkDestroyPipelineCache = destroy;
    if (mode == 9 || mode == 10) {
        unsetenv("DM_VK_PCACHE"); unsetenv("DM_VK_PREWARM_FILE"); setenv("DM_TEMP", ".", 1);
        V.sysmem_cache = mode == 10;
        pc_open_once();
        assert(!strcmp(g_pc_path, mode == 10 ? "./vk_pipelines-test-sysmem" VKA_PCACHE_GEN ".bin"
                                             : "./vk_pipelines-test" VKA_PCACHE_GEN ".bin"));
        assert(!strcmp(g_pw_path, "./vk_pipelines-test.keys"));
        return 0;
    }
    unsigned char b[33] = {0};
    uint32_t words[4] = {32, VK_PIPELINE_CACHE_HEADER_VERSION_ONE, 0, 0};
    memcpy(b, words, sizeof words); b[32] = 0x42;
    if (mode == 3) b[0] = 64; // Header larger than file.
    if (mode != 1) assert(vka_cache_replace("cache", b, sizeof b) == 1);
    const char *stamp = mode == 7 ? "0000000000000002\nkeep 1 dead 0 shaders 1\n000000000000000a 000000000000000a\n" :
                        mode == 8 ? "0000000000000002\n" : "0000000000000001\n";
    if (mode != 4) assert(vka_cache_replace("cache.lib", stamp, strlen(stamp)) == 1);
    expect_size = mode == 0 || mode == 2 || mode >= 5 ? sizeof b : 0; reject = mode == 2;
    if (mode >= 5) V.driver_id = VK_DRIVER_ID_MESA_TURNIP;   // 5: a Turnip that keeps the data by reference, 6: one that ignores the request
    honour = mode == 5;
    assert(vka_cache_replace("cache.hold.snapshot", "old", 3) == 1);
    pc_open_once();
    assert(access("cache.hold.snapshot", F_OK) != 0);
    assert(g_pc_carried_from == (mode == 7 ? 2 : 0));   // only a carried, content-checked stamp permits a linked store
    g_sv_up = 0; // Exercise the synchronous saver on the test clock.
    assert(g_pc && creates == (reject ? 2 : 1));
    assert(g_pc_persisted == (mode == 0 || mode >= 5));
    assert(g_pc_size == (mode == 0 || mode >= 5 ? 4096 : 0));   // the driver's size of the cache it accepted: a later save skips one that has not grown
    assert(asked == (mode >= 5));   // asked only of Turnip, and only with data
    assert(!V.pc_merge);   // Android API 35 filters out maintenance8
    if (mode == 5) assert(!hc_game_reason() && creates == 1);   // mapped, no probe
    if (mode == 1) {
        V.driver_id = VK_DRIVER_ID_MESA_TURNIP; honour = 1;
        assert(!hc_game_reason() && creates == 3 && asked == 1);   // empty cache round trip
    }
    if (mode == 6) assert(strstr(hc_game_reason(), "ignored"));
    if (mode >= 5) { assert(mode == 5 ? g_pc_map && g_pc_map_len == sizeof b : !g_pc_map); return 0; }   // kept mapped only when the driver says so
    assert(!g_pc_map);
    vka_pso_save(0);
    if (mode != 0) { assert(snapshots == 1); return 0; } // Cold starts still checkpoint immediately.
    assert(!snapshots);
    clock_ns += 2999999999ull; vka_pso_save(2); assert(!snapshots);
    clock_ns++; vka_pso_save(2); assert(snapshots == 1);
    clock_ns += 19999999999ull; vka_pso_save(0); assert(snapshots == 1);
    clock_ns++; vka_pso_save(0); assert(snapshots == 2);
    vka_pso_save(1); assert(snapshots == 3);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            src, binary = root / 'open.c', root / 'open'
            src.write_text(driver + opening + scheduling + cases)
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Werror', '-I', VK,
                            '-I', REPO / 'dm/third_party/vulkan-headers/include', src, '-pthread',
                            '-o', binary], check=True)
            for index, case in enumerate(('warm', 'new cache', 'driver rejects cached data',
                                          'bad header', 'missing library stamp', 'Turnip keeps the file by reference',
                                          'Turnip ignores the request', 'verified library update', 'unstamped shader list',
                                          'default cache path', 'forced sysmem cache path')):
                with self.subTest(case=case):
                    folder = root / str(index)
                    folder.mkdir()
                    subprocess.run([binary, str(index)], cwd=folder, check=True)

    def test_publication(self):
        text = (VK / 'vka_pso.c').read_text()
        save = text[text.index('static int save_now(void) {'):text.index('static void *saver_main(void *a) {')]
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            src, binary = root / 'driver.c', root / 'driver'
            src.write_text(DRIVER + save + CASES)
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Werror', '-I', VK,
                            src, '-o', binary], check=True)
            cases = ('healthy', 'loss before save', 'loss after query', 'loss after copy',
                     'driver loss on query', 'driver loss on copy', 'incomplete then success',
                     'three incomplete copies', 'loss during incomplete copy', 'identical cache preserves inode',
                     'empty copy', 'invalid header', 'another writer has the staging file',
                     'process death left a staging file', 'driver reports more bytes than fit',
                     'reservation fails', 'filesystem sync fails', 'device loss just before rename',
                     "the driver's cache has not grown")
            for fileback in (0, 1):
                for index, case in enumerate(cases):
                    if not fileback and index in (12, 13, 15, 16, 17):
                        continue
                    with self.subTest(fileback=fileback, case=case):
                        folder = root / f'{fileback}-{index}'
                        folder.mkdir()
                        subprocess.run([binary, str(index), str(fileback)], cwd=folder, check=True)


if __name__ == '__main__':
    unittest.main()
