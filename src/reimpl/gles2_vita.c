/*
 * gles2_vita.c — OpenGL ES 2.0 -> vitaGL shim for Dust: An Elysian Tail (PS Vita)
 *
 * Exports all 91 GLES2 symbols imported by DAET_iOS (armv7), including:
 * - DUST_SOFTFP (__attribute__((pcs("aapcs")))) wrappers for all float-taking APIs
 * - *OES FBO/RBO aliases (glBindFramebufferOES, glGenRenderbuffersOES, etc.)
 * - Renderbuffer parameter tracking for CAEAGLLayer / MonoGame backbuffer queries
 * - Lightweight glShaderSource CRLF / GLSL ES 2.0 sanitizer for MonoGame MGFX shaders
 * - PVRTC 4bpp/2bpp pass-through to vitaGL hardware SGX543 decoder
 * - Clean #ifndef __vita__ host stub mode for macOS/Linux unit tests
 */

#include "reimpl/gles2_vita.h"
#include "reimpl/logger.h"
#include "reimpl/mach_gc_shim.h"
#include "reimpl/mem_profiler.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#ifdef __vita__
#include <arm_neon.h>
#include <vitaGL.h>
#include <psp2/gxm.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#else
/* Minimal GLES2 typedefs and constants for host compilation / unit testing */
typedef uint32_t GLenum;
typedef uint8_t  GLboolean;
typedef uint32_t GLbitfield;
typedef int8_t   GLbyte;
typedef int16_t  GLshort;
typedef int32_t  GLint;
typedef int32_t  GLsizei;
typedef uint8_t  GLubyte;
typedef uint16_t GLushort;
typedef uint32_t GLuint;
typedef float    GLfloat;
typedef float    GLclampf;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;
typedef char     GLchar;
typedef void     GLvoid;

#define GL_FALSE 0
#define GL_TRUE  1
#define GL_NO_ERROR 0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_VENDOR     0x1F00
#define GL_RENDERER   0x1F01
#define GL_VERSION    0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_RENDERBUFFER 0x8D41
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS    0x8B82
#define GL_INFO_LOG_LENGTH 0x8B84
#endif

/* GLES2 constants that may not be defined in vitaGL.h */
#ifndef GL_RENDERBUFFER_WIDTH
#define GL_RENDERBUFFER_WIDTH           0x8D42
#endif
#ifndef GL_RENDERBUFFER_HEIGHT
#define GL_RENDERBUFFER_HEIGHT          0x8D43
#endif
#ifndef GL_RENDERBUFFER_INTERNAL_FORMAT
#define GL_RENDERBUFFER_INTERNAL_FORMAT 0x8D44
#endif
#ifndef GL_RENDERBUFFER_RED_SIZE
#define GL_RENDERBUFFER_RED_SIZE        0x8D50
#endif
#ifndef GL_RENDERBUFFER_GREEN_SIZE
#define GL_RENDERBUFFER_GREEN_SIZE      0x8D51
#endif
#ifndef GL_RENDERBUFFER_BLUE_SIZE
#define GL_RENDERBUFFER_BLUE_SIZE       0x8D52
#endif
#ifndef GL_RENDERBUFFER_ALPHA_SIZE
#define GL_RENDERBUFFER_ALPHA_SIZE      0x8D53
#endif
#ifndef GL_RENDERBUFFER_DEPTH_SIZE
#define GL_RENDERBUFFER_DEPTH_SIZE      0x8D54
#endif
#ifndef GL_RENDERBUFFER_STENCIL_SIZE
#define GL_RENDERBUFFER_STENCIL_SIZE    0x8D55
#endif
#ifndef GL_RGBA8_OES
#define GL_RGBA8_OES                    0x8058
#endif
#ifndef GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG
#define GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG  0x8C00
#endif
#ifndef GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG
#define GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG  0x8C01
#endif
#ifndef GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG
#define GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG 0x8C02
#endif
#ifndef GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG
#define GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG 0x8C03
#endif

#define DUST_SHADER_CACHE_DIR "ux0:data/dust/shader_cache"
#define MAX_TRACKED_RBOS 64

typedef struct {
    GLuint  id;
    GLsizei width;
    GLsizei height;
    GLenum  internal_format;
} dust_rbo_info_t;

static int             g_gles2_inited = 0;
static uint32_t        g_swap_count   = 0;
static uint32_t        g_frame_draws  = 0;
static int             g_trace_arm    = 0;
static int             g_trace_active = 0;
static uint32_t        g_trace_lines  = 0;
static GLuint          g_cur_prog     = 0;
static GLenum          g_tr_srgb = 0, g_tr_drgb = 0, g_tr_sa = 0, g_tr_da = 0;
static GLenum          g_tr_eq_rgb = 0, g_tr_eq_a = 0;
static int             g_tr_blend_en = 0;
static const void     *g_tr_vptr[4] = {0};
static GLsizei         g_tr_vstride[4] = {0};
static char            g_pending_shot[256];
static GLuint          g_bound_rbo    = 0;
static GLuint          g_bound_fbo    = 0;
static GLuint          g_eagl_color_rbo = 0;
static GLuint          g_eagl_screen_fbo = 0;
static dust_rbo_info_t g_rbos[MAX_TRACKED_RBOS];

/*
 * Two-context EAGLSharegroup multiplexer for single-context vitaGL:
 * MonoGame iOS's LoadingThread uploads textures/shaders/FBOs from a background
 * thread via BackgroundContext (EAGLSharegroup) while MainThread renders at
 * 60 FPS. vitaGL is NOT thread-safe and has a single global GXM context, so
 * concurrent calls corrupt texture_units[], active_write_fb, and sceGxm scene
 * state (causing SCE_GXM_ERROR_WITHIN_SCENE and SGX543 EUR_CR_BIF_FAULT 0x0).
 *
 * We serialize all GL calls through a recursive LwMutex (GC-STW safepoint safe)
 * and shadow per-context bindings (main=0, bg=1), swapping vitaGL's active
 * texture/buffer/RBO/FBO bindings transparently whenever ownership flips.
 */
#define DUST_GL_MAX_TEX_UNITS 8u

typedef struct {
    GLenum active_tex;
    GLuint bound_tex_2d[DUST_GL_MAX_TEX_UNITS];
    GLuint bound_fbo;
    GLuint bound_rbo;
    GLuint bound_array_buf;
    GLuint bound_elem_buf;
} dust_gl_ctx_t;

static dust_gl_ctx_t g_gl_ctx[2];
static int           g_gl_owner     = 0; /* 0 = main, 1 = bg */
static int           g_gl_fbo_owner = 0; /* 0 = main, 1 = bg */
static int           g_gl_depth     = 0;

/* Redundant GL state filter for the main rendering context */
typedef struct {
    uint8_t   prog_valid;
    GLuint    prog;
    uint8_t   blend_func_valid;
    GLenum    srgb, drgb, sa, da;
    uint8_t   blend_eq_valid;
    GLenum    eq_rgb, eq_a;
    uint8_t   cap_valid; /* bitmask for 5 tracked caps */
    uint8_t   cap_state;
    uint8_t   cmask_valid;
    GLboolean cm_r, cm_g, cm_b, cm_a;
    uint8_t   dmask_valid;
    GLboolean dmask;
    uint8_t   dfunc_valid;
    GLenum    dfunc;
    uint8_t   vp_valid;
    uint8_t   vp_dirty;
    GLint     vp_x, vp_y;
    GLsizei   vp_w, vp_h;
    uint8_t   sc_valid;
    uint8_t   sc_dirty;
    GLint     sc_x, sc_y;
    GLsizei   sc_w, sc_h;
} dust_gl_state_cache_t;

static dust_gl_state_cache_t g_gl_cache;
static GLuint g_hw_bound_fbo = 0;

#ifdef __vita__
static SceKernelLwMutexWork g_gl_mtx;
static int           g_gl_mtx_init      = 0;
static SceUID        g_gl_main_tid      = -1;
static uintptr_t     g_gl_main_stack_lo = 0;
static uintptr_t     g_gl_main_stack_sz = 0;
#endif

static void gl_ctx_reset(void) {
    for (int c = 0; c < 2; c++) {
        memset(&g_gl_ctx[c], 0, sizeof(g_gl_ctx[c]));
        g_gl_ctx[c].active_tex = 0x84C0u; /* GL_TEXTURE0 */
    }
    memset(&g_gl_cache, 0, sizeof(g_gl_cache));
    g_hw_bound_fbo = 0;
    g_gl_owner = 0;
    g_gl_fbo_owner = 0;
    g_gl_depth = 0;
}

#ifdef __vita__
static void gl_capture_main_thread(void) {
    if (g_gl_main_tid >= 0) return;
    g_gl_main_tid = sceKernelGetThreadId();
    SceKernelThreadInfo ti;
    memset(&ti, 0, sizeof(ti));
    ti.size = sizeof(ti);
    if (sceKernelGetThreadInfo(g_gl_main_tid, &ti) >= 0 && ti.stack && ti.stackSize > 0) {
        uintptr_t sp = (uintptr_t)&ti;
        uintptr_t s  = (uintptr_t)ti.stack;
        uintptr_t sz = (uintptr_t)ti.stackSize;
        if (sp >= s && (sp - s) < sz) {
            g_gl_main_stack_lo = s;
            g_gl_main_stack_sz = sz;
        } else if (sp <= s && (s - sp) < sz) {
            g_gl_main_stack_lo = s - sz;
            g_gl_main_stack_sz = sz;
        }
        dust_log("[GLES2] Main GL thread tid=0x%x stack=[0x%08x..0x%08x) (%u KB)",
                 (unsigned)g_gl_main_tid,
                 (unsigned)g_gl_main_stack_lo,
                 (unsigned)(g_gl_main_stack_lo + g_gl_main_stack_sz),
                 (unsigned)(g_gl_main_stack_sz / 1024u));
    }
}
#endif

static inline int gl_is_bg_thread(void) {
#ifdef __vita__
    if (g_gl_main_tid < 0) return 0;
    if (g_gl_main_stack_sz != 0) {
        volatile int stack_probe;
        uintptr_t sp = (uintptr_t)&stack_probe;
        return ((sp - g_gl_main_stack_lo) >= g_gl_main_stack_sz) ? 1 : 0;
    }
    return (sceKernelGetThreadId() != g_gl_main_tid) ? 1 : 0;
#else
    return 0;
#endif
}

static inline int gl_cap_bit(GLenum cap) {
    switch (cap) {
        case 0x0BE2u: return 0; /* GL_BLEND */
        case 0x0B71u: return 1; /* GL_DEPTH_TEST */
        case 0x0B44u: return 2; /* GL_CULL_FACE */
        case 0x0C11u: return 3; /* GL_SCISSOR_TEST */
        case 0x0B90u: return 4; /* GL_STENCIL_TEST */
        default:      return -1;
    }
}

static inline dust_gl_ctx_t *gl_cur_ctx(void) {
    return &g_gl_ctx[gl_is_bg_thread()];
}

static inline GLuint gl_real_fbo_id(GLuint fbo) {
    return (g_eagl_screen_fbo != 0 && fbo == g_eagl_screen_fbo) ? 0u : fbo;
}

