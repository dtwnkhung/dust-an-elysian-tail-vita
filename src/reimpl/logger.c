#include "reimpl/logger.h"
#include "dust_sym.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <pthread.h>
#endif

#define DUST_LOG_BUF_CAP    (32 * 1024)
#define DUST_LOG_FLUSH_THR  (28 * 1024)
#define DUST_DEFAULT_LOG    "ux0:data/dust/dust_vita.log"

#ifdef __vita__
static SceUID g_log_fd = -1;
static SceKernelLwMutexWork g_log_mtx;
static int g_log_mtx_init = 0;
static char g_log_buf[DUST_LOG_BUF_CAP];
static size_t g_log_used = 0;
static uint64_t g_last_flush_us = 0;

static void flush_locked(void) {
    if (g_log_fd >= 0 && g_log_used > 0) {
        sceIoWrite(g_log_fd, g_log_buf, (SceSize)g_log_used);
        g_log_used = 0;
        g_last_flush_us = sceKernelGetProcessTimeWide();
    }
}
#else
static FILE *g_log_fp = NULL;
static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;
#endif

void dust_log_init(const char *path) {
    const char *log_path = (path && path[0]) ? path : DUST_DEFAULT_LOG;
#ifdef __vita__
    if (!g_log_mtx_init) {
        sceKernelCreateLwMutex(&g_log_mtx, "dust_log", 0, 0, NULL);
        g_log_mtx_init = 1;
    }
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/dust", 0777);
    sceKernelLockLwMutex(&g_log_mtx, 1, NULL);
    flush_locked();
    if (g_log_fd >= 0) {
        sceIoClose(g_log_fd);
        g_log_fd = -1;
    }
    sceIoRemove(log_path);
    g_log_fd = sceIoOpen(log_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    g_log_used = 0;
    g_last_flush_us = sceKernelGetProcessTimeWide();
    sceKernelUnlockLwMutex(&g_log_mtx, 1);
#else
    pthread_mutex_lock(&g_log_mtx);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    if (strncmp(log_path, "ux0:", 4) != 0) {
        g_log_fp = fopen(log_path, "w");
    }
    pthread_mutex_unlock(&g_log_mtx);
#endif
}

void dust_log_flush(void) {
#ifdef __vita__
    if (!g_log_mtx_init) return;
    sceKernelLockLwMutex(&g_log_mtx, 1, NULL);
    flush_locked();
    sceKernelUnlockLwMutex(&g_log_mtx, 1);
#else
    pthread_mutex_lock(&g_log_mtx);
    if (g_log_fp) fflush(g_log_fp);
    fflush(stderr);
    pthread_mutex_unlock(&g_log_mtx);
#endif
}

void dust_log_close(void) {
#ifdef __vita__
    if (g_log_mtx_init) sceKernelLockLwMutex(&g_log_mtx, 1, NULL);
    flush_locked();
    if (g_log_fd >= 0) {
        sceIoClose(g_log_fd);
        g_log_fd = -1;
    }
    if (g_log_mtx_init) sceKernelUnlockLwMutex(&g_log_mtx, 1);
#else
    pthread_mutex_lock(&g_log_mtx);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    pthread_mutex_unlock(&g_log_mtx);
#endif
}

void dust_log_vprintf(const char *tag, const char *fmt, va_list ap) {
    char msg[1536];
    char line[1664];

    vsnprintf(msg, sizeof(msg), fmt, ap);
    size_t mlen = strlen(msg);
    while (mlen > 0 && (msg[mlen - 1] == '\n' || msg[mlen - 1] == '\r')) {
        msg[--mlen] = '\0';
    }

    int n = snprintf(line, sizeof(line), "[DUST][%s] %s\n", tag ? tag : "I", msg);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(line)) n = (int)(sizeof(line) - 1);

#ifdef __vita__
    static uint32_t g_boot_lines = 0;
    int is_urgent = (tag && (tag[0] == 'E' || tag[0] == 'F' || tag[0] == 'W' || tag[0] == 'A'));
    if (g_log_mtx_init) sceKernelLockLwMutex(&g_log_mtx, 1, NULL);
    sceClibPrintf("%s", line);
    if (g_log_fd >= 0) {
        if (g_log_used + (size_t)n > DUST_LOG_BUF_CAP) {
            flush_locked();
        }
        if ((size_t)n <= DUST_LOG_BUF_CAP) {
            memcpy(g_log_buf + g_log_used, line, (size_t)n);
            g_log_used += (size_t)n;
        } else {
            sceIoWrite(g_log_fd, line, (SceSize)n);
        }
        uint64_t now = sceKernelGetProcessTimeWide();
        if (is_urgent || g_boot_lines < 256u || g_log_used >= DUST_LOG_FLUSH_THR ||
            (now > g_last_flush_us && (now - g_last_flush_us) >= 250000ULL)) {
            flush_locked();
        }
        if (g_boot_lines < 256u) g_boot_lines++;
    }
    if (g_log_mtx_init) sceKernelUnlockLwMutex(&g_log_mtx, 1);
#else
    pthread_mutex_lock(&g_log_mtx);
    fputs(line, stderr);
    if (g_log_fp) {
        fputs(line, g_log_fp);
        fflush(g_log_fp);
    }
    pthread_mutex_unlock(&g_log_mtx);
#endif
}

void dust_log_printf(const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    dust_log_vprintf(tag, fmt, ap);
    va_end(ap);
}

void dust_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    dust_log_vprintf("I", fmt, ap);
    va_end(ap);
}
