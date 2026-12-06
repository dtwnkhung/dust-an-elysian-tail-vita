/*
 * main.c — Dust: An Elysian Tail PS Vita Loader Entrypoint
 *
 * Boot sequence:
 *   1. Boost PS Vita clocks (444/222/222/166 MHz) & create ux0:data/dust dirs.
 *   2. Initialize logger, POSIX/VFS, Mach/SGen-GC shim, ObjC runtime,
 *      GLES2 (vitaGL), OpenAL, MFi Input, and AvPlayer Video.
 *   3. Initialize dyld symbol resolver from all 10 subsystem tables.
 *   4. Load ux0:data/dust/DAET_iOS.armv7 (fallback: ux0:data/dust/DAET_iOS).
 *   5. Run __DATA,__mod_init_func constructors.
 *   6. Spawn 4 MB-stack game thread and invoke LC_MAIN via dust_call_macho_main.
 */
#include "dust_sym.h"
#include "loader/macho_loader.h"
#include "loader/dyld_resolver.h"
#include "loader/abi_bridge.h"
#include "objc/objc_runtime.h"
#include "reimpl/logger.h"
#include "reimpl/mach_gc_shim.h"
#include "reimpl/mem_profiler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <kubridge.h>

/*
 * Balanced PS Vita memory budget (ATTRIBUTE2=12 = ~356 MB MAIN + 112 MB CDRAM + 26 MB PHYCONT):
 *   - Newlib heap:     20 MB (Mono malloc/ObjC/POSIX + 4 MB 2x2 downscale scratch; peak ~7.6 MB)
 *   - VitaGL LPDDR:    ~36 MB (ram_threshold=300 MB) + full 112 MB CDRAM
 *   - OpenAL PCM pool: 28 MB (holds all 355+ decoded sound buffers with zero newlib spill)
 *   - Mach-O image:    14.5 MB (RX __TEXT + RW __DATA)
 *   - Mono SGen GC:    216 MB single contiguous 16 KB-unit RWX arena (>=8 MB top-down LOS!)
 *   - OS/fallback:     ~38 MB free LPDDR headroom + 26 MB PHYCONT for SceAvPlayer
 */
int _newlib_heap_size_user = 20 * 1024 * 1024;

/* Fast ARM/NEON sceClib wrappers (adopted from Flycast Vita) */
void *__wrap_memcpy(void *dst, const void *src, size_t num) {
    return sceClibMemcpy(dst, src, num);
}
void *__wrap_memset(void *ptr, int value, size_t num) {
    return sceClibMemset(ptr, value, num);
}
#endif

#define DUST_DATA_ROOT "ux0:data/dust"
#define DUST_SAVE_ROOT "ux0:data/dust/save"
#define DUST_BIN_THIN  "ux0:data/dust/DAET_iOS.armv7"
#define DUST_BIN_FAT   "ux0:data/dust/DAET_iOS"

static dust_macho_t g_macho;

static int file_exists(const char *path) {
#ifdef __vita__
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
#else
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    fclose(fp);
    return 1;
#endif
}

static int run_macho_entry(void) {
    if (!g_macho.entry_addr) {
        dust_log("[main] FATAL: LC_MAIN entry_addr is NULL\n");
        dust_log_flush();
        return -1;
    }

    int init_rc = dust_macho_run_initializers(&g_macho);
    dust_log("[main] Ran %d __mod_init_func initializers\n", init_rc);
    dust_log_flush();

    /* Pass colon-free virtual POSIX paths (/app, /save, /tmp) so Mono's ':'-delimited
     * MONO_PATH never splits 'ux0:data/dust' into bogus 'ux0' + 'data/dust' entries.
     * NOTE: Do NOT set MONO_ENABLE_COOP=1 — DAET_iOS AOT modules were compiled
     * without cooperative safepoints ("not compiled with safepoints"). */
    char *argv[] = { "/app/DAET_iOS.armv7", NULL };
    char *envp[] = {
        "HOME=/save",
        "TMPDIR=/tmp",
        "MONO_GC_PARAMS=soft-heap-limit=96m",
        NULL
    };
    setenv("HOME", "/save", 1);
    setenv("TMPDIR", "/tmp", 1);
    setenv("MONO_GC_PARAMS", "soft-heap-limit=96m", 1);
    char *apple[] = {
        "executable_path=/app/DAET_iOS.armv7",
        NULL
    };

    dust_log("[main] Entering DAET_iOS LC_MAIN @ %p...\n", g_macho.entry_addr);
    dust_log_flush();

    int rc = dust_call_macho_main(g_macho.entry_addr, 1, argv, envp, apple);
    dust_log("[main] DAET_iOS LC_MAIN exited with code %d\n", rc);
    dust_log_flush();
    return rc;
}