static int gl_lock_ctx(int need_fbo) {
#ifdef __vita__
    if (g_gl_mtx_init) {
        if (sceKernelTryLockLwMutex(&g_gl_mtx, 1) < 0) {
            void *tok = dust_mach_gc_enter_blocking(0);
            sceKernelLockLwMutex(&g_gl_mtx, 1, NULL);
            dust_mach_gc_leave_blocking(tok);
        }
    }
    int is_bg = gl_is_bg_thread();
    if (g_gl_depth == 0 && g_gles2_inited) {
        if (is_bg) {
            static uint32_t s_bg_log = 0;
            if (s_bg_log < 8u) {
                s_bg_log++;
                dust_log("[GLES2] Serialized BG-thread GL call #%u (tid=0x%x need_fbo=%d)",
                         (unsigned)s_bg_log, (unsigned)sceKernelGetThreadId(), need_fbo);
            }
        }
        if (is_bg != g_gl_owner) {
            dust_gl_ctx_t *prev = &g_gl_ctx[g_gl_owner];
            dust_gl_ctx_t *want = &g_gl_ctx[is_bg];
            if (prev->bound_array_buf != want->bound_array_buf) {
                glBindBuffer(0x8892u /* GL_ARRAY_BUFFER */, want->bound_array_buf);
            }
            if (prev->bound_elem_buf != want->bound_elem_buf) {
                glBindBuffer(0x8893u /* GL_ELEMENT_ARRAY_BUFFER */, want->bound_elem_buf);
            }
            if (prev->bound_rbo != want->bound_rbo) {
                glBindRenderbuffer(0x8D41u /* GL_RENDERBUFFER */, want->bound_rbo);
            }
            GLenum cur_unit = prev->active_tex;
            for (uint32_t u = 0; u < DUST_GL_MAX_TEX_UNITS; u++) {
                if (prev->bound_tex_2d[u] != want->bound_tex_2d[u]) {
                    GLenum unit_enum = 0x84C0u + u;
                    if (cur_unit != unit_enum) {
                        glActiveTexture(unit_enum);
                        cur_unit = unit_enum;
                    }
                    glBindTexture(0x0DE1u /* GL_TEXTURE_2D */, want->bound_tex_2d[u]);
                }
            }
            if (cur_unit != want->active_tex) {
                glActiveTexture(want->active_tex);
            }
            g_gl_owner = is_bg;
        }
        if (need_fbo) {
            dust_gl_ctx_t *want = &g_gl_ctx[is_bg];
            GLuint want_real = gl_real_fbo_id(want->bound_fbo);
            if (want_real != g_hw_bound_fbo || is_bg != g_gl_fbo_owner) {
                if (want_real != g_hw_bound_fbo) {
                    glBindFramebuffer(0x8D40u /* GL_FRAMEBUFFER */, want_real);
                    g_hw_bound_fbo = want_real;
                    if (g_gl_cache.vp_valid) g_gl_cache.vp_dirty = 1;
                    if (g_gl_cache.sc_valid) g_gl_cache.sc_dirty = 1;
                }
                g_gl_fbo_owner = is_bg;
            }
            if (!is_bg) {
                if (g_gl_cache.vp_valid && g_gl_cache.vp_dirty) {
                    glViewport(g_gl_cache.vp_x, g_gl_cache.vp_y, g_gl_cache.vp_w, g_gl_cache.vp_h);
                    g_gl_cache.vp_dirty = 0;
                }
                if (g_gl_cache.sc_valid && g_gl_cache.sc_dirty) {
                    glScissor(g_gl_cache.sc_x, g_gl_cache.sc_y, g_gl_cache.sc_w, g_gl_cache.sc_h);
                    g_gl_cache.sc_dirty = 0;
                }
            }
        }
    }
    g_gl_depth++;
    return is_bg;
#else
    (void)need_fbo;
    return 0;
#endif
}

static inline void gl_unlock_ctx(void) {
#ifdef __vita__
    if (g_gl_depth > 0) g_gl_depth--;
    if (g_gl_mtx_init) {
        sceKernelUnlockLwMutex(&g_gl_mtx, 1);
    }
#endif
}

#ifndef __vita__
static GLuint g_host_next_id = 1;
#endif

static dust_rbo_info_t *find_or_alloc_rbo(GLuint id, int create) {
    int free_idx = -1;
    for (int i = 0; i < MAX_TRACKED_RBOS; i++) {
        if (g_rbos[i].id == id && id != 0) {
            return &g_rbos[i];
        }
        if (g_rbos[i].id == 0 && free_idx < 0) {
            free_idx = i;
        }
    }
    if (create && id != 0 && free_idx >= 0) {
        g_rbos[free_idx].id = id;
        g_rbos[free_idx].width = DUST_SCREEN_W;
        g_rbos[free_idx].height = DUST_SCREEN_H;
        g_rbos[free_idx].internal_format = GL_RGBA8_OES;
        return &g_rbos[free_idx];
    }
    return NULL;
}

static void forget_rbo(GLuint id) {
    if (id == 0) return;
    for (int i = 0; i < MAX_TRACKED_RBOS; i++) {
        if (g_rbos[i].id == id) {
            memset(&g_rbos[i], 0, sizeof(g_rbos[i]));
            break;
        }
    }
    if (g_bound_rbo == id) {
        g_bound_rbo = 0;
    }
}

/* ============================================================================
 * Lifecycle hooks
 * ============================================================================ */

int dust_gles2_init(void) {
    if (g_gles2_inited) {
        return 0;
    }
    memset(g_rbos, 0, sizeof(g_rbos));
    g_bound_rbo = 0;
    g_bound_fbo = 0;
    g_eagl_color_rbo = 0;
    g_eagl_screen_fbo = 0;
    g_swap_count = 0;
    gl_ctx_reset();

#ifdef __vita__
    if (!g_gl_mtx_init) {
        sceKernelCreateLwMutex(&g_gl_mtx, "dust_gl_mtx",
                               SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
        g_gl_mtx_init = 1;
    }
    g_gl_main_tid = -1;
    g_gl_main_stack_lo = 0;
    g_gl_main_stack_sz = 0;
    SceIoStat st;
    if (sceIoGetstat("ur0:data/libshacccg.suprx", &st) < 0) {
        dust_log("[GLES2] WARNING: ur0:data/libshacccg.suprx not found; GLSL runtime compile will fail!");
    }
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/dust", 0777);
    sceIoMkdir(DUST_SHADER_CACHE_DIR, 0777);

    vglSetSemanticBindingMode(VGL_MODE_POSTPONED);
    /* Triple buffering avoids hard 60->30->20 FPS VSync cliff on 17-20ms frames (costs only 2 MB VRAM) */
    vglUseTripleBuffering(GL_TRUE);
    /* Keep PHYCONT (26 MB) free for SceAvPlayer instead of letting VitaGL claim it */
    vglUseExtraMem(GL_FALSE);
    vglUseCachedMem(GL_TRUE);
    /* Keep USSE shader binaries in VRAM and vitaGL GC thread off Core 0 */
    vglUseVramForUSSE(GL_TRUE);
    vglSetupGarbageCollector(127, SCE_KERNEL_CPU_MASK_USER_2);
    vglSetParamBufferSize(6 * 1024 * 1024);
    /* Cut default 32 MB circular pool to 12 MB -> reclaims 20 MB for textures/RAM */
    vglSetCircularPoolSize(12 * 1024 * 1024);
    vglSetupRuntimeShaderCompiler(SHARK_OPT_FAST, GL_TRUE, GL_TRUE, GL_TRUE);
    vglSetShaderCachePath(DUST_SHADER_CACHE_DIR);

    /*
     * IMPORTANT: The threshold parameters of vglInitWithCustomThreshold are the
     * amounts of memory to LEAVE FREE for the app/OS (NOT what VitaGL takes!).
     * On boot with 276 MB free LPDDR + 112 MB CDRAM + 26 MB PHYCONT:
     *   - ram_threshold = 248 MB gives VitaGL ~28 MB LPDDR + full 112 MB CDRAM
     *     (140 MB GPU pool — Dust uses ~20-35 MB of textures/FBOs in CDRAM).
     *   - phycont_threshold = 26 MB leaves ALL 26 MB PHYCONT free for SceAvPlayer
     *     H.264 cutscene decoding (Content/video/cutscene_*.mp4).
     *   - Leaves ~248 MB LPDDR free for OpenAL (16 MB) + Mach-O (14.5 MB) +
     *     Mono SGen GC single-arena (128 MB) + ~89 MB free headroom!
     */
    vglInitWithCustomThreshold(
        0,
        DUST_SCREEN_W,
        DUST_SCREEN_H,
        300 * 1024 * 1024,
        0,
        26 * 1024 * 1024,
        0,
        SCE_GXM_MULTISAMPLE_NONE
    );

    const char *vendor   = (const char *)glGetString(GL_VENDOR);
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *version  = (const char *)glGetString(GL_VERSION);
    dust_log("[GLES2] vitaGL initialized (%dx%d): vendor=%s renderer=%s version=%s",
             DUST_SCREEN_W, DUST_SCREEN_H,
             vendor ? vendor : "(null)",
             renderer ? renderer : "(null)",
             version ? version : "(null)");
#else
    dust_log("[GLES2] Host stub initialized (%dx%d)", DUST_SCREEN_W, DUST_SCREEN_H);
#endif

    g_gles2_inited = 1;
    return 0;
}

void dust_gles2_eagl_attach_screen_rbo(void) {
#ifdef __vita__
    gl_capture_main_thread();
#endif
    gl_lock_ctx(1);
    g_eagl_color_rbo = g_gl_ctx[0].bound_rbo ? g_gl_ctx[0].bound_rbo : g_bound_rbo;
    if (g_eagl_color_rbo != 0) {
        dust_rbo_info_t *info = find_or_alloc_rbo(g_eagl_color_rbo, 1);
        if (info) {
            /* Report 848x480 virtual backbuffer matching UIScreen.bounds so Dust's
             * finalScale == 1.0; screen FBO 0 viewport stretches to native 960x544. */
            info->width = 848;
            info->height = 480;
            info->internal_format = GL_RGBA8_OES;
        }
    }
    gl_unlock_ctx();
    dust_log("[GLES2] EAGL renderbufferStorage:fromDrawable: color RBO=%u (848x480 -> 960x544)",
             (unsigned)g_eagl_color_rbo);
}

void dust_gles2_request_screenshot(const char *path) {
    if (!path || !path[0]) return;
    strncpy(g_pending_shot, path, sizeof(g_pending_shot) - 1);
    g_pending_shot[sizeof(g_pending_shot) - 1] = '\0';
}

void dust_gles2_request_trace(void) {
    g_trace_arm = 1;
}

#ifdef __vita__
static void write_shot_bmp_locked(const char *path) {
    const int sw = DUST_SCREEN_W;
    const int sh = DUST_SCREEN_H;
    const int dw = sw / 2; /* 480 */
    const int dh = sh / 2; /* 272 */
    uint8_t *rgba = (uint8_t *)malloc((size_t)sw * (size_t)sh * 4u);
    uint8_t *bgr  = (uint8_t *)malloc((size_t)dw * (size_t)dh * 3u);
    if (!rgba || !bgr) {
        free(rgba);
        free(bgr);
        dust_log("[SHOT] OOM capturing %s", path);
        return;
    }
    glBindFramebuffer(0x8D40u /* GL_FRAMEBUFFER */, 0);
    glReadPixels(0, 0, sw, sh, 0x1908u /* GL_RGBA */, 0x1401u /* GL_UNSIGNED_BYTE */, rgba);
    /* Restore bound FBO */
    GLuint restore_fbo = gl_real_fbo_id(g_gl_ctx[0].bound_fbo);
    glBindFramebuffer(0x8D40u, restore_fbo);
    g_hw_bound_fbo = restore_fbo;

    /* Downsample 2x2 into bottom-up BGR24 (standard BMP order; GL readback is bottom-up) */
    for (int y = 0; y < dh; y++) {
        const uint8_t *src_row = rgba + (size_t)(y * 2) * (size_t)sw * 4u;
        uint8_t *dst_row = bgr + (size_t)y * (size_t)dw * 3u;
        for (int x = 0; x < dw; x++) {
            const uint8_t *p = src_row + (size_t)(x * 2) * 4u;
            dst_row[x * 3 + 0] = p[2]; /* B */
            dst_row[x * 3 + 1] = p[1]; /* G */
            dst_row[x * 3 + 2] = p[0]; /* R */
        }
    }
    uint32_t img_sz = (uint32_t)dw * (uint32_t)dh * 3u;
    uint32_t file_sz = 54u + img_sz;
    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = (uint8_t)(file_sz & 0xFFu);
    hdr[3] = (uint8_t)((file_sz >> 8) & 0xFFu);
    hdr[4] = (uint8_t)((file_sz >> 16) & 0xFFu);
    hdr[5] = (uint8_t)((file_sz >> 24) & 0xFFu);
    hdr[10] = 54;
    hdr[14] = 40;
    hdr[18] = (uint8_t)(dw & 0xFF); hdr[19] = (uint8_t)((dw >> 8) & 0xFF);
    hdr[22] = (uint8_t)(dh & 0xFF); hdr[23] = (uint8_t)((dh >> 8) & 0xFF);
    hdr[26] = 1;
    hdr[28] = 24;

    sceIoMkdir("ux0:data/dust/shots", 0777);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        sceIoWrite(fd, hdr, sizeof(hdr));
        sceIoWrite(fd, bgr, img_sz);
        sceIoClose(fd);
        dust_log("[SHOT] Saved %dx%d BMP -> %s (frame=%u)", dw, dh, path, (unsigned)g_swap_count);
    } else {
        dust_log("[SHOT] Failed to open %s (0x%08x)", path, (unsigned)fd);
    }
    free(rgba);
    free(bgr);
}
#endif

void dust_gles2_swap_buffers(void) {
    if (!g_gles2_inited) {
        return;
    }
#ifdef __vita__
    gl_capture_main_thread();
#endif
    g_swap_count++;
    uint32_t draws = g_frame_draws;
    g_frame_draws = 0;
#ifdef __vita__
    gl_lock_ctx(1);
    if (g_pending_shot[0] != '\0') {
        char path_copy[256];
        strncpy(path_copy, g_pending_shot, sizeof(path_copy) - 1);
        path_copy[sizeof(path_copy) - 1] = '\0';
        g_pending_shot[0] = '\0';
        write_shot_bmp_locked(path_copy);
    }
    vglSwapBuffers(GL_FALSE);
    if (g_trace_active) {
        dust_log("[GLTRACE] === END frame=%u draws=%u ===", (unsigned)g_swap_count, (unsigned)draws);
        g_trace_active = 0;
        dust_log_flush();
    }
    if (g_trace_arm) {
        g_trace_arm = 0;
        g_trace_active = 1;
        g_trace_lines = 0;
        dust_log("[GLTRACE] === BEGIN frame=%u bound_fbo=%u screen_fbo=%u prog=%u ===",
                 (unsigned)(g_swap_count + 1), (unsigned)g_gl_ctx[0].bound_fbo,
                 (unsigned)g_eagl_screen_fbo, (unsigned)g_cur_prog);
    }
    gl_unlock_ctx();
#endif
    dust_mem_on_frame_swap(draws);
}

int dust_gles2_is_initialized(void) {
    return g_gles2_inited;
}

uint32_t dust_gles2_get_swap_count(void) {
    return g_swap_count;
}

/* ============================================================================
 * Softfp wrappers (CRITICAL: iOS armv7 passes floats in r0-r3, VitaSDK uses s0-s3)
 * ============================================================================ */

static DUST_SOFTFP void shim_glBlendColor(GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha) {
    static int s_logged = 0;
    if (!s_logged || (g_trace_active && g_trace_lines < 400u)) {
        s_logged = 1;
        if (g_trace_active) g_trace_lines++;
        dust_log("[GLES2] glBlendColor(%.3f, %.3f, %.3f, %.3f) no-op on vitaGL/SGX543",
                 (double)red, (double)green, (double)blue, (double)alpha);
    }
}

static DUST_SOFTFP void shim_glClearColor(GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha) {
#ifdef __vita__
    gl_lock_ctx(0);
    glClearColor(red, green, blue, alpha);
    gl_unlock_ctx();
#else
    (void)red; (void)green; (void)blue; (void)alpha;
#endif
}

static DUST_SOFTFP void shim_glClearDepthf(GLclampf depth) {
#ifdef __vita__
    gl_lock_ctx(0);
    glClearDepthf(depth);
    gl_unlock_ctx();
#else
    (void)depth;
#endif
}

static DUST_SOFTFP void shim_glDepthRangef(GLclampf zNear, GLclampf zFar) {
#ifdef __vita__
    gl_lock_ctx(0);
    glDepthRangef(zNear, zFar);
    gl_unlock_ctx();
#else
    (void)zNear; (void)zFar;
#endif
}

static DUST_SOFTFP void shim_glPolygonOffset(GLfloat factor, GLfloat units) {
#ifdef __vita__
    gl_lock_ctx(0);
    glPolygonOffset(factor, units);
    gl_unlock_ctx();
#else
    (void)factor; (void)units;
#endif
}

static DUST_SOFTFP void shim_glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
#ifdef __vita__
    gl_lock_ctx(0);
    glTexParameterf(target, pname, param);
    gl_unlock_ctx();
#else
    (void)target; (void)pname; (void)param;
#endif
}

/* ============================================================================
 * Custom / compatibility GLES2 shims
 * ============================================================================ */

/*
 * Sanitize MonoGame 3.4 MGFX GLSL ES 2.0 shaders (bloom, blur, filter, mask,
 * negative, pause, refract) before passing to vitaGL/vitaShaRK:
 * - Concatenate multi-chunk sources respecting lengths[]
 * - Normalize CRLF (\r\n) to LF (\n) so preprocessor #define macros never choke
 * - Rename MojoShader vs_uniforms_* / ps_uniforms_* identifiers to vs_ubuf_* / ps_ubuf_*
 *   and append a dummy trailing function so vitaGL's glsl_handle_ubos() never
 *   matches the "uniform" substring inside main() or passes NULL to strchr(s1, '}').
 */
static void shim_glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    if (count <= 0 || !string) {
        return;
    }

    size_t total = 0;
    for (GLsizei i = 0; i < count; i++) {
        if (!string[i]) continue;
        size_t len = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
        total += len;
    }

    static const char kUboGuard[] = "\nvoid _dust_ubo_guard(void) {}\n";
    char *buf = (char *)malloc(total + sizeof(kUboGuard) + 1);
    if (!buf) {
#ifdef __vita__
        glShaderSource(shader, count, string, length);
#endif
        return;
    }

    size_t out_pos = 0;
    for (GLsizei i = 0; i < count; i++) {
        if (!string[i]) continue;
        size_t len = (length && length[i] >= 0) ? (size_t)length[i] : strlen(string[i]);
        const char *src = string[i];
        for (size_t j = 0; j < len; j++) {
            if (src[j] != '\r') {
                buf[out_pos++] = src[j];
            }
        }
    }
    buf[out_pos] = '\0';

    /* In-place rename vs_uniforms_ -> vs_ubuf_ and ps_uniforms_ -> ps_ubuf_
     * (replacement is strictly shorter, 8 vs 12 chars). */
    char *r = buf;
    char *w = buf;
    while (*r) {
        if ((r[0] == 'v' || r[0] == 'p') && strncmp(r + 1, "s_uniforms_", 11) == 0) {
            *w++ = r[0];
            memcpy(w, "s_ubuf_", 7);
            w += 7;
            r += 12;
        } else {
            *w++ = *r++;
        }
    }
    memcpy(w, kUboGuard, sizeof(kUboGuard));
    out_pos = (size_t)(w - buf) + (sizeof(kUboGuard) - 1);

    /* Reduce tap counts on heavy full-screen post-processing fragment shaders
     * (bloom 19->5, blur 15->5, pause 12->5, refract 6->4) so 848x480 runs at
     * high FPS on SGX543MP4+ while preserving brightness, alpha, color grading
     * (filter.xnb untouched), and all uniform buffer array lengths. */
    const GLchar *patched = (const GLchar *)buf;
    GLint patched_len = (GLint)out_pos;
    const char *opt_src = NULL;
    const char *opt_tag = NULL;

    if (strstr(buf, "ps_ubuf_vec4[20];") && strstr(buf, "vec4(1.0, 1.4, 0.6, 0.125)")) {
        static const char kOptBloomFS[] =
            "#ifdef GL_ES\nprecision mediump float;\nprecision mediump int;\n#endif\n"
            "uniform vec4 ps_ubuf_vec4[20];\n"
            "const vec4 ps_c20 = vec4(1.0, 1.4, 0.6, 0.475);\n"
            "uniform sampler2D ps_s0;\n"
            "varying vec4 vTexCoord0;\n"
            "void main()\n{\n"
            "  vec2 uv = vTexCoord0.xy;\n"
            "  float rad = ps_ubuf_vec4[18].x;\n"
            "  vec3 acc = texture2D(ps_s0, uv).xyz;\n"
            "  acc += texture2D(ps_s0, uv + (rad * ps_ubuf_vec4[0].xy) * ps_c20.xy).xyz;\n"
            "  acc += texture2D(ps_s0, uv + (rad * ps_ubuf_vec4[5].xy) * ps_c20.xy).xyz;\n"
            "  acc += texture2D(ps_s0, uv + (rad * ps_ubuf_vec4[10].xy) * ps_c20.zx).xyz;\n"
            "  acc += texture2D(ps_s0, uv + (rad * ps_ubuf_vec4[14].xy) * ps_c20.zx).xyz;\n"
            "  gl_FragColor = vec4(acc * ps_c20.w, ps_ubuf_vec4[19].x);\n"
            "}\nvoid _dust_ubo_guard(void) {}\n";
        opt_src = kOptBloomFS;
        opt_tag = "bloom (19->5 taps)";
    } else if (strstr(buf, "ps_ubuf_vec4[30];") && strstr(buf, "ps_c29.xxxx")) {
        static const char kOptBlurFS[] =
            "#ifdef GL_ES\nprecision mediump float;\nprecision mediump int;\n#endif\n"
            "uniform vec4 ps_ubuf_vec4[30];\n"
            "uniform sampler2D ps_s0;\n"
            "varying vec4 vTexCoord0;\n"
            "void main()\n{\n"
            "  vec2 uv = vTexCoord0.xy;\n"
            "  float w0 = ps_ubuf_vec4[15].x;\n"
            "  float w1 = ps_ubuf_vec4[16].x + ps_ubuf_vec4[18].x + ps_ubuf_vec4[20].x;\n"
            "  float w2 = ps_ubuf_vec4[17].x + ps_ubuf_vec4[19].x + ps_ubuf_vec4[21].x;\n"
            "  float w3 = ps_ubuf_vec4[22].x + ps_ubuf_vec4[24].x + ps_ubuf_vec4[26].x + ps_ubuf_vec4[28].x;\n"
            "  float w4 = ps_ubuf_vec4[23].x + ps_ubuf_vec4[25].x + ps_ubuf_vec4[27].x + ps_ubuf_vec4[29].x;\n"
            "  vec4 acc = texture2D(ps_s0, uv + ps_ubuf_vec4[0].xy) * w0;\n"
            "  acc += texture2D(ps_s0, uv + ps_ubuf_vec4[3].xy) * w1;\n"
            "  acc += texture2D(ps_s0, uv + ps_ubuf_vec4[4].xy) * w2;\n"
            "  acc += texture2D(ps_s0, uv + ps_ubuf_vec4[9].xy) * w3;\n"
            "  acc += texture2D(ps_s0, uv + ps_ubuf_vec4[10].xy) * w4;\n"
            "  gl_FragColor = acc;\n"
            "}\nvoid _dust_ubo_guard(void) {}\n";
        opt_src = kOptBlurFS;
        opt_tag = "blur (15->5 taps)";
    } else if (strstr(buf, "ps_ubuf_vec4[12];") && strstr(buf, "vec4(0.005, 0.027778, 0.0, 0.0)")) {
        static const char kOptPauseFS[] =
            "#ifdef GL_ES\nprecision mediump float;\nprecision mediump int;\n#endif\n"
            "uniform vec4 ps_ubuf_vec4[12];\n"
            "uniform sampler2D ps_s0;\n"
            "varying vec4 vTexCoord0;\n"
            "void main()\n{\n"
            "  vec2 uv = vTexCoord0.xy;\n"
            "  vec4 acc = texture2D(ps_s0, uv + ps_ubuf_vec4[0].xy * 0.005);\n"
            "  acc += texture2D(ps_s0, uv + ps_ubuf_vec4[3].xy * 0.005);\n"
            "  acc += texture2D(ps_s0, uv + ps_ubuf_vec4[6].xy * 0.005);\n"
            "  acc += texture2D(ps_s0, uv + ps_ubuf_vec4[9].xy * 0.005);\n"
            "  acc += texture2D(ps_s0, uv + ps_ubuf_vec4[11].xy * 0.005);\n"
            "  float lum = (acc.x + acc.y + acc.z) * 0.066667;\n"
            "  gl_FragColor = vec4(lum, lum, lum, acc.w);\n"
            "}\nvoid _dust_ubo_guard(void) {}\n";
        opt_src = kOptPauseFS;
        opt_tag = "pause (12->5 taps)";
    } else if (strstr(buf, "ps_ubuf_vec4[1];") && strstr(buf, "vec4(1.5, 0.1, 0.0, 0.0)") &&
               strstr(buf, "sampler2D ps_s1;")) {
        static const char kOptRefractFS[] =
            "#ifdef GL_ES\nprecision mediump float;\nprecision mediump int;\n#endif\n"
            "uniform vec4 ps_ubuf_vec4[1];\n"
            "uniform sampler2D ps_s0;\n"
            "uniform sampler2D ps_s1;\n"
            "varying vec4 vTexCoord0;\n"
            "void main()\n{\n"
            "  vec2 uv = vTexCoord0.xy;\n"
            "  float d = ps_ubuf_vec4[0].x;\n"
            "  float c = texture2D(ps_s1, uv).x;\n"
            "  float rx = texture2D(ps_s1, vec2(uv.x + d, uv.y)).x;\n"
            "  float ry = texture2D(ps_s1, vec2(uv.x, uv.y + d)).x;\n"
            "  vec2 grad = vec2((c - rx) * 2.0, (c - ry) * 2.0);\n"
            "  vec2 off = ((1.5 - c) * grad) * 0.1;\n"
            "  gl_FragColor = texture2D(ps_s0, uv + off);\n"
            "}\nvoid _dust_ubo_guard(void) {}\n";
        opt_src = kOptRefractFS;
        opt_tag = "refract (6->4 taps)";
    }

    if (opt_src) {
        patched = (const GLchar *)opt_src;
        patched_len = (GLint)strlen(opt_src);
        dust_log("[GLES2] Optimized shader %u: %s", (unsigned)shader, opt_tag);
    }

#ifdef __vita__
    gl_lock_ctx(0);
    glShaderSource(shader, 1, &patched, &patched_len);
    gl_unlock_ctx();
#else
    (void)shader; (void)patched; (void)patched_len;
#endif
    free(buf);
}