#ifdef __vita__
static int game_thread_entry(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    /* Register this 4 MB game thread with exact Vita SceKernelThreadInfo stack bounds */
    dust_mach_gc_register_current_thread(NULL, 0);
    return run_macho_entry();
}
#endif

int main(void) {
#ifdef __vita__
    /* Maximize safe PS Vita clocks (444/222/222/166 MHz) */
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DUST_DATA_ROOT, 0777);
    sceIoMkdir(DUST_SAVE_ROOT, 0777);
    sceIoMkdir(DUST_DATA_ROOT "/tmp", 0777);
#endif

    dust_log_init(DUST_DATA_ROOT "/dust_vita.log");
    dust_mem_profiler_init();
    dust_log("=== Dust: An Elysian Tail PS Vita Loader ===\n");
    dust_mem_log_snapshot("boot");

    /* Initialize runtime subsystems */
    if (dust_posix_init(DUST_DATA_ROOT, DUST_SAVE_ROOT) < 0) {
        dust_log("[main] WARN: dust_posix_init failed\n");
    }
    if (dust_mach_gc_init() < 0) {
        dust_log("[main] WARN: dust_mach_gc_init failed\n");
    }
    if (dust_objc_init() < 0) {
        dust_log("[main] WARN: dust_objc_init failed\n");
    }
    if (dust_gles2_init() < 0) {
        dust_log("[main] ERROR: dust_gles2_init failed\n");
    }
    if (dust_openal_init() < 0) {
        dust_log("[main] WARN: dust_openal_init failed\n");
    }
    if (dust_input_init() < 0) {
        dust_log("[main] WARN: dust_input_init failed\n");
    }
    if (dust_video_init() < 0) {
        dust_log("[main] WARN: dust_video_init failed\n");
    }
    dust_mem_log_snapshot("post_subsystems");

    /* Populate dyld symbol resolver from all 10 subsystem tables */
    if (dust_resolver_init() < 0) {
        dust_log("[main] FATAL: dust_resolver_init failed\n");
        goto shutdown;
    }

    /* Select binary path (.armv7 thin slice preferred, fallback to fat DAET_iOS) */
    const char *bin_path = file_exists(DUST_BIN_THIN) ? DUST_BIN_THIN : DUST_BIN_FAT;
    dust_log("[main] Loading Mach-O binary: %s\n", bin_path);
    dust_log_flush();

    int lrc = dust_macho_load(bin_path, &g_macho);
    if (lrc < 0) {
        dust_log("[main] FATAL: dust_macho_load(%s) failed: %d\n", bin_path, lrc);
        dust_log_flush();
        goto shutdown;
    }
    dust_mem_log_snapshot("post_macho_load");

    /* Realize statically compiled ARMv7 ObjC2 classes/selrefs/classrefs BEFORE mod_init/LC_MAIN */
    dust_objc_realize_macho(&g_macho);

    if (dust_resolver_unresolved_count() > 0) {
        dust_log("[main] Unresolved symbols (%u unique) routed to logged stubs:\n",
                 (unsigned)dust_resolver_unresolved_count());
        size_t limit = dust_resolver_unresolved_count();
        if (limit > 32) limit = 32;
        for (size_t i = 0; i < limit; i++) {
            dust_log("[main]   unresolved[%u]: %s\n", (unsigned)i, dust_resolver_unresolved_name(i));
        }
        dust_log_flush();
    }

#ifdef __vita__
    /* Pin main game + vitaGL thread exclusively to Core 0 (USER_0) at high priority
     * so audio (Core 1) and Mono loading/GC workers (Cores 1-2) never preempt rendering. */
    SceUID thid = sceKernelCreateThread("dust_game_main",
                                        game_thread_entry,
                                        0x68,
                                        4 * 1024 * 1024,
                                        0,
                                        SCE_KERNEL_CPU_MASK_USER_0,
                                        NULL);
    if (thid >= 0) {
        dust_log("[main] CPU layout: game/GL=USER_0(prio=0x68), audio=USER_1(prio=0x60), mono_workers=USER_1|2\n");
        sceKernelStartThread(thid, 0, NULL);
        int exit_status = 0;
        sceKernelWaitThreadEnd(thid, &exit_status, NULL);
        sceKernelDeleteThread(thid);
    } else {
        dust_log("[main] WARN: sceKernelCreateThread failed (0x%08x), running inline\n",
                 (unsigned)thid);
        run_macho_entry();
    }
#else
    run_macho_entry();
#endif

shutdown:
    dust_macho_unload(&g_macho);
    dust_resolver_shutdown();
    dust_video_shutdown();
    dust_openal_shutdown();
    dust_log_flush();
    dust_log_close();

#ifdef __vita__
    sceKernelExitProcess(0);
#endif
    return 0;
}