static void shim_glCompileShader(GLuint shader) {
#ifdef __vita__
    uint64_t t0 = dust_prof_now_us();
    gl_lock_ctx(0);
    glCompileShader(shader);
    GLint status = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log_buf[512];
        GLsizei log_len = 0;
        memset(log_buf, 0, sizeof(log_buf));
        glGetShaderInfoLog(shader, (GLsizei)(sizeof(log_buf) - 1), &log_len, log_buf);
        dust_log("[GLES2] Shader %u compile FAILED: %s", (unsigned)shader, log_buf);
    }
    gl_unlock_ctx();
    dust_prof_add_shader((uint32_t)(dust_prof_now_us() - t0));
#else
    (void)shader;
#endif
}

static void shim_glDetachShader(GLuint program, GLuint shader) {
    (void)program;
    (void)shader;
}

/* Lightweight texture VRAM tracker (mirrors Flycast Vita TexCache accounting) */
#define DUST_GL_MAX_TRACKED_TEX 1024u
typedef struct {
    GLuint   id;
    uint32_t bytes;
    uint8_t  downscaled;
} dust_gl_tex_rec_t;

static dust_gl_tex_rec_t g_tex_recs[DUST_GL_MAX_TRACKED_TEX];
static GLuint   g_bound_tex_2d = 0;
static uint64_t g_tex_vram_bytes = 0;
static uint64_t g_tex_vram_peak  = 0;
static uint32_t g_tex_vram_count = 0;

/* Reusable scratch buffer for 2x2 RGBA8888 downscaling (guarded by g_gl_mtx) */
static uint32_t *g_downscale_buf = NULL;
static size_t    g_downscale_cap = 0;

static inline uint32_t rgba_avg2(uint32_t a, uint32_t b) {
    return ((a & 0xFEFEFEFEu) >> 1) + ((b & 0xFEFEFEFEu) >> 1) + (a & b & 0x01010101u);
}

static const void *gl_downscale_rgba2x2_locked(const void *src_ptr, GLsizei sw, GLsizei sh,
                                               GLsizei *out_w, GLsizei *out_h) {
    GLsizei dw = sw >> 1;
    GLsizei dh = sh >> 1;
    if (dw <= 0 || dh <= 0) return NULL;
    size_t need = (size_t)dw * (size_t)dh * sizeof(uint32_t);
    if (need > g_downscale_cap) {
        uint32_t *nb = (uint32_t *)realloc(g_downscale_buf, need);
        if (!nb) return NULL;
        g_downscale_buf = nb;
        g_downscale_cap = need;
    }
    const uint32_t *src = (const uint32_t *)src_ptr;
    uint32_t *dst = g_downscale_buf;
    for (GLsizei y = 0; y < dh; y++) {
        const uint32_t *r0 = src + (size_t)(y * 2) * (size_t)sw;
        const uint32_t *r1 = r0 + (size_t)sw;
        uint32_t *d = dst + (size_t)y * (size_t)dw;
        GLsizei x = 0;
#if defined(__vita__) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
        for (; x + 4 <= dw; x += 4) {
            uint32x4x2_t p0 = vld2q_u32(r0);
            uint32x4x2_t p1 = vld2q_u32(r1);
            uint8x16_t a0 = vrhaddq_u8(vreinterpretq_u8_u32(p0.val[0]),
                                       vreinterpretq_u8_u32(p0.val[1]));
            uint8x16_t a1 = vrhaddq_u8(vreinterpretq_u8_u32(p1.val[0]),
                                       vreinterpretq_u8_u32(p1.val[1]));
            uint8x16_t out = vrhaddq_u8(a0, a1);
            vst1q_u32(d + x, vreinterpretq_u32_u8(out));
            r0 += 8;
            r1 += 8;
        }
#endif
        for (; x < dw; x++) {
            uint32_t a0 = rgba_avg2(r0[0], r0[1]);
            uint32_t a1 = rgba_avg2(r1[0], r1[1]);
            d[x] = rgba_avg2(a0, a1);
            r0 += 2;
            r1 += 2;
        }
    }
    *out_w = dw;
    *out_h = dh;
    return g_downscale_buf;
}

static int gl_tex_is_downscaled(GLuint tex_id) {
    if (tex_id == 0) return 0;
    for (uint32_t i = 0; i < DUST_GL_MAX_TRACKED_TEX; i++) {
        if (g_tex_recs[i].id == tex_id) return (int)g_tex_recs[i].downscaled;
    }
    return 0;
}

static void gl_track_tex_bytes(GLuint tex_id, uint32_t bytes, uint8_t downscaled) {
    if (tex_id == 0) return;
    int free_slot = -1;
    for (uint32_t i = 0; i < DUST_GL_MAX_TRACKED_TEX; i++) {
        if (g_tex_recs[i].id == tex_id) {
            if (g_tex_vram_bytes >= g_tex_recs[i].bytes)
                g_tex_vram_bytes -= g_tex_recs[i].bytes;
            g_tex_recs[i].bytes = bytes;
            g_tex_recs[i].downscaled = downscaled;
            g_tex_vram_bytes += bytes;
            if (g_tex_vram_bytes > g_tex_vram_peak) g_tex_vram_peak = g_tex_vram_bytes;
            dust_mem_report_gl_tex(g_tex_vram_bytes, g_tex_vram_peak, g_tex_vram_count);
            return;
        }
        if (free_slot < 0 && g_tex_recs[i].id == 0) free_slot = (int)i;
    }
    if (free_slot >= 0) {
        g_tex_recs[free_slot].id = tex_id;
        g_tex_recs[free_slot].bytes = bytes;
        g_tex_recs[free_slot].downscaled = downscaled;
        g_tex_vram_bytes += bytes;
        g_tex_vram_count++;
        if (g_tex_vram_bytes > g_tex_vram_peak) g_tex_vram_peak = g_tex_vram_bytes;
        dust_mem_report_gl_tex(g_tex_vram_bytes, g_tex_vram_peak, g_tex_vram_count);
    }
}

static void gl_untrack_tex(GLuint tex_id) {
    if (tex_id == 0) return;
    for (uint32_t i = 0; i < DUST_GL_MAX_TRACKED_TEX; i++) {
        if (g_tex_recs[i].id == tex_id) {
            if (g_tex_vram_bytes >= g_tex_recs[i].bytes)
                g_tex_vram_bytes -= g_tex_recs[i].bytes;
            else
                g_tex_vram_bytes = 0;
            g_tex_recs[i].id = 0;
            g_tex_recs[i].bytes = 0;
            g_tex_recs[i].downscaled = 0;
            if (g_tex_vram_count > 0) g_tex_vram_count--;
            dust_mem_report_gl_tex(g_tex_vram_bytes, g_tex_vram_peak, g_tex_vram_count);
            return;
        }
    }
}

static uint32_t gl_estimate_tex_bytes(GLsizei w, GLsizei h, GLenum format, GLenum type) {
    if (w <= 0 || h <= 0) return 0;
    uint32_t bpp = 4u;
    if (type == 0x8363u || type == 0x8033u || type == 0x8034u) {
        bpp = 2u; /* RGB565 / RGBA4444 / RGBA5551 */
    } else if (format == 0x1907u) {
        bpp = 3u; /* GL_RGB */
    } else if (format == 0x1906u || format == 0x1909u) {
        bpp = 1u; /* GL_ALPHA / GL_LUMINANCE */
    }
    return (uint32_t)w * (uint32_t)h * bpp;
}

static void shim_glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                                        GLsizei width, GLsizei height, GLint border,
                                        GLsizei imageSize, const GLvoid *data) {
    if (width <= 0 || height <= 0) return;
    gl_lock_ctx(0);
    dust_gl_ctx_t *ctx = gl_cur_ctx();
    uint32_t u = (ctx->active_tex >= 0x84C0u && ctx->active_tex < 0x84C0u + DUST_GL_MAX_TEX_UNITS)
                     ? (ctx->active_tex - 0x84C0u) : 0u;
    if (level == 0 && imageSize > 0) {
        gl_track_tex_bytes(ctx->bound_tex_2d[u], (uint32_t)imageSize, 0);
    }
#ifdef __vita__
    glCompressedTexImage2D(target, level, internalformat, width, height, border, imageSize, data);
#else
    (void)target; (void)level; (void)internalformat;
    (void)width; (void)height; (void)border; (void)imageSize; (void)data;
#endif
    gl_unlock_ctx();
}

static void shim_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                              GLsizei width, GLsizei height, GLint border,
                              GLenum format, GLenum type, const GLvoid *data) {
    if (level > 0 || width <= 0 || height <= 0) {
        /* 2D sprites/UI do not need extra mip levels (saves 33% VRAM like Flycast Vita) */
        return;
    }
    uint64_t t_tex0 = dust_prof_now_us();
    uint32_t ds_us = 0;
    gl_lock_ctx(0);
    dust_gl_ctx_t *ctx = gl_cur_ctx();
    uint32_t u = (ctx->active_tex >= 0x84C0u && ctx->active_tex < 0x84C0u + DUST_GL_MAX_TEX_UNITS)
                     ? (ctx->active_tex - 0x84C0u) : 0u;

    GLsizei up_w = width;
    GLsizei up_h = height;
    const GLvoid *up_data = data;
    uint8_t downscaled = 0;

    /* Downscale huge non-FBO RGBA8888 sprite/portrait/UI sheets (e.g. 2000x1656 portraits,
     * 1952x1800 UI, 1160x1240 sheets) by 2x2 NEON/SWAR box filter. Leaves all FBO render targets
     * (<= 1270x720, height < 1100) untouched, keeps full 32-bit color (no banding), cuts
     * VRAM usage & texture bandwidth by 4x (~32 MB CDRAM saved in Glade dialogue alone). */
    if (target == 0x0DE1u /* GL_TEXTURE_2D */ &&
        format == 0x1908u /* GL_RGBA */ &&
        type == 0x1401u /* GL_UNSIGNED_BYTE */ &&
        width >= 1100 && height >= 1100) {
        if (data != NULL) {
            uint64_t t_ds0 = dust_prof_now_us();
            const void *scaled = gl_downscale_rgba2x2_locked(data, width, height, &up_w, &up_h);
            ds_us = (uint32_t)(dust_prof_now_us() - t_ds0);
            if (scaled) {
                up_data = scaled;
                downscaled = 1;
            }
        } else {
            up_w = width >> 1;
            up_h = height >> 1;
            downscaled = 1;
        }
        if (downscaled) {
            static uint32_t s_ds_log = 0;
            if (s_ds_log < 16u && data != NULL) {
                s_ds_log++;
                dust_log("[GLES2] Downscaled Tex2D id=%u %dx%d -> %dx%d (%.2fM -> %.2fM)",
                         (unsigned)ctx->bound_tex_2d[u],
                         (int)width, (int)height, (int)up_w, (int)up_h,
                         (double)((uint32_t)width * (uint32_t)height * 4u) / (1024.0 * 1024.0),
                         (double)((uint32_t)up_w * (uint32_t)up_h * 4u) / (1024.0 * 1024.0));
            }
        }
    }

    if (data == NULL && target == 0x0DE1u && up_w >= 300 && up_h >= 200) {
        static uint32_t s_rt_log = 0;
        if (s_rt_log < 10u) {
            s_rt_log++;
            dust_log("[GLES2] RenderTarget Tex2D id=%u %dx%d (%.2fM)",
                     (unsigned)ctx->bound_tex_2d[u], (int)up_w, (int)up_h,
                     (double)((uint32_t)up_w * (uint32_t)up_h * 4u) / (1024.0 * 1024.0));
        }
    }

    uint32_t est_bytes = gl_estimate_tex_bytes(up_w, up_h, format, type);
    gl_track_tex_bytes(ctx->bound_tex_2d[u], est_bytes, downscaled);
#ifdef __vita__
    glTexImage2D(target, level, internalformat, up_w, up_h, border, format, type, up_data);
#else
    (void)target; (void)internalformat; (void)border; (void)up_data;
#endif
    gl_unlock_ctx();
    dust_prof_add_tex((uint32_t)(dust_prof_now_us() - t_tex0), ds_us);
}

static void shim_glDeleteTextures(GLsizei n, const GLuint *textures) {
    if (!textures || n <= 0) return;
    gl_lock_ctx(0);
    for (GLsizei i = 0; i < n; i++) {
        gl_untrack_tex(textures[i]);
        if (textures[i] == g_bound_tex_2d) g_bound_tex_2d = 0;
        for (int c = 0; c < 2; c++) {
            for (uint32_t u = 0; u < DUST_GL_MAX_TEX_UNITS; u++) {
                if (g_gl_ctx[c].bound_tex_2d[u] == textures[i]) {
                    g_gl_ctx[c].bound_tex_2d[u] = 0;
                }
            }
        }
    }
#ifdef __vita__
    glDeleteTextures(n, textures);
#endif
    gl_unlock_ctx();
}

static void shim_glGenerateMipmap(GLenum target) {
    /* Disabled for 2D Vita port to avoid 33% VRAM bloat on RGBA8888 textures */
    (void)target;
}

static void shim_glTexParameteri(GLenum target, GLenum pname, GLint param) {
    /* Clamp mipmap min-filters since 2D mipmaps are disabled */
    if (pname == 0x2801u) { /* GL_TEXTURE_MIN_FILTER */
        if (param == 0x2700 || param == 0x2702) param = 0x2600; /* -> GL_NEAREST */
        else if (param == 0x2701 || param == 0x2703) param = 0x2601; /* -> GL_LINEAR */
    }
#ifdef __vita__
    gl_lock_ctx(0);
    glTexParameteri(target, pname, param);
    gl_unlock_ctx();
#else
    (void)target;
#endif
}

static void shim_glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                           GLsizei width, GLsizei height, GLenum format,
                                           GLsizei imageSize, const GLvoid *data) {
#ifdef __vita__
    /* vitaGL does not implement glCompressedTexSubImage2D; if updating from origin, re-upload full level */
    if (xoffset == 0 && yoffset == 0) {
        gl_lock_ctx(0);
        glCompressedTexImage2D(target, level, format, width, height, 0, imageSize, data);
        gl_unlock_ctx();
    } else {
        static int s_warned = 0;
        if (!s_warned) {
            s_warned = 1;
            dust_log("[GLES2] glCompressedTexSubImage2D partial update (%d,%d %dx%d fmt=0x%x) unsupported on vitaGL",
                     (int)xoffset, (int)yoffset, (int)width, (int)height, (unsigned)format);
        }
    }
#else
    (void)target; (void)level; (void)xoffset; (void)yoffset;
    (void)width; (void)height; (void)format; (void)imageSize; (void)data;
#endif
}

static void shim_glBindRenderbuffer(GLenum target, GLuint renderbuffer) {
    gl_lock_ctx(0);
    dust_gl_ctx_t *ctx = gl_cur_ctx();
    ctx->bound_rbo = renderbuffer;
    if (!gl_is_bg_thread()) g_bound_rbo = renderbuffer;
#ifdef __vita__
    glBindRenderbuffer(target, renderbuffer);
#else
    (void)target;
#endif
    gl_unlock_ctx();
}

static void shim_glDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers) {
    if (n <= 0 || !renderbuffers) return;
    gl_lock_ctx(0);
    for (GLsizei i = 0; i < n; i++) {
        forget_rbo(renderbuffers[i]);
        for (int c = 0; c < 2; c++) {
            if (g_gl_ctx[c].bound_rbo == renderbuffers[i]) g_gl_ctx[c].bound_rbo = 0;
        }
    }
#ifdef __vita__
    glDeleteRenderbuffers(n, renderbuffers);
#endif
    gl_unlock_ctx();
}

static void shim_glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) {
    gl_lock_ctx(0);
    GLuint rbo = gl_cur_ctx()->bound_rbo;
    dust_rbo_info_t *info = find_or_alloc_rbo(rbo, 1);
    if (info) {
        info->width = width;
        info->height = height;
        info->internal_format = internalformat;
    }
#ifdef __vita__
    glRenderbufferStorage(target, internalformat, width, height);
#else
    (void)target;
#endif
    gl_unlock_ctx();
}

static void shim_glGetRenderbufferParameteriv(GLenum target, GLenum pname, GLint *params) {
    (void)target;
    if (!params) return;

    dust_rbo_info_t *info = find_or_alloc_rbo(g_bound_rbo, 0);
    GLsizei w = info ? info->width : DUST_SCREEN_W;
    GLsizei h = info ? info->height : DUST_SCREEN_H;
    GLenum fmt = info ? info->internal_format : GL_RGBA8_OES;

    switch (pname) {
        case GL_RENDERBUFFER_WIDTH:           *params = w; break;
        case GL_RENDERBUFFER_HEIGHT:          *params = h; break;
        case GL_RENDERBUFFER_INTERNAL_FORMAT: *params = (GLint)fmt; break;
        case GL_RENDERBUFFER_RED_SIZE:
        case GL_RENDERBUFFER_GREEN_SIZE:
        case GL_RENDERBUFFER_BLUE_SIZE:
        case GL_RENDERBUFFER_ALPHA_SIZE:      *params = 8; break;
        case GL_RENDERBUFFER_DEPTH_SIZE:      *params = 24; break;
        case GL_RENDERBUFFER_STENCIL_SIZE:    *params = 8; break;
        default:                              *params = 0; break;
    }
}

static const GLubyte *shim_glGetString(GLenum name) {
#ifdef __vita__
    const GLubyte *s = glGetString(name);
    if (name == GL_EXTENSIONS && s) {
        /* MonoGame checks GL_EXTENSIONS for GL_IMG_texture_compression_pvrtc before loading PVRTC */
        if (!strstr((const char *)s, "GL_IMG_texture_compression_pvrtc")) {
            static char s_ext_buf[2048];
            snprintf(s_ext_buf, sizeof(s_ext_buf),
                     "%s GL_IMG_texture_compression_pvrtc GL_OES_packed_depth_stencil GL_OES_framebuffer_object",
                     (const char *)s);
            return (const GLubyte *)s_ext_buf;
        }
        return s;
    }
    if (s) return s;
#endif
    switch (name) {
        case GL_VENDOR:     return (const GLubyte *)"DustVita";
        case GL_RENDERER:   return (const GLubyte *)"SGX543MP4+ (vitaGL)";
        case GL_VERSION:    return (const GLubyte *)"OpenGL ES 2.0 vitaGL";
        case GL_EXTENSIONS: return (const GLubyte *)"GL_IMG_texture_compression_pvrtc GL_OES_packed_depth_stencil GL_OES_framebuffer_object GL_OES_rgb8_rgba8";
        default:            return (const GLubyte *)"";
    }
}

/* ============================================================================
 * Integer/pointer pass-through wrappers (host stubs when !__vita__)
 * ============================================================================ */

#ifdef __vita__

#define WRAP_VOID_0(fn) static void shim_##fn(void) { gl_lock_ctx(0); fn(); gl_unlock_ctx(); }
#define WRAP_VOID_1(fn, t1) static void shim_##fn(t1 a1) { gl_lock_ctx(0); fn(a1); gl_unlock_ctx(); }
#define WRAP_VOID_2(fn, t1, t2) static void shim_##fn(t1 a1, t2 a2) { gl_lock_ctx(0); fn(a1, a2); gl_unlock_ctx(); }
#define WRAP_VOID_3(fn, t1, t2, t3) static void shim_##fn(t1 a1, t2 a2, t3 a3) { gl_lock_ctx(0); fn(a1, a2, a3); gl_unlock_ctx(); }
#define WRAP_VOID_4(fn, t1, t2, t3, t4) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4) { gl_lock_ctx(0); fn(a1, a2, a3, a4); gl_unlock_ctx(); }
#define WRAP_VOID_5(fn, t1, t2, t3, t4, t5) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4, t5 a5) { gl_lock_ctx(0); fn(a1, a2, a3, a4, a5); gl_unlock_ctx(); }
#define WRAP_VOID_6(fn, t1, t2, t3, t4, t5, t6) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4, t5 a5, t6 a6) { gl_lock_ctx(0); fn(a1, a2, a3, a4, a5, a6); gl_unlock_ctx(); }
#define WRAP_VOID_7(fn, t1, t2, t3, t4, t5, t6, t7) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4, t5 a5, t6 a6, t7 a7) { gl_lock_ctx(0); fn(a1, a2, a3, a4, a5, a6, a7); gl_unlock_ctx(); }
#define WRAP_VOID_9(fn, t1, t2, t3, t4, t5, t6, t7, t8, t9) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4, t5 a5, t6 a6, t7 a7, t8 a8, t9 a9) { gl_lock_ctx(0); fn(a1, a2, a3, a4, a5, a6, a7, a8, a9); gl_unlock_ctx(); }

#define WRAP_RET_0(ret, fn, defv) static ret shim_##fn(void) { gl_lock_ctx(0); ret r = fn(); gl_unlock_ctx(); return r; }
#define WRAP_RET_1(ret, fn, t1, defv) static ret shim_##fn(t1 a1) { gl_lock_ctx(0); ret r = fn(a1); gl_unlock_ctx(); return r; }
#define WRAP_RET_2(ret, fn, t1, t2, defv) static ret shim_##fn(t1 a1, t2 a2) { gl_lock_ctx(0); ret r = fn(a1, a2); gl_unlock_ctx(); return r; }

#else /* Host stubs */

#define WRAP_VOID_0(fn) static void shim_##fn(void) {}
#define WRAP_VOID_1(fn, t1) static void shim_##fn(t1 a1) { (void)a1; }
#define WRAP_VOID_2(fn, t1, t2) static void shim_##fn(t1 a1, t2 a2) { (void)a1; (void)a2; }
#define WRAP_VOID_3(fn, t1, t2, t3) static void shim_##fn(t1 a1, t2 a2, t3 a3) { (void)a1; (void)a2; (void)a3; }
#define WRAP_VOID_4(fn, t1, t2, t3, t4) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4) { (void)a1; (void)a2; (void)a3; (void)a4; }
#define WRAP_VOID_5(fn, t1, t2, t3, t4, t5) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4, t5 a5) { (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; }
#define WRAP_VOID_6(fn, t1, t2, t3, t4, t5, t6) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4, t5 a5, t6 a6) { (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; }
#define WRAP_VOID_7(fn, t1, t2, t3, t4, t5, t6, t7) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4, t5 a5, t6 a6, t7 a7) { (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7; }
#define WRAP_VOID_9(fn, t1, t2, t3, t4, t5, t6, t7, t8, t9) static void shim_##fn(t1 a1, t2 a2, t3 a3, t4 a4, t5 a5, t6 a6, t7 a7, t8 a8, t9 a9) { (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7; (void)a8; (void)a9; }

#define WRAP_RET_0(ret, fn, defv) static ret shim_##fn(void) { return (defv); }
#define WRAP_RET_1(ret, fn, t1, defv) static ret shim_##fn(t1 a1) { (void)a1; return (defv); }
#define WRAP_RET_2(ret, fn, t1, t2, defv) static ret shim_##fn(t1 a1, t2 a2) { (void)a1; (void)a2; return (defv); }

#endif /* __vita__ */

static void shim_glActiveTexture(GLenum texture) {
    gl_lock_ctx(0);
    dust_gl_ctx_t *ctx = gl_cur_ctx();
    if (ctx->active_tex != texture) {
        ctx->active_tex = texture;
#ifdef __vita__
        glActiveTexture(texture);
#endif
    }
    gl_unlock_ctx();
}
WRAP_VOID_2(glAttachShader, GLuint, GLuint)
static void shim_glBindBuffer(GLenum target, GLuint buffer) {
    gl_lock_ctx(0);
    dust_gl_ctx_t *ctx = gl_cur_ctx();
    int changed = 1;
    if (target == 0x8892u /* GL_ARRAY_BUFFER */) {
        changed = (ctx->bound_array_buf != buffer);
        ctx->bound_array_buf = buffer;
    } else if (target == 0x8893u /* GL_ELEMENT_ARRAY_BUFFER */) {
        changed = (ctx->bound_elem_buf != buffer);
        ctx->bound_elem_buf = buffer;
    }
#ifdef __vita__
    if (changed) glBindBuffer(target, buffer);
#else
    (void)changed;
#endif
    gl_unlock_ctx();
}
static void shim_glBindFramebuffer(GLenum target, GLuint framebuffer) {
    (void)target;
    dust_mach_gc_poll_safepoint();
    /* Lazy FBO binding: defer actual glBindFramebuffer() until the next draw/clear/read
     * or FBO mutation in gl_lock_ctx(1). Eliminates MonoGame's redundant empty FBO 0
     * sceGxm scene flushes between SetRenderTarget(null) -> SetRenderTarget(nextRT). */
    int is_bg = gl_lock_ctx(0);
    dust_gl_ctx_t *ctx = gl_cur_ctx();
    GLuint prev_real = gl_real_fbo_id(ctx->bound_fbo);
    GLuint real_fbo  = gl_real_fbo_id(framebuffer);
    int changed = (ctx->bound_fbo != framebuffer) || (prev_real != real_fbo);
    ctx->bound_fbo = framebuffer;
    if (!is_bg) g_bound_fbo = framebuffer;
    if (g_trace_active && !is_bg && g_trace_lines < 240u) {
        g_trace_lines++;
        dust_log("[GLTRACE] BindFBO(%u -> real=%u changed=%d)", (unsigned)framebuffer, (unsigned)real_fbo, changed);
    }
    (void)changed;
    gl_unlock_ctx();
}
static void shim_glBindTexture(GLenum target, GLuint texture) {
    dust_mach_gc_poll_safepoint();
    int is_bg = gl_lock_ctx(0);
    int changed = 1;
    if (target == 0x0DE1u) { /* GL_TEXTURE_2D */
        dust_gl_ctx_t *ctx = gl_cur_ctx();
        uint32_t u = (ctx->active_tex >= 0x84C0u && ctx->active_tex < 0x84C0u + DUST_GL_MAX_TEX_UNITS)
                         ? (ctx->active_tex - 0x84C0u) : 0u;
        changed = (ctx->bound_tex_2d[u] != texture);
        ctx->bound_tex_2d[u] = texture;
        if (!is_bg) g_bound_tex_2d = texture;
    }
#ifdef __vita__
    if (changed) glBindTexture(target, texture);
#else
    (void)changed;
#endif
    gl_unlock_ctx();
}
static void shim_glBlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha) {
#ifdef __vita__
    int is_bg = gl_lock_ctx(0);
    if (!is_bg) {
        if (g_gl_cache.blend_eq_valid &&
            g_gl_cache.eq_rgb == modeRGB && g_gl_cache.eq_a == modeAlpha) {
            gl_unlock_ctx();
            return;
        }
        g_gl_cache.blend_eq_valid = 1;
        g_gl_cache.eq_rgb = modeRGB;
        g_gl_cache.eq_a = modeAlpha;
        g_tr_eq_rgb = modeRGB;
        g_tr_eq_a = modeAlpha;
    } else {
        g_gl_cache.blend_eq_valid = 0;
    }
    if (g_trace_active && !is_bg && g_trace_lines < 400u) {
        g_trace_lines++;
        dust_log("[GLTRACE] BlendEq(0x%x, 0x%x)", (unsigned)modeRGB, (unsigned)modeAlpha);
    }
    glBlendEquationSeparate(modeRGB, modeAlpha);
    gl_unlock_ctx();
#else
    (void)modeRGB; (void)modeAlpha;
#endif
}
static void shim_glBlendFuncSeparate(GLenum srgb, GLenum drgb, GLenum sa, GLenum da) {
#ifdef __vita__
    int is_bg = gl_lock_ctx(0);
    if (!is_bg) {
        if (g_gl_cache.blend_func_valid &&
            g_gl_cache.srgb == srgb && g_gl_cache.drgb == drgb &&
            g_gl_cache.sa == sa && g_gl_cache.da == da) {
            gl_unlock_ctx();
            return;
        }
        g_gl_cache.blend_func_valid = 1;
        g_gl_cache.srgb = srgb;
        g_gl_cache.drgb = drgb;
        g_gl_cache.sa = sa;
        g_gl_cache.da = da;
        g_tr_srgb = srgb; g_tr_drgb = drgb; g_tr_sa = sa; g_tr_da = da;
    } else {
        g_gl_cache.blend_func_valid = 0;
    }
    if (g_trace_active && !is_bg && g_trace_lines < 400u) {
        g_trace_lines++;
        dust_log("[GLTRACE] BlendFunc(0x%x, 0x%x, 0x%x, 0x%x)",
                 (unsigned)srgb, (unsigned)drgb, (unsigned)sa, (unsigned)da);
    }
    glBlendFuncSeparate(srgb, drgb, sa, da);
    gl_unlock_ctx();
#else
    (void)srgb; (void)drgb; (void)sa; (void)da;
#endif
}
WRAP_VOID_4(glBufferData, GLenum, GLsizeiptr, const GLvoid *, GLenum)
WRAP_VOID_4(glBufferSubData, GLenum, GLintptr, GLsizeiptr, const GLvoid *)
static GLenum shim_glCheckFramebufferStatus(GLenum target) {
    gl_lock_ctx(1);
    GLuint cur_fbo = gl_cur_ctx()->bound_fbo;
    GLenum res = GL_FRAMEBUFFER_COMPLETE;
    if (cur_fbo != 0 && !(g_eagl_screen_fbo != 0 && cur_fbo == g_eagl_screen_fbo)) {
#ifdef __vita__
        res = g_gles2_inited ? glCheckFramebufferStatus(target) : GL_FRAMEBUFFER_COMPLETE;
#else
        (void)target;
#endif
    }
    gl_unlock_ctx();
    return res;
}
static void shim_glClear(GLbitfield mask) {
#ifdef __vita__
    if (!g_gles2_inited) return;
    gl_lock_ctx(1);
    glClear(mask);
    gl_unlock_ctx();
#else
    (void)mask;
#endif
}
WRAP_VOID_1(glClearStencil, GLint)
static void shim_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
#ifdef __vita__
    int is_bg = gl_lock_ctx(0);
    if (!is_bg) {
        if (g_gl_cache.cmask_valid &&
            g_gl_cache.cm_r == r && g_gl_cache.cm_g == g &&
            g_gl_cache.cm_b == b && g_gl_cache.cm_a == a) {
            gl_unlock_ctx();
            return;
        }
        g_gl_cache.cmask_valid = 1;
        g_gl_cache.cm_r = r; g_gl_cache.cm_g = g;
        g_gl_cache.cm_b = b; g_gl_cache.cm_a = a;
    } else {
        g_gl_cache.cmask_valid = 0;
    }
    glColorMask(r, g, b, a);
    gl_unlock_ctx();
#else
    (void)r; (void)g; (void)b; (void)a;
#endif
}
WRAP_VOID_1(glCullFace, GLenum)
static void shim_glDeleteBuffers(GLsizei n, const GLuint *buffers) {
    if (!buffers || n <= 0) return;
    gl_lock_ctx(0);
    for (GLsizei i = 0; i < n; i++) {
        for (int c = 0; c < 2; c++) {
            if (g_gl_ctx[c].bound_array_buf == buffers[i]) g_gl_ctx[c].bound_array_buf = 0;
            if (g_gl_ctx[c].bound_elem_buf  == buffers[i]) g_gl_ctx[c].bound_elem_buf  = 0;
        }
    }
#ifdef __vita__
    if (g_gles2_inited) glDeleteBuffers(n, buffers);
#endif
    gl_unlock_ctx();
}
static void shim_glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers) {
    if (!framebuffers || n <= 0) return;
    gl_lock_ctx(1);
    for (GLsizei i = 0; i < n; i++) {
        if (framebuffers[i] != 0 && framebuffers[i] == g_eagl_screen_fbo) {
            g_eagl_screen_fbo = 0;
        }
        if (framebuffers[i] != 0 && framebuffers[i] == g_bound_fbo) {
            g_bound_fbo = 0;
        }
        if (framebuffers[i] != 0 && framebuffers[i] == g_hw_bound_fbo) {
#ifdef __vita__
            if (g_gles2_inited) glBindFramebuffer(0x8D40u, 0);
#endif
            g_hw_bound_fbo = 0;
        }
        for (int c = 0; c < 2; c++) {
            if (framebuffers[i] != 0 && g_gl_ctx[c].bound_fbo == framebuffers[i]) {
                g_gl_ctx[c].bound_fbo = 0;
            }
        }
    }
#ifdef __vita__
    if (g_gles2_inited) glDeleteFramebuffers(n, framebuffers);
#endif
    gl_unlock_ctx();
}
static void shim_glDeleteProgram(GLuint program) {
#ifdef __vita__
    gl_lock_ctx(0);
    if (g_gl_cache.prog_valid && g_gl_cache.prog == program) {
        g_gl_cache.prog_valid = 0;
    }
    glDeleteProgram(program);
    gl_unlock_ctx();
#else
    (void)program;
#endif
}
WRAP_VOID_1(glDeleteShader, GLuint)
static void shim_glDepthFunc(GLenum func) {
#ifdef __vita__
    int is_bg = gl_lock_ctx(0);
    if (!is_bg) {
        if (g_gl_cache.dfunc_valid && g_gl_cache.dfunc == func) {
            gl_unlock_ctx();
            return;
        }
        g_gl_cache.dfunc_valid = 1;
        g_gl_cache.dfunc = func;
    } else {
        g_gl_cache.dfunc_valid = 0;
    }
    glDepthFunc(func);
    gl_unlock_ctx();
#else
    (void)func;
#endif
}
static void shim_glDepthMask(GLboolean flag) {
#ifdef __vita__
    int is_bg = gl_lock_ctx(0);
    if (!is_bg) {
        if (g_gl_cache.dmask_valid && g_gl_cache.dmask == flag) {
            gl_unlock_ctx();
            return;
        }
        g_gl_cache.dmask_valid = 1;
        g_gl_cache.dmask = flag;
    } else {
        g_gl_cache.dmask_valid = 0;
    }
    glDepthMask(flag);
    gl_unlock_ctx();
#else
    (void)flag;
#endif
}
static void shim_glDisable(GLenum cap) {
    if (cap == 0x0BD0 /* GL_DITHER */ ||
        cap == 0x809E /* GL_SAMPLE_ALPHA_TO_COVERAGE */ ||
        cap == 0x80A0 /* GL_SAMPLE_COVERAGE */) {
        return;
    }
#ifdef __vita__
    if (g_gles2_inited) {
        int is_bg = gl_lock_ctx(0);
        int bit = gl_cap_bit(cap);
        if (bit >= 0) {
            uint8_t m = (uint8_t)(1u << bit);
            if (!is_bg) {
                if ((g_gl_cache.cap_valid & m) && !(g_gl_cache.cap_state & m)) {
                    gl_unlock_ctx();
                    return;
                }
                g_gl_cache.cap_valid |= m;
                g_gl_cache.cap_state &= (uint8_t)~m;
            } else {
                g_gl_cache.cap_valid &= (uint8_t)~m;
            }
        }
        if (!is_bg && cap == 0x0BE2u /* GL_BLEND */) g_tr_blend_en = 0;
        if (g_trace_active && !is_bg && cap == 0x0BE2u && g_trace_lines < 400u) {
            g_trace_lines++;
            dust_log("[GLTRACE] Disable(GL_BLEND)");
        }
        glDisable(cap);
        gl_unlock_ctx();
    }
#else
    (void)cap;
#endif
}
WRAP_VOID_1(glDisableVertexAttribArray, GLuint)
static void shim_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    if (count <= 0) return;
    g_frame_draws++;
#ifdef __vita__
    if (!g_gles2_inited) return;
    int is_bg = gl_lock_ctx(1);
    if (g_trace_active && !is_bg && g_trace_lines < 240u) {
        g_trace_lines++;
        dust_gl_ctx_t *c = &g_gl_ctx[0];
        dust_log("[GLTRACE] DrawArrays(mode=0x%x first=%d cnt=%d fbo=%u prog=%u tex0=%u tex1=%u)",
                 (unsigned)mode, (int)first, (int)count, (unsigned)gl_real_fbo_id(c->bound_fbo),
                 (unsigned)g_cur_prog, (unsigned)c->bound_tex_2d[0], (unsigned)c->bound_tex_2d[1]);
    }
    glDrawArrays(mode, first, count);
    gl_unlock_ctx();
#else
    (void)mode; (void)first;
#endif
}
static void shim_glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    if (count <= 0) return;
    g_frame_draws++;
#ifdef __vita__
    if (!g_gles2_inited) return;
    int is_bg = gl_lock_ctx(1);
    if (g_trace_active && !is_bg && g_trace_lines < 400u) {
        g_trace_lines++;
        dust_gl_ctx_t *c = &g_gl_ctx[0];
        dust_log("[GLTRACE] DrawElements(mode=0x%x cnt=%d fbo=%u prog=%u tex0=%u blend=%d(0x%x,0x%x eq=0x%x) vbo=%u)",
                 (unsigned)mode, (int)count, (unsigned)gl_real_fbo_id(c->bound_fbo),
                 (unsigned)g_cur_prog, (unsigned)c->bound_tex_2d[0], g_tr_blend_en,
                 (unsigned)g_tr_srgb, (unsigned)g_tr_drgb, (unsigned)g_tr_eq_rgb,
                 (unsigned)c->bound_array_buf);
    }
    glDrawElements(mode, count, type, indices);
    gl_unlock_ctx();
#else
    (void)mode; (void)type; (void)indices;
#endif
}
static void shim_glEnable(GLenum cap) {
    if (cap == 0x0BD0 /* GL_DITHER */ ||
        cap == 0x809E /* GL_SAMPLE_ALPHA_TO_COVERAGE */ ||
        cap == 0x80A0 /* GL_SAMPLE_COVERAGE */) {
        return;
    }
#ifdef __vita__
    if (g_gles2_inited) {
        int is_bg = gl_lock_ctx(0);
        int bit = gl_cap_bit(cap);
        if (bit >= 0) {
            uint8_t m = (uint8_t)(1u << bit);
            if (!is_bg) {
                if ((g_gl_cache.cap_valid & m) && (g_gl_cache.cap_state & m)) {
                    gl_unlock_ctx();
                    return;
                }
                g_gl_cache.cap_valid |= m;
                g_gl_cache.cap_state |= m;
            } else {
                g_gl_cache.cap_valid &= (uint8_t)~m;
            }
        }
        if (!is_bg && cap == 0x0BE2u /* GL_BLEND */) g_tr_blend_en = 1;
        if (g_trace_active && !is_bg && cap == 0x0BE2u && g_trace_lines < 400u) {
            g_trace_lines++;
            dust_log("[GLTRACE] Enable(GL_BLEND)");
        }
        glEnable(cap);
        gl_unlock_ctx();
    }
#else
    (void)cap;
#endif
}
WRAP_VOID_1(glEnableVertexAttribArray, GLuint)
static void shim_glFinish(void) {
#ifdef __vita__
    if (!g_gles2_inited) return;
    int is_bg = gl_lock_ctx(0);
    /* BackgroundContext (LoadingThread) calls glFlush/glFinish as a Darwin EAGLSharegroup
     * hint; calling vitaGL's glFinish/glFlush from BG thread interrupts MainThread's GXM scene. */
    if (!is_bg) glFinish();
    gl_unlock_ctx();
#endif
}
static void shim_glFlush(void) {
#ifdef __vita__
    if (!g_gles2_inited) return;
    int is_bg = gl_lock_ctx(0);
    if (!is_bg) glFlush();
    gl_unlock_ctx();
#endif
}
static void shim_glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer) {
    gl_lock_ctx(1);
    GLuint cur_fbo = gl_cur_ctx()->bound_fbo;
    if (attachment == 0x8CE0u /* GL_COLOR_ATTACHMENT0 */ &&
        renderbuffer != 0 && renderbuffer == g_eagl_color_rbo) {
        g_eagl_screen_fbo = cur_fbo;
        dust_log("[GLES2] Linked iOS EAGL screen FBO %u (color RBO %u) -> vitaGL FBO 0",
                 (unsigned)g_eagl_screen_fbo, (unsigned)renderbuffer);
#ifdef __vita__
        if (g_gles2_inited) {
            glBindFramebuffer(target, 0);
            g_hw_bound_fbo = 0;
        }
#endif
        gl_unlock_ctx();
        return;
    }
    if (g_eagl_screen_fbo != 0 && cur_fbo == g_eagl_screen_fbo) {
        /* vitaGL FBO 0 already owns the native 24-bit depth + 8-bit stencil buffer */
        gl_unlock_ctx();
        return;
    }
#ifdef __vita__
    if (g_gles2_inited) glFramebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer);
#else
    (void)target; (void)attachment; (void)renderbuffertarget; (void)renderbuffer;
#endif
    gl_unlock_ctx();
}
static void shim_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level) {
    gl_lock_ctx(1);
#ifdef __vita__
    if (g_gles2_inited) glFramebufferTexture2D(target, attachment, textarget, texture, level);
#else
    (void)target; (void)attachment; (void)textarget; (void)texture; (void)level;
#endif
    gl_unlock_ctx();
}
WRAP_VOID_1(glFrontFace, GLenum)
WRAP_RET_2(GLint, glGetAttribLocation, GLuint, const GLchar *, 0)
static GLenum shim_glGetError(void) {
#ifdef __vita__
    if (!g_gles2_inited) return GL_NO_ERROR;
    gl_lock_ctx(0);
    GLenum err = glGetError();
    gl_unlock_ctx();
    if (err != GL_NO_ERROR) {
        static int s_err_cnt = 0;
        if (s_err_cnt < 20) {
            s_err_cnt++;
            DUST_LOGW("[GLES2] glGetError() -> 0x%04x", (unsigned)err);
        }
    }
    return err;
#else
    return GL_NO_ERROR;
#endif
}
static void shim_glGetIntegerv(GLenum pname, GLint *params) {
    gl_lock_ctx(0);
    if (pname == 0x8CA6u /* GL_FRAMEBUFFER_BINDING */ && params) {
        *params = (GLint)gl_cur_ctx()->bound_fbo;
        gl_unlock_ctx();
        return;
    }
#ifdef __vita__
    if (g_gles2_inited) glGetIntegerv(pname, params);
#else
    (void)pname; (void)params;
#endif
    gl_unlock_ctx();
}
WRAP_VOID_4(glGetProgramInfoLog, GLuint, GLsizei, GLsizei *, GLchar *)
WRAP_VOID_4(glGetShaderInfoLog, GLuint, GLsizei, GLsizei *, GLchar *)
static GLint shim_glGetUniformLocation(GLuint program, const GLchar *name) {
#ifdef __vita__
    gl_lock_ctx(0);
    GLint loc;
    const char *used_name = name;
    char mapped[128];
    if (name && (name[0] == 'v' || name[0] == 'p') && strncmp(name + 1, "s_uniforms_", 11) == 0) {
        size_t rest_len = strlen(name + 12);
        if (rest_len + 9 <= sizeof(mapped)) {
            mapped[0] = name[0];
            memcpy(mapped + 1, "s_ubuf_", 7);
            memcpy(mapped + 8, name + 12, rest_len + 1);
            used_name = mapped;
        }
    }
    loc = glGetUniformLocation(program, used_name);
    if (loc < 0) {
        static uint32_t s_uloc_warn = 0;
        if (s_uloc_warn < 16u) {
            s_uloc_warn++;
            dust_log("[GLES2] UniformLoc miss: prog=%u '%s'->'%s' = %d",
                     (unsigned)program, name ? name : "(null)", used_name ? used_name : "(null)", (int)loc);
        }
    }
    gl_unlock_ctx();
    return loc;
#else
    (void)program; (void)name;
    return 0;
#endif
}
WRAP_RET_1(GLboolean, glIsProgram, GLuint, GL_TRUE)
WRAP_RET_1(GLboolean, glIsShader, GLuint, GL_TRUE)
static void shim_glLinkProgram(GLuint program) {
#ifdef __vita__
    if (!g_gles2_inited) return;
    gl_lock_ctx(0);
    glLinkProgram(program);
    GLint status = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    if (!status) {
        char log_buf[512];
        GLsizei log_len = 0;
        memset(log_buf, 0, sizeof(log_buf));
        glGetProgramInfoLog(program, (GLsizei)(sizeof(log_buf) - 1), &log_len, log_buf);
        dust_log("[GLES2] Program %u link FAILED: %s", (unsigned)program, log_buf);
    }
    gl_unlock_ctx();
#else
    (void)program;
#endif
}
static void shim_glPixelStorei(GLenum pname, GLint param) {
    if (pname == 0x0CF5u /* GL_UNPACK_ALIGNMENT */ ||
        pname == 0x0D05u /* GL_PACK_ALIGNMENT */) {
        return;
    }
#ifdef __vita__
    if (g_gles2_inited) {
        gl_lock_ctx(0);
        glPixelStorei(pname, param);
        gl_unlock_ctx();
    }
#else
    (void)pname; (void)param;
#endif
}
static void shim_glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                              GLenum format, GLenum type, GLvoid *pixels) {
#ifdef __vita__
    if (!g_gles2_inited) return;
    gl_lock_ctx(1);
    glReadPixels(x, y, width, height, format, type, pixels);
    gl_unlock_ctx();
#else
    (void)x; (void)y; (void)width; (void)height; (void)format; (void)type; (void)pixels;
#endif
}
static GLsizei g_screen_vp_src_w = 0;
static GLsizei g_screen_vp_src_h = 0;

static void shim_glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    int is_bg = gl_lock_ctx(0);
    GLuint cur_fbo = gl_cur_ctx()->bound_fbo;
    int is_screen = (cur_fbo == 0 || (g_eagl_screen_fbo != 0 && cur_fbo == g_eagl_screen_fbo));
    if (is_screen && g_screen_vp_src_w > 0 && g_screen_vp_src_h > 0 &&
        (g_screen_vp_src_w != 960 || g_screen_vp_src_h != 544)) {
        x      = (GLint)((int64_t)x * 960 / g_screen_vp_src_w);
        y      = (GLint)((int64_t)y * 544 / g_screen_vp_src_h);
        width  = (GLsizei)((int64_t)width * 960 / g_screen_vp_src_w);
        height = (GLsizei)((int64_t)height * 544 / g_screen_vp_src_h);
    }
#ifdef __vita__
    if (!is_bg) {
        if (!g_gl_cache.sc_valid ||
            g_gl_cache.sc_x != x || g_gl_cache.sc_y != y ||
            g_gl_cache.sc_w != width || g_gl_cache.sc_h != height) {
            g_gl_cache.sc_valid = 1;
            g_gl_cache.sc_dirty = 1;
            g_gl_cache.sc_x = x; g_gl_cache.sc_y = y;
            g_gl_cache.sc_w = width; g_gl_cache.sc_h = height;
        }
    } else {
        g_gl_cache.sc_valid = 0;
        g_gl_cache.sc_dirty = 0;
        if (g_gles2_inited) glScissor(x, y, width, height);
    }
#else
    (void)is_bg; (void)x; (void)y; (void)width; (void)height;
#endif
    gl_unlock_ctx();
}
WRAP_VOID_3(glStencilFunc, GLenum, GLint, GLuint)
WRAP_VOID_4(glStencilFuncSeparate, GLenum, GLenum, GLint, GLuint)
WRAP_VOID_1(glStencilMask, GLuint)
WRAP_VOID_3(glStencilOp, GLenum, GLenum, GLenum)
WRAP_VOID_4(glStencilOpSeparate, GLenum, GLenum, GLenum, GLenum)
static void shim_glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                 GLsizei width, GLsizei height, GLenum format, GLenum type,
                                 const GLvoid *pixels) {
    if (level > 0 || width <= 0 || height <= 0) return;
    gl_lock_ctx(0);
    dust_gl_ctx_t *ctx = gl_cur_ctx();
    uint32_t u = (ctx->active_tex >= 0x84C0u && ctx->active_tex < 0x84C0u + DUST_GL_MAX_TEX_UNITS)
                     ? (ctx->active_tex - 0x84C0u) : 0u;
    GLint up_x = xoffset, up_y = yoffset;
    GLsizei up_w = width, up_h = height;
    const GLvoid *up_pix = pixels;
    if (target == 0x0DE1u && gl_tex_is_downscaled(ctx->bound_tex_2d[u]) &&
        format == 0x1908u && type == 0x1401u && pixels != NULL) {
        const void *scaled = gl_downscale_rgba2x2_locked(pixels, width, height, &up_w, &up_h);
        if (scaled) {
            up_x = xoffset >> 1;
            up_y = yoffset >> 1;
            up_pix = scaled;
        }
    }
#ifdef __vita__
    glTexSubImage2D(target, level, up_x, up_y, up_w, up_h, format, type, up_pix);
#else
    (void)target; (void)up_x; (void)up_y; (void)up_w; (void)up_h; (void)format; (void)type; (void)up_pix;
#endif
    gl_unlock_ctx();
}
WRAP_VOID_2(glUniform1i, GLint, GLint)
static void shim_glUniform4fv(GLint location, GLsizei count, const GLfloat *value) {
#ifdef __vita__
    int is_bg = gl_lock_ctx(0);
    if (g_trace_active && !is_bg && g_trace_lines < 240u && value) {
        g_trace_lines++;
        if (count >= 5) {
            dust_log("[GLTRACE] Uniform4fv(prog=%u loc=%d cnt=%d v0=(%.2f,%.2f,%.2f,%.2f) v1=%.2f v2=%.2f v3=%.2f v4=%.2f)",
                     (unsigned)g_cur_prog, (int)location, (int)count,
                     (double)value[0], (double)value[1], (double)value[2], (double)value[3],
                     (double)value[4], (double)value[8], (double)value[12], (double)value[16]);
        } else {
            dust_log("[GLTRACE] Uniform4fv(prog=%u loc=%d cnt=%d v0=(%.2f,%.2f,%.2f,%.2f))",
                     (unsigned)g_cur_prog, (int)location, (int)count,
                     (double)value[0], (double)value[1], (double)value[2], (double)value[3]);
        }
    }
    glUniform4fv(location, count, value);
    gl_unlock_ctx();
#else
    (void)location; (void)count; (void)value;
#endif
}
static void shim_glUseProgram(GLuint program) {
#ifdef __vita__
    int is_bg = gl_lock_ctx(0);
    if (!is_bg) {
        if (g_gl_cache.prog_valid && g_gl_cache.prog == program) {
            gl_unlock_ctx();
            return;
        }
        g_gl_cache.prog_valid = 1;
        g_gl_cache.prog = program;
        g_cur_prog = program;
    } else {
        g_gl_cache.prog_valid = 0;
    }
    if (g_trace_active && !is_bg && g_trace_lines < 240u) {
        g_trace_lines++;
        dust_log("[GLTRACE] UseProgram(%u)", (unsigned)program);
    }
    glUseProgram(program);
    gl_unlock_ctx();
#else
    (void)program;
#endif
}
static void shim_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const GLvoid *pointer) {
#ifdef __vita__
    int is_bg = gl_lock_ctx(0);
    if (!is_bg && index < 4u) {
        g_tr_vptr[index] = pointer;
        g_tr_vstride[index] = stride;
    }
    glVertexAttribPointer(index, size, type, normalized, stride, pointer);
    gl_unlock_ctx();
#else
    (void)index; (void)size; (void)type; (void)normalized; (void)stride; (void)pointer;
#endif
}
static void shim_glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    int is_bg = gl_lock_ctx(0);
    GLuint cur_fbo = gl_cur_ctx()->bound_fbo;
    int is_screen = (cur_fbo == 0 || (g_eagl_screen_fbo != 0 && cur_fbo == g_eagl_screen_fbo));
    if (is_screen && x == 0 && y == 0 && width >= 400 && width < 960 && height >= 240 && height < 544) {
        /* Dust iOS (iPad2,1 profile) renders its final backbuffer pass at 762x432
         * relying on CAEAGLLayer hardware scaling to fill the screen. Stretch the
         * screen FBO viewport to native PS Vita 960x544 while keeping offscreen
         * render targets at their low-VRAM 762x432 size. */
        g_screen_vp_src_w = width;
        g_screen_vp_src_h = height;
        width = 960;
        height = 544;
    } else if (is_screen && width == 960 && height == 544) {
        g_screen_vp_src_w = 960;
        g_screen_vp_src_h = 544;
    }
#ifdef __vita__
    if (!is_bg) {
        if (!g_gl_cache.vp_valid ||
            g_gl_cache.vp_x != x || g_gl_cache.vp_y != y ||
            g_gl_cache.vp_w != width || g_gl_cache.vp_h != height) {
            g_gl_cache.vp_valid = 1;
            g_gl_cache.vp_dirty = 1;
            g_gl_cache.vp_x = x; g_gl_cache.vp_y = y;
            g_gl_cache.vp_w = width; g_gl_cache.vp_h = height;
        }
    } else {
        g_gl_cache.vp_valid = 0;
        g_gl_cache.vp_dirty = 0;
        if (g_gles2_inited) glViewport(x, y, width, height);
    }
#else
    (void)is_bg; (void)x; (void)y; (void)width; (void)height;
#endif
    gl_unlock_ctx();
}

/* Gen/Create/iv functions with sensible host stub behavior */
static GLuint shim_glCreateProgram(void) {
#ifdef __vita__
    gl_lock_ctx(0);
    GLuint r = glCreateProgram();
    gl_unlock_ctx();
    return r;
#else
    return g_host_next_id++;
#endif
}

static GLuint shim_glCreateShader(GLenum type) {
#ifdef __vita__
    gl_lock_ctx(0);
    GLuint r = glCreateShader(type);
    gl_unlock_ctx();
    return r;
#else
    (void)type;
    return g_host_next_id++;
#endif
}

static void shim_glGenBuffers(GLsizei n, GLuint *buffers) {
#ifdef __vita__
    gl_lock_ctx(0);
    glGenBuffers(n, buffers);
    gl_unlock_ctx();
#else
    if (buffers) for (GLsizei i = 0; i < n; i++) buffers[i] = g_host_next_id++;
#endif
}

static void shim_glGenFramebuffers(GLsizei n, GLuint *framebuffers) {
#ifdef __vita__
    gl_lock_ctx(0);
    glGenFramebuffers(n, framebuffers);
    gl_unlock_ctx();
#else
    if (framebuffers) for (GLsizei i = 0; i < n; i++) framebuffers[i] = g_host_next_id++;
#endif
}

static void shim_glGenRenderbuffers(GLsizei n, GLuint *renderbuffers) {
#ifdef __vita__
    gl_lock_ctx(0);
    glGenRenderbuffers(n, renderbuffers);
    gl_unlock_ctx();
#else
    if (renderbuffers) for (GLsizei i = 0; i < n; i++) renderbuffers[i] = g_host_next_id++;
#endif
}

static void shim_glGenTextures(GLsizei n, GLuint *textures) {
#ifdef __vita__
    gl_lock_ctx(0);
    glGenTextures(n, textures);
    gl_unlock_ctx();
#else
    if (textures) for (GLsizei i = 0; i < n; i++) textures[i] = g_host_next_id++;
#endif
}

static void shim_glGetProgramiv(GLuint program, GLenum pname, GLint *params) {
#ifdef __vita__
    gl_lock_ctx(0);
    glGetProgramiv(program, pname, params);
    gl_unlock_ctx();
#else
    (void)program;
    if (!params) return;
    if (pname == GL_LINK_STATUS) *params = GL_TRUE;
    else *params = 0;
#endif
}

static void shim_glGetShaderiv(GLuint shader, GLenum pname, GLint *params) {
#ifdef __vita__
    gl_lock_ctx(0);
    glGetShaderiv(shader, pname, params);
    gl_unlock_ctx();
#else
    (void)shader;
    if (!params) return;
    if (pname == GL_COMPILE_STATUS) *params = GL_TRUE;
    else *params = 0;
#endif
}

/* ============================================================================
 * Exported Symbol Table (all 91 GLES2 symbols imported by DAET_iOS)
 * ============================================================================ */

/* Apple/EXT framebuffer extensions imported by MonoGame.Framework.dll */
static void shim_glDiscardFramebufferEXT(uint32_t target, int32_t numAttachments, const uint32_t *attachments) {
    (void)target; (void)numAttachments; (void)attachments;
}

static void shim_glRenderbufferStorageMultisampleAPPLE(uint32_t target, int32_t samples,
                                                       uint32_t internalformat,
                                                       int32_t width, int32_t height) {
    (void)samples;
    shim_glRenderbufferStorage(target, internalformat, width, height);
}

static void shim_glResolveMultisampleFramebufferAPPLE(void) {
}

static const dust_sym_t g_gles2_symbols[] = {
    { "_glActiveTexture",                (void *)shim_glActiveTexture },
    { "_glAttachShader",                 (void *)shim_glAttachShader },
    { "_glBindBuffer",                   (void *)shim_glBindBuffer },
    { "_glBindFramebuffer",              (void *)shim_glBindFramebuffer },
    { "_glBindFramebufferOES",           (void *)shim_glBindFramebuffer },
    { "_glBindRenderbuffer",             (void *)shim_glBindRenderbuffer },
    { "_glBindRenderbufferOES",          (void *)shim_glBindRenderbuffer },
    { "_glBindTexture",                  (void *)shim_glBindTexture },
    { "_glBlendColor",                   (void *)shim_glBlendColor },
    { "_glBlendEquationSeparate",        (void *)shim_glBlendEquationSeparate },
    { "_glBlendFuncSeparate",            (void *)shim_glBlendFuncSeparate },
    { "_glBufferData",                   (void *)shim_glBufferData },
    { "_glBufferSubData",                (void *)shim_glBufferSubData },
    { "_glCheckFramebufferStatus",       (void *)shim_glCheckFramebufferStatus },
    { "_glCheckFramebufferStatusOES",    (void *)shim_glCheckFramebufferStatus },
    { "_glClear",                        (void *)shim_glClear },
    { "_glClearColor",                   (void *)shim_glClearColor },
    { "_glClearDepthf",                  (void *)shim_glClearDepthf },
    { "_glClearStencil",                 (void *)shim_glClearStencil },
    { "_glColorMask",                    (void *)shim_glColorMask },
    { "_glCompileShader",                (void *)shim_glCompileShader },
    { "_glCompressedTexImage2D",         (void *)shim_glCompressedTexImage2D },
    { "_glCompressedTexSubImage2D",      (void *)shim_glCompressedTexSubImage2D },
    { "_glCreateProgram",                (void *)shim_glCreateProgram },
    { "_glCreateShader",                 (void *)shim_glCreateShader },
    { "_glCullFace",                     (void *)shim_glCullFace },
    { "_glDeleteBuffers",                (void *)shim_glDeleteBuffers },
    { "_glDeleteFramebuffers",           (void *)shim_glDeleteFramebuffers },
    { "_glDeleteFramebuffersOES",        (void *)shim_glDeleteFramebuffers },
    { "_glDeleteProgram",                (void *)shim_glDeleteProgram },
    { "_glDeleteRenderbuffers",          (void *)shim_glDeleteRenderbuffers },
    { "_glDeleteRenderbuffersOES",       (void *)shim_glDeleteRenderbuffers },
    { "_glDeleteShader",                 (void *)shim_glDeleteShader },
    { "_glDeleteTextures",               (void *)shim_glDeleteTextures },
    { "_glDepthFunc",                    (void *)shim_glDepthFunc },
    { "_glDepthMask",                    (void *)shim_glDepthMask },
    { "_glDepthRangef",                  (void *)shim_glDepthRangef },
    { "_glDetachShader",                 (void *)shim_glDetachShader },
    { "_glDisable",                      (void *)shim_glDisable },
    { "_glDisableVertexAttribArray",     (void *)shim_glDisableVertexAttribArray },
    { "_glDrawArrays",                   (void *)shim_glDrawArrays },
    { "_glDrawElements",                 (void *)shim_glDrawElements },
    { "_glEnable",                       (void *)shim_glEnable },
    { "_glEnableVertexAttribArray",      (void *)shim_glEnableVertexAttribArray },
    { "_glFinish",                       (void *)shim_glFinish },
    { "_glFlush",                        (void *)shim_glFlush },
    { "_glFramebufferRenderbuffer",      (void *)shim_glFramebufferRenderbuffer },
    { "_glFramebufferRenderbufferOES",   (void *)shim_glFramebufferRenderbuffer },
    { "_glFramebufferTexture2D",         (void *)shim_glFramebufferTexture2D },
    { "_glFrontFace",                    (void *)shim_glFrontFace },
    { "_glGenBuffers",                   (void *)shim_glGenBuffers },
    { "_glGenFramebuffers",              (void *)shim_glGenFramebuffers },
    { "_glGenFramebuffersOES",           (void *)shim_glGenFramebuffers },
    { "_glGenRenderbuffers",             (void *)shim_glGenRenderbuffers },
    { "_glGenRenderbuffersOES",          (void *)shim_glGenRenderbuffers },
    { "_glGenTextures",                  (void *)shim_glGenTextures },
    { "_glGenerateMipmap",               (void *)shim_glGenerateMipmap },
    { "_glGetAttribLocation",            (void *)shim_glGetAttribLocation },
    { "_glGetError",                     (void *)shim_glGetError },
    { "_glGetIntegerv",                  (void *)shim_glGetIntegerv },
    { "_glGetProgramInfoLog",            (void *)shim_glGetProgramInfoLog },
    { "_glGetProgramiv",                 (void *)shim_glGetProgramiv },
    { "_glGetRenderbufferParameteriv",   (void *)shim_glGetRenderbufferParameteriv },
    { "_glGetRenderbufferParameterivOES",(void *)shim_glGetRenderbufferParameteriv },
    { "_glGetShaderInfoLog",             (void *)shim_glGetShaderInfoLog },
    { "_glGetShaderiv",                  (void *)shim_glGetShaderiv },
    { "_glGetString",                    (void *)shim_glGetString },
    { "_glGetUniformLocation",           (void *)shim_glGetUniformLocation },
    { "_glIsProgram",                    (void *)shim_glIsProgram },
    { "_glIsShader",                     (void *)shim_glIsShader },
    { "_glLinkProgram",                  (void *)shim_glLinkProgram },
    { "_glPixelStorei",                  (void *)shim_glPixelStorei },
    { "_glPolygonOffset",                (void *)shim_glPolygonOffset },
    { "_glReadPixels",                   (void *)shim_glReadPixels },
    { "_glRenderbufferStorage",          (void *)shim_glRenderbufferStorage },
    { "_glScissor",                      (void *)shim_glScissor },
    { "_glShaderSource",                 (void *)shim_glShaderSource },
    { "_glStencilFunc",                  (void *)shim_glStencilFunc },
    { "_glStencilFuncSeparate",          (void *)shim_glStencilFuncSeparate },
    { "_glStencilMask",                  (void *)shim_glStencilMask },
    { "_glStencilOp",                    (void *)shim_glStencilOp },
    { "_glStencilOpSeparate",            (void *)shim_glStencilOpSeparate },
    { "_glTexImage2D",                   (void *)shim_glTexImage2D },
    { "_glTexParameterf",                (void *)shim_glTexParameterf },
    { "_glTexParameteri",                (void *)shim_glTexParameteri },
    { "_glTexSubImage2D",                (void *)shim_glTexSubImage2D },
    { "_glUniform1i",                    (void *)shim_glUniform1i },
    { "_glUniform4fv",                   (void *)shim_glUniform4fv },
    { "_glUseProgram",                   (void *)shim_glUseProgram },
    { "_glVertexAttribPointer",          (void *)shim_glVertexAttribPointer },
    { "_glViewport",                     (void *)shim_glViewport },
    { "_glDiscardFramebufferEXT",        (void *)shim_glDiscardFramebufferEXT },
    { "_glRenderbufferStorageMultisampleAPPLE", (void *)shim_glRenderbufferStorageMultisampleAPPLE },
    { "_glResolveMultisampleFramebufferAPPLE",  (void *)shim_glResolveMultisampleFramebufferAPPLE },
};

const dust_sym_t *dust_get_gles2_symbols(size_t *count) {
    if (count) {
        *count = sizeof(g_gles2_symbols) / sizeof(g_gles2_symbols[0]);
    }
    return g_gles2_symbols;
}
