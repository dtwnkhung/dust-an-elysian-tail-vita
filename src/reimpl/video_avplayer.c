/*
 * video_avplayer.c — CoreVideo GLES texture cache + SceAvPlayer H.264 backend
 *                    for Dust: An Elysian Tail (PS Vita)
 *
 * - Exports all 7 _CVOpenGLESTextureCache* / _CVOpenGLESTexture* symbols imported by DAET_iOS
 * - Decodes 960x544 H.264 .mp4 cutscenes via SceAvPlayer into a vitaGL RGBA8888 texture
 * - Outputs cutscene audio via sceAudioOut on a dedicated pump thread
 * - Supports clean skip on Start or Cross button press
 * - Registers AVPlayer / AVPlayerItem / AVPlayerItemVideoOutput / AVURLAsset ObjC classes
 * - Clean #ifndef __vita__ host stub mode for macOS/Linux unit testing
 */

#include "reimpl/video_avplayer.h"
#include "reimpl/input_mfi.h"
#include "objc/objc_runtime.h"
#include "objc/foundation_shim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <malloc.h>
#include <vitaGL.h>
#include <psp2/audioout.h>
#include <psp2/avplayer.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif
#endif

#define DUST_GL_TEXTURE_2D 0x0DE1u
#define DUST_VIDEO_MAX_W   960
#define DUST_VIDEO_MAX_H   544
#define MAX_TEX_ALLOCS     32
#define CV_OBJ_MAGIC_CACHE 0x43564348u /* 'CVCH' */
#define CV_OBJ_MAGIC_TEX   0x43565458u /* 'CVTX' */
#define CV_OBJ_MAGIC_BUF   0x43564246u /* 'CVBF' */

typedef int32_t CVReturn;
typedef void   *CFAllocatorRef;
typedef void   *CFDictionaryRef;
typedef void   *CVEAGLContext;
typedef void   *CVImageBufferRef;

typedef struct {
    uint32_t magic;
    int      refcount;
} dust_cv_tex_cache_t;

typedef struct {
    uint32_t magic;
    uint32_t gl_tex_id;
    uint32_t target;
    int      width;
    int      height;
    int      flipped;
} dust_cv_tex_t;

typedef struct {
    uint32_t magic;
    uint32_t gl_tex_id;
    int      width;
    int      height;
} dust_cv_pixel_buf_t;

/* Singleton video player state */
typedef struct {
    int      inited;
    volatile int playing;
    volatile int paused;
    float    volume;
    char     path[320];

    int      tex_w;
    int      tex_h;
    uint32_t gl_tex_id;
    uint8_t *rgba_buf;
    size_t   rgba_cap;
    int      has_new_frame;

    dust_cv_pixel_buf_t pixel_buf;

#ifdef __vita__
    int               avp_mod_loaded;
    SceAvPlayerHandle avp;
    SceUID            audio_tid;
    volatile int      audio_stop;
#endif
} dust_video_state_t;

static dust_video_state_t g_vid;

#ifdef __vita__
static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}
#endif

/* ============================================================================
 * Vita SceAvPlayer memory / NV12 / audio helpers
 * ============================================================================ */

#ifdef __vita__

typedef struct {
    void  *ptr;
    SceUID uid;
} avp_tex_mem_t;

static avp_tex_mem_t        g_tex_recs[MAX_TEX_ALLOCS];
static SceKernelLwMutexWork g_tex_mtx;
static int                  g_tex_mtx_inited = 0;

static void ensure_tex_mtx(void) {
    if (!g_tex_mtx_inited) {
        sceKernelCreateLwMutex(&g_tex_mtx, "dust_vid_tex_mtx", 0, 0, NULL);
        g_tex_mtx_inited = 1;
    }
}

static inline int avp_handle_valid(SceAvPlayerHandle h) {
    uint32_t u = (uint32_t)h;
    return u != 0u && u != 0xFFFFFFFFu && (u < 0x80000000u || u >= 0x81000000u);
}

static void *avp_alloc(void *arg, uint32_t alignment, uint32_t size) {
    (void)arg;
    uint32_t a = 16;
    while (a < alignment && a < 4096u) a <<= 1;
    if (size == 0) size = 16;
    return memalign(a, size);
}

static void avp_free(void *arg, void *ptr) {
    (void)arg;
    free(ptr);
}

static void *avp_alloc_tex(void *arg, uint32_t alignment, uint32_t size) {
    (void)arg;
    ensure_tex_mtx();
    uint32_t align = alignment < 256 ? 256 : alignment;
    uint32_t alloc_sz = (size + align - 1u) & ~(align - 1u);
    if (alloc_sz < 4096u) alloc_sz = 4096u;

    /*
     * Keep SceAvPlayer decode surfaces OUT of USER_CDRAM_RW so vitaGL retains
     * 100% of CDRAM for PVRTC atlases and FBOs during cutscene transitions.
     * Prefer 26 MB PHYCONT_NC_RW first, then fall back to USER_RW.
     */
    uint32_t phy_sz = (alloc_sz + 0xFFFFFu) & ~0xFFFFFu;
    SceUID uid = sceKernelAllocMemBlock("dust_avp_tex", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, phy_sz, NULL);
    if (uid < 0) {
        uint32_t rw_sz = (alloc_sz + 0xFFFu) & ~0xFFFu;
        uid = sceKernelAllocMemBlock("dust_avp_tex", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, rw_sz, NULL);
    }
    if (uid < 0) {
        dust_log("[VIDEO] avp_alloc_tex(%u) failed: 0x%08x", (unsigned)size, (unsigned)uid);
        return NULL;
    }

    void *base = NULL;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 || !base) {
        sceKernelFreeMemBlock(uid);
        return NULL;
    }

    sceKernelLockLwMutex(&g_tex_mtx, 1, NULL);
    for (int i = 0; i < MAX_TEX_ALLOCS; i++) {
        if (!g_tex_recs[i].ptr) {
            g_tex_recs[i].ptr = base;
            g_tex_recs[i].uid = uid;
            break;
        }
    }
    sceKernelUnlockLwMutex(&g_tex_mtx, 1);
    return base;
}

static void avp_free_tex(void *arg, void *ptr) {
    (void)arg;
    if (!ptr) return;
    ensure_tex_mtx();
    SceUID uid = -1;
    sceKernelLockLwMutex(&g_tex_mtx, 1, NULL);
    for (int i = 0; i < MAX_TEX_ALLOCS; i++) {
        if (g_tex_recs[i].ptr == ptr) {
            uid = g_tex_recs[i].uid;
            g_tex_recs[i].ptr = NULL;
            g_tex_recs[i].uid = -1;
            break;
        }
    }
    sceKernelUnlockLwMutex(&g_tex_mtx, 1);
    if (uid >= 0) {
        sceKernelFreeMemBlock(uid);
    }
}

static int ensure_avplayer_module(void) {
    if (g_vid.avp_mod_loaded > 0) return 0;
    if (g_vid.avp_mod_loaded < 0) return -1;
    int rc = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
    if (rc < 0 && (uint32_t)rc != 0x805A1004u) {
        dust_log("[VIDEO] sceSysmoduleLoadModule(AVPLAYER) failed: 0x%08x", (unsigned)rc);
        g_vid.avp_mod_loaded = -1;
        return -1;
    }
    g_vid.avp_mod_loaded = 1;
    return 0;
}

static void convert_nv12_to_rgba(const uint8_t *nv12, int src_w, int src_h,
                                 uint8_t *dst, int dst_w, int dst_h) {
    int y_stride = (src_w + 15) & ~15;
    const uint8_t *y_plane  = nv12;
    const uint8_t *uv_plane = nv12 + (size_t)y_stride * (size_t)src_h;

    if (src_w == dst_w && src_h == dst_h && (dst_w & 1) == 0) {
        for (int dy = 0; dy < dst_h; dy++) {
            const uint8_t *y_row  = y_plane + (size_t)dy * (size_t)y_stride;
            const uint8_t *uv_row = uv_plane + (size_t)(dy >> 1) * (size_t)y_stride;
            uint8_t *out = dst + (size_t)dy * (size_t)dst_w * 4u;
            int x = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            if ((dst_w & 15) == 0) {
                uint8x8_t y16  = vdup_n_u8(16);
                uint8x8_t a255 = vdup_n_u8(255);
                int16x8_t c128 = vdupq_n_s16(128);
                for (; x + 16 <= dst_w; x += 16) {
                    uint8x16_t y16_px = vld1q_u8(y_row + x);
                    uint8x8x2_t uv = vld2_u8(uv_row + x);
                    uint8x8x2_t uu = vzip_u8(uv.val[0], uv.val[0]);
                    uint8x8x2_t vv = vzip_u8(uv.val[1], uv.val[1]);

                    {
                        int16x8_t ys = vreinterpretq_s16_u16(vmovl_u8(vqsub_u8(vget_low_u8(y16_px), y16)));
                        int16x8_t us = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uu.val[0])), c128);
                        int16x8_t vs = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vv.val[0])), c128);
                        int16x8_t c  = vmulq_n_s16(ys, 75);
                        int16x8_t r16 = vqaddq_s16(c, vmulq_n_s16(vs, 102));
                        int16x8_t g16 = vqaddq_s16(c, vaddq_s16(vmulq_n_s16(us, -25), vmulq_n_s16(vs, -52)));
                        int16x8_t b16 = vqaddq_s16(c, vmulq_n_s16(us, 129));
                        uint8x8x4_t rgba;
                        rgba.val[0] = vqmovun_s16(vrshrq_n_s16(r16, 6));
                        rgba.val[1] = vqmovun_s16(vrshrq_n_s16(g16, 6));
                        rgba.val[2] = vqmovun_s16(vrshrq_n_s16(b16, 6));
                        rgba.val[3] = a255;
                        vst4_u8(out, rgba);
                    }
                    {
                        int16x8_t ys = vreinterpretq_s16_u16(vmovl_u8(vqsub_u8(vget_high_u8(y16_px), y16)));
                        int16x8_t us = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(uu.val[1])), c128);
                        int16x8_t vs = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vv.val[1])), c128);
                        int16x8_t c  = vmulq_n_s16(ys, 75);
                        int16x8_t r16 = vqaddq_s16(c, vmulq_n_s16(vs, 102));
                        int16x8_t g16 = vqaddq_s16(c, vaddq_s16(vmulq_n_s16(us, -25), vmulq_n_s16(vs, -52)));
                        int16x8_t b16 = vqaddq_s16(c, vmulq_n_s16(us, 129));
                        uint8x8x4_t rgba;
                        rgba.val[0] = vqmovun_s16(vrshrq_n_s16(r16, 6));
                        rgba.val[1] = vqmovun_s16(vrshrq_n_s16(g16, 6));
                        rgba.val[2] = vqmovun_s16(vrshrq_n_s16(b16, 6));
                        rgba.val[3] = a255;
                        vst4_u8(out + 32, rgba);
                    }
                    out += 64;
                }
            }
#endif
            for (; x < dst_w; x += 2) {
                int u = (int)uv_row[x + 0] - 128;
                int v = (int)uv_row[x + 1] - 128;
                int rv  = 409 * v + 128;
                int guv = -100 * u - 208 * v + 128;
                int bu  = 516 * u + 128;

                int y0 = (int)y_row[x + 0] - 16;
                int c0 = (y0 < 0 ? 0 : y0) * 298;
                out[0] = clamp_u8((c0 + rv) >> 8);
                out[1] = clamp_u8((c0 + guv) >> 8);
                out[2] = clamp_u8((c0 + bu) >> 8);
                out[3] = 255;

                int y1 = (int)y_row[x + 1] - 16;
                int c1 = (y1 < 0 ? 0 : y1) * 298;
                out[4] = clamp_u8((c1 + rv) >> 8);
                out[5] = clamp_u8((c1 + guv) >> 8);
                out[6] = clamp_u8((c1 + bu) >> 8);
                out[7] = 255;
                out += 8;
            }
        }
        return;
    }

    uint32_t x_step = ((uint32_t)src_w << 16) / (uint32_t)dst_w;
    for (int dy = 0; dy < dst_h; dy++) {
        int sy = (dy * src_h) / dst_h;
        const uint8_t *y_row  = y_plane + (size_t)sy * (size_t)y_stride;
        const uint8_t *uv_row = uv_plane + (size_t)(sy >> 1) * (size_t)y_stride;
        uint8_t *out = dst + (size_t)dy * (size_t)dst_w * 4u;

        uint32_t x_acc = 0;
        for (int dx = 0; dx < dst_w; dx++) {
            int sx = (int)(x_acc >> 16);
            x_acc += x_step;
            int y = (int)y_row[sx] - 16;
            int uv_idx = sx & ~1;
            int u = (int)uv_row[uv_idx + 0] - 128;
            int v = (int)uv_row[uv_idx + 1] - 128;
            int c = (y < 0 ? 0 : y) * 298;
            out[0] = clamp_u8((c + 409 * v + 128) >> 8);
            out[1] = clamp_u8((c - 100 * u - 208 * v + 128) >> 8);
            out[2] = clamp_u8((c + 516 * u + 128) >> 8);
            out[3] = 255;
            out += 4;
        }
    }
}

static int avp_audio_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    int port = -1;
    uint32_t cur_sr = 0;
    int cur_ch = 0;
    uint32_t cur_aligned = 0;
    uint8_t *pcm_stage = (uint8_t *)memalign(64, 4096u * 4u);

    while (!g_vid.audio_stop && avp_handle_valid(g_vid.avp)) {
        if (!g_vid.playing || g_vid.paused) {
            sceKernelDelayThread(10000);
            continue;
        }
        SceAvPlayerFrameInfo ainfo;
        memset(&ainfo, 0, sizeof(ainfo));
        if (sceAvPlayerGetAudioData(g_vid.avp, &ainfo) && ainfo.pData && ainfo.details.audio.size > 0) {
            uint32_t sr = ainfo.details.audio.sampleRate ? ainfo.details.audio.sampleRate : 44100u;
            int ch = (ainfo.details.audio.channelCount == 1) ? 1 : 2;
            uint32_t frames = ainfo.details.audio.size / (uint32_t)(ch * 2);
            if (frames < 64) frames = 64;
            if (frames > 4096) frames = 4096;
            uint32_t aligned = (frames + 63u) & ~63u;
            if (aligned > 4096) aligned = 4096;

            if (port < 0 || sr != cur_sr || ch != cur_ch || aligned != cur_aligned) {
                if (port >= 0) sceAudioOutReleasePort(port);
                int mode = (ch == 1) ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
                port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, aligned, sr, mode);
                if (port >= 0) {
                    int vol = (int)(g_vid.volume * 32767.0f);
                    if (vol < 0) vol = 0;
                    if (vol > 32767) vol = 32767;
                    int vols[2] = { vol, vol };
                    sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);
                    cur_sr = sr;
                    cur_ch = ch;
                    cur_aligned = aligned;
                }
            }
            if (port >= 0 && pcm_stage) {
                uint32_t need_bytes = cur_aligned * (uint32_t)(cur_ch * 2);
                uint32_t copy_bytes = ainfo.details.audio.size;
                if (copy_bytes > need_bytes) copy_bytes = need_bytes;
                memcpy(pcm_stage, ainfo.pData, copy_bytes);
                if (copy_bytes < need_bytes) {
                    memset(pcm_stage + copy_bytes, 0, need_bytes - copy_bytes);
                }
                sceAudioOutOutput(port, pcm_stage);
            }
        } else {
            sceKernelDelayThread(5000);
        }
    }

    if (port >= 0) {
        sceAudioOutReleasePort(port);
    }
    free(pcm_stage);
    return 0;
}

#endif /* __vita__ */

/* ============================================================================
 * Public C playback backend API
 * ============================================================================ */

int dust_video_play(const char *path) {
    if (!path || !path[0]) {
        return -1;
    }
    dust_video_stop();

    snprintf(g_vid.path, sizeof(g_vid.path), "%s", path);
    g_vid.paused = 0;
    g_vid.has_new_frame = 0;

#ifdef __vita__
    if (ensure_avplayer_module() < 0) {
        return -1;
    }

    SceIoStat st;
    if (sceIoGetstat(g_vid.path, &st) < 0) {
        /* Try prepending ux0:data/dust/ if a relative path was passed */
        char alt[320];
        snprintf(alt, sizeof(alt), "ux0:data/dust/%s", path);
        if (sceIoGetstat(alt, &st) >= 0) {
            snprintf(g_vid.path, sizeof(g_vid.path), "%s", alt);
        } else {
            dust_log("[VIDEO] File not found: %s", g_vid.path);
            return -1;
        }
    }

    SceAvPlayerInitData init_data;
    memset(&init_data, 0, sizeof(init_data));
    init_data.memoryReplacement.allocate        = avp_alloc;
    init_data.memoryReplacement.deallocate      = avp_free;
    init_data.memoryReplacement.allocateTexture = avp_alloc_tex;
    init_data.memoryReplacement.deallocateTexture = avp_free_tex;
    init_data.basePriority                      = 0xA0;
    init_data.numOutputVideoFrameBuffers        = 2;
    init_data.autoStart                         = GL_TRUE;

    g_vid.avp = sceAvPlayerInit(&init_data);
    if (!avp_handle_valid(g_vid.avp)) {
        dust_log("[VIDEO] sceAvPlayerInit failed: 0x%08x", (unsigned)g_vid.avp);
        g_vid.avp = 0;
        return -1;
    }

    int rc = sceAvPlayerAddSource(g_vid.avp, g_vid.path);
    if (rc < 0) {
        dust_log("[VIDEO] sceAvPlayerAddSource(\"%s\") failed: 0x%08x", g_vid.path, (unsigned)rc);
        sceAvPlayerClose(g_vid.avp);
        g_vid.avp = 0;
        return -1;
    }

    if (g_vid.gl_tex_id == 0) {
        glGenTextures(1, &g_vid.gl_tex_id);
        glBindTexture(GL_TEXTURE_2D, g_vid.gl_tex_id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    g_vid.playing = 1;
    g_vid.audio_stop = 0;
    g_vid.audio_tid = sceKernelCreateThread("dust_vid_audio", avp_audio_thread, 0x70, 0x10000, 0,
                                            SCE_KERNEL_CPU_MASK_USER_1, NULL);
    if (g_vid.audio_tid >= 0) {
        sceKernelStartThread(g_vid.audio_tid, 0, NULL);
    }
    dust_log("[VIDEO] Playing \"%s\"", g_vid.path);
#else
    g_vid.tex_w = DUST_VIDEO_MAX_W;
    g_vid.tex_h = DUST_VIDEO_MAX_H;
    if (g_vid.gl_tex_id == 0) g_vid.gl_tex_id = 1;
    g_vid.playing = 1;
    g_vid.has_new_frame = 1;
    dust_log("[VIDEO] Host stub playing \"%s\"", g_vid.path);
#endif

    g_vid.pixel_buf.magic     = CV_OBJ_MAGIC_BUF;
    g_vid.pixel_buf.gl_tex_id = g_vid.gl_tex_id;
    g_vid.pixel_buf.width     = g_vid.tex_w ? g_vid.tex_w : DUST_VIDEO_MAX_W;
    g_vid.pixel_buf.height    = g_vid.tex_h ? g_vid.tex_h : DUST_VIDEO_MAX_H;
    return 0;
}

void dust_video_stop(void) {
    g_vid.playing = 0;
    g_vid.paused = 0;
    g_vid.has_new_frame = 0;

#ifdef __vita__
    g_vid.audio_stop = 1;
    if (g_vid.audio_tid >= 0) {
        SceUInt timeout = 500000;
        sceKernelWaitThreadEnd(g_vid.audio_tid, NULL, &timeout);
        sceKernelDeleteThread(g_vid.audio_tid);
        g_vid.audio_tid = -1;
    }
    if (avp_handle_valid(g_vid.avp)) {
        sceAvPlayerStop(g_vid.avp);
        sceAvPlayerClose(g_vid.avp);
        g_vid.avp = 0;
    }
#endif
}

int dust_video_update(void) {
    if (!g_vid.playing) {
        return 0;
    }

    /* Allow clean cutscene skip on Start or Cross */
    const dust_input_state_t *inp = dust_input_get_state();
    if (inp && (inp->pressed_edge & (DUST_BTN_START | DUST_BTN_CROSS))) {
        dust_log("[VIDEO] Cutscene skipped by user (Start/Cross)");
        dust_video_stop();
        return 0;
    }

#ifdef __vita__
    if (!avp_handle_valid(g_vid.avp) || !sceAvPlayerIsActive(g_vid.avp)) {
        dust_video_stop();
        return 0;
    }

    SceAvPlayerFrameInfo vinfo;
    memset(&vinfo, 0, sizeof(vinfo));
    if (sceAvPlayerGetVideoData(g_vid.avp, &vinfo) && vinfo.pData) {
        int src_w = (int)vinfo.details.video.width;
        int src_h = (int)vinfo.details.video.height;
        if (src_w > 0 && src_h > 0) {
            int dst_w = (src_w > DUST_VIDEO_MAX_W) ? DUST_VIDEO_MAX_W : src_w;
            int dst_h = (src_h > DUST_VIDEO_MAX_H) ? DUST_VIDEO_MAX_H : src_h;
            size_t need = (size_t)dst_w * (size_t)dst_h * 4u;
            if (need > g_vid.rgba_cap) {
                uint8_t *nb = (uint8_t *)realloc(g_vid.rgba_buf, need);
                if (!nb) return 0;
                g_vid.rgba_buf = nb;
                g_vid.rgba_cap = need;
            }

            convert_nv12_to_rgba((const uint8_t *)vinfo.pData, src_w, src_h,
                                 g_vid.rgba_buf, dst_w, dst_h);

            glBindTexture(GL_TEXTURE_2D, g_vid.gl_tex_id);
            if (dst_w != g_vid.tex_w || dst_h != g_vid.tex_h) {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, dst_w, dst_h, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, g_vid.rgba_buf);
                g_vid.tex_w = dst_w;
                g_vid.tex_h = dst_h;
            } else {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, dst_w, dst_h,
                                GL_RGBA, GL_UNSIGNED_BYTE, g_vid.rgba_buf);
            }

            g_vid.pixel_buf.gl_tex_id = g_vid.gl_tex_id;
            g_vid.pixel_buf.width     = dst_w;
            g_vid.pixel_buf.height    = dst_h;
            g_vid.has_new_frame       = 1;
            return 1;
        }
    }
    return 0;
#else
    return g_vid.has_new_frame;
#endif
}

int dust_video_is_playing(void) {
    return g_vid.playing ? 1 : 0;
}

uint32_t dust_video_get_texture(void) {
    return g_vid.gl_tex_id;
}

/* ============================================================================
 * CoreVideo OpenGL ES Texture Cache API (all 7 imported symbols)
 * ============================================================================ */

static CVReturn shim_CVOpenGLESTextureCacheCreate(CFAllocatorRef allocator,
                                                  CFDictionaryRef cacheAttributes,
                                                  CVEAGLContext eaglContext,
                                                  CFDictionaryRef textureAttributes,
                                                  dust_cv_tex_cache_t **cacheOut) {
    (void)allocator; (void)cacheAttributes; (void)eaglContext; (void)textureAttributes;
    if (!cacheOut) return -6661; /* kCVReturnInvalidArgument */
    dust_cv_tex_cache_t *c = (dust_cv_tex_cache_t *)calloc(1, sizeof(*c));
    if (!c) return -6662; /* kCVReturnAllocationFailed */
    c->magic = CV_OBJ_MAGIC_CACHE;
    c->refcount = 1;
    *cacheOut = c;
    return 0; /* kCVReturnSuccess */
}

static CVReturn shim_CVOpenGLESTextureCacheCreateTextureFromImage(CFAllocatorRef allocator,
                                                                  dust_cv_tex_cache_t *textureCache,
                                                                  CVImageBufferRef sourceImage,
                                                                  CFDictionaryRef textureAttributes,
                                                                  uint32_t target,
                                                                  int32_t internalFormat,
                                                                  int32_t width,
                                                                  int32_t height,
                                                                  uint32_t format,
                                                                  uint32_t type,
                                                                  size_t planeIndex,
                                                                  dust_cv_tex_t **textureOut) {
    (void)allocator; (void)textureCache; (void)textureAttributes;
    (void)internalFormat; (void)format; (void)type; (void)planeIndex;
    if (!textureOut) return -6661;

    dust_cv_tex_t *t = (dust_cv_tex_t *)calloc(1, sizeof(*t));
    if (!t) return -6662;

    t->magic   = CV_OBJ_MAGIC_TEX;
    t->target  = target ? target : DUST_GL_TEXTURE_2D;
    t->width   = width;
    t->height  = height;
    t->flipped = 1;

    if (sourceImage) {
        dust_cv_pixel_buf_t *pb = (dust_cv_pixel_buf_t *)sourceImage;
        if (pb->magic == CV_OBJ_MAGIC_BUF) {
            t->gl_tex_id = pb->gl_tex_id;
            if (pb->width > 0)  t->width  = pb->width;
            if (pb->height > 0) t->height = pb->height;
        }
    }
    if (t->gl_tex_id == 0) {
        t->gl_tex_id = g_vid.gl_tex_id;
    }

    *textureOut = t;
    return 0;
}

static void shim_CVOpenGLESTextureCacheFlush(dust_cv_tex_cache_t *textureCache, uint64_t options) {
    (void)textureCache;
    (void)options;
}

static void shim_CVOpenGLESTextureGetCleanTexCoords(dust_cv_tex_t *image,
                                                    float lowerLeft[2],
                                                    float lowerRight[2],
                                                    float upperRight[2],
                                                    float upperLeft[2]) {
    (void)image;
    if (lowerLeft)  { lowerLeft[0]  = 0.0f; lowerLeft[1]  = 0.0f; }
    if (lowerRight) { lowerRight[0] = 1.0f; lowerRight[1] = 0.0f; }
    if (upperRight) { upperRight[0] = 1.0f; upperRight[1] = 1.0f; }
    if (upperLeft)  { upperLeft[0]  = 0.0f; upperLeft[1]  = 1.0f; }
}

static uint32_t shim_CVOpenGLESTextureGetName(dust_cv_tex_t *image) {
    if (!image || image->magic != CV_OBJ_MAGIC_TEX) return 0;
    return image->gl_tex_id;
}

static uint32_t shim_CVOpenGLESTextureGetTarget(dust_cv_tex_t *image) {
    if (!image || image->magic != CV_OBJ_MAGIC_TEX) return DUST_GL_TEXTURE_2D;
    return image->target ? image->target : DUST_GL_TEXTURE_2D;
}

static uint8_t shim_CVOpenGLESTextureIsFlipped(dust_cv_tex_t *image) {
    if (!image || image->magic != CV_OBJ_MAGIC_TEX) return 1;
    return image->flipped ? 1u : 0u;
}

/* ============================================================================
 * Objective-C AVFoundation classes (AVPlayer / AVPlayerItem / VideoOutput)
 * ============================================================================ */

static id avp_objc_init_with_item(id self, SEL sel, id item) {
    (void)sel;
    dust_objc_set_priv(self, item);
    return self;
}

static void avp_objc_play(id self, SEL sel) {
    (void)sel;
    id item = (id)dust_objc_get_priv(self);
    const char *path = item ? (const char *)dust_objc_get_priv(item) : NULL;
    if (path && path[0]) {
        dust_video_play(path);
    } else {
        g_vid.paused = 0;
    }
}

static void avp_objc_pause(id self, SEL sel) {
    (void)self; (void)sel;
    g_vid.paused = 1;
}

static DUST_SOFTFP float avp_objc_rate(id self, SEL sel) {
    (void)self; (void)sel;
    return (g_vid.playing && !g_vid.paused) ? 1.0f : 0.0f;
}

static DUST_SOFTFP void avp_objc_set_volume(id self, SEL sel, float vol) {
    (void)self; (void)sel;
    g_vid.volume = vol;
}

static DUST_SOFTFP float avp_objc_volume(id self, SEL sel) {
    (void)self; (void)sel;
    return g_vid.volume;
}

static id avitem_init_with_url(id self, SEL sel, id url) {
    (void)sel;
    if (url) {
        /* Try asking NSURL for path -> UTF8String */
        id ns_path = dust_objc_send0(url, "path");
        const char *cstr = ns_path ? (const char *)dust_objc_send0(ns_path, "UTF8String") : NULL;
        if (cstr) {
            dust_objc_set_priv(self, strdup(cstr));
        }
    }
    return self;
}

static int32_t avitem_status(id self, SEL sel) {
    (void)self; (void)sel;
    return 1; /* AVPlayerItemStatusReadyToPlay */
}

static void avitem_add_output(id self, SEL sel, id output) {
    (void)self; (void)sel; (void)output;
}

static BOOL avout_has_new_pixel_buf(id self, SEL sel, ...) {
    (void)self; (void)sel;
    return dust_video_update() ? YES : NO;
}

static void *avout_copy_pixel_buf(id self, SEL sel, ...) {
    (void)self; (void)sel;
    if (!g_vid.playing) return NULL;
    g_vid.has_new_frame = 0;
    return &g_vid.pixel_buf;
}

/* ============================================================================
 * Objective-C MediaPlayer classes (MPMoviePlayerViewController / Controller)
 * ============================================================================ */

typedef struct {
    id      content_url;
    char    path[320];
    int32_t control_style;
    int32_t scaling_mode;
    int32_t repeat_mode;
    int32_t playback_state; /* 0=Stopped, 1=Playing, 2=Paused */
    int32_t movie_source_type;
    int     should_autoplay;
    int     fullscreen;
    id      view;
} mp_player_priv_t;

typedef struct {
    id movie_player;
} mp_vc_priv_t;

static id  g_MPMoviePlayerPlaybackDidFinishNotification = nil;
static id  g_mp_pending_player = nil;
static int g_mp_pending_frames = 0;

static mp_player_priv_t *mp_ensure_priv(id self) {
    if (!self) return NULL;
    mp_player_priv_t *p = (mp_player_priv_t *)dust_objc_get_priv(self);
    if (!p) {
        p = (mp_player_priv_t *)calloc(1, sizeof(mp_player_priv_t));
        if (p) {
            p->should_autoplay = 1;
            dust_objc_set_priv(self, p);
        }
    }
    return p;
}

static void mp_extract_url_path(id url, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!url) return;
    id ns_path = dust_objc_send0(url, "path");
    if (!ns_path) ns_path = dust_objc_send0(url, "absoluteString");
    const char *cstr = ns_path ? (const char *)dust_objc_send0(ns_path, "UTF8String") : NULL;
    if (cstr && cstr[0]) {
        strncpy(out, cstr, cap - 1);
        out[cap - 1] = '\0';
    }
}

static id mp_ctrl_initWithContentURL(id self, SEL sel, id url) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) {
        p->content_url = url;
        if (url) dust_objc_retain(url);
        mp_extract_url_path(url, p->path, sizeof(p->path));
        dust_log("[VIDEO] MPMoviePlayerController initWithContentURL: '%s'", p->path);
    }
    return self;
}

static id mp_ctrl_contentURL(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    return p ? p->content_url : nil;
}

static void mp_ctrl_setContentURL(id self, SEL sel, id url) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) {
        p->content_url = url;
        if (url) dust_objc_retain(url);
        mp_extract_url_path(url, p->path, sizeof(p->path));
    }
}

static void mp_ctrl_setControlStyle(id self, SEL sel, int32_t v) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) p->control_style = v;
}
static int32_t mp_ctrl_controlStyle(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    return p ? p->control_style : 0;
}

static void mp_ctrl_setScalingMode(id self, SEL sel, int32_t v) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) p->scaling_mode = v;
}
static int32_t mp_ctrl_scalingMode(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    return p ? p->scaling_mode : 0;
}

static void mp_ctrl_setRepeatMode(id self, SEL sel, int32_t v) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) p->repeat_mode = v;
}
static int32_t mp_ctrl_repeatMode(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    return p ? p->repeat_mode : 0;
}

static void mp_ctrl_prepareToPlay(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) {
        dust_log("[VIDEO] MPMoviePlayerController prepareToPlay: '%s'", p->path);
    }
}

static void mp_ctrl_play(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (g_mp_pending_player == self && g_mp_pending_frames > 0) {
        return; /* Already armed by presentMoviePlayerViewControllerAnimated: */
    }
    if (p) {
        p->playback_state = 1; /* Playing */
        dust_log("[VIDEO] MPMoviePlayerController play: '%s' (armed deferred finish)", p->path);
    }
    if (g_mp_pending_player) {
        dust_objc_release(g_mp_pending_player);
    }
    g_mp_pending_player = self;
    if (self) dust_objc_retain(self);
    /* Defer DidFinishNotification by 3 frames so MonoGame VideoPlayer.Play()
     * finishes setting _state = MediaState.Playing BEFORE OnStop() resets it
     * to MediaState.Stopped! */
    g_mp_pending_frames = 3;
}

void dust_video_poll_mp_completion(void) {
    if (!g_mp_pending_player) return;
    if (g_mp_pending_frames > 0) {
        g_mp_pending_frames--;
        if (g_mp_pending_frames > 0) return;
    }
    id player = g_mp_pending_player;
    g_mp_pending_player = nil;
    mp_player_priv_t *p = mp_ensure_priv(player);
    if (p) {
        p->playback_state = 0; /* Stopped */
        dust_log("[VIDEO] MPMoviePlayerController finished: '%s' -> posting DidFinishNotification", p->path);
    }
    dust_notification_post("MPMoviePlayerPlaybackDidFinishNotification", player, nil);
    dust_objc_release(player);
}

static void mp_ctrl_pause(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) p->playback_state = 2;
}

static void mp_ctrl_stop(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) p->playback_state = 0;
    if (g_mp_pending_player == self) {
        g_mp_pending_player = nil;
        g_mp_pending_frames = 0;
        if (self) dust_objc_release(self);
    }
    dust_video_stop();
}

static int32_t mp_ctrl_playbackState(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    return p ? p->playback_state : 0;
}

static DUST_SOFTFP double mp_ctrl_currentPlaybackTime(id self, SEL sel) {
    (void)self; (void)sel;
    return 0.0;
}

static DUST_SOFTFP void mp_ctrl_setCurrentPlaybackTime(id self, SEL sel, double t) {
    (void)self; (void)sel; (void)t;
}

static BOOL mp_ctrl_shouldAutoplay(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    return (p && p->should_autoplay) ? YES : NO;
}

static void mp_ctrl_setShouldAutoplay(id self, SEL sel, BOOL v) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) p->should_autoplay = v ? 1 : 0;
}

static BOOL mp_ctrl_isFullscreen(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    return (p && p->fullscreen) ? YES : NO;
}

static void mp_ctrl_setFullscreen(id self, SEL sel, BOOL v) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (p) p->fullscreen = v ? 1 : 0;
}

static void mp_ctrl_setFullscreenAnimated(id self, SEL sel, BOOL v, BOOL anim) {
    (void)anim;
    mp_ctrl_setFullscreen(self, sel, v);
}

static id mp_ctrl_view(id self, SEL sel) {
    (void)sel;
    mp_player_priv_t *p = mp_ensure_priv(self);
    if (!p) return nil;
    if (!p->view) {
        Class cView = dust_objc_lookUpClass("UIView");
        if (cView) p->view = dust_objc_alloc(cView);
    }
    return p->view;
}

static id mp_vc_initWithContentURL(id self, SEL sel, id url) {
    (void)sel;
    mp_vc_priv_t *vp = (mp_vc_priv_t *)dust_objc_get_priv(self);
    if (!vp) {
        vp = (mp_vc_priv_t *)calloc(1, sizeof(mp_vc_priv_t));
        dust_objc_set_priv(self, vp);
    }
    if (vp) {
        Class cPlayer = dust_objc_lookUpClass("MPMoviePlayerController");
        if (cPlayer) {
            id player = dust_objc_alloc(cPlayer);
            if (player) {
                mp_ctrl_initWithContentURL(player, NULL, url);
                vp->movie_player = player;
            }
        }
    }
    return self;
}

static id mp_vc_moviePlayer(id self, SEL sel) {
    (void)sel;
    mp_vc_priv_t *vp = (mp_vc_priv_t *)dust_objc_get_priv(self);
    if (!vp) {
        mp_vc_initWithContentURL(self, NULL, nil);
        vp = (mp_vc_priv_t *)dust_objc_get_priv(self);
    }
    return vp ? vp->movie_player : nil;
}

static void uivc_presentMoviePlayer(id self, SEL sel, id vc) {
    (void)self; (void)sel;
    if (vc) {
        id player = mp_vc_moviePlayer(vc, NULL);
        if (player) mp_ctrl_play(player, NULL);
    }
}

static void uivc_dismissMoviePlayer(id self, SEL sel) {
    (void)self; (void)sel;
}

static void uivc_presentViewController(id self, SEL sel, id vc, BOOL anim, id completion) {
    (void)self; (void)sel; (void)anim; (void)completion;
    if (vc && vc->isa && vc->isa->name && strcmp(vc->isa->name, "MPMoviePlayerViewController") == 0) {
        id player = mp_vc_moviePlayer(vc, NULL);
        if (player) mp_ctrl_play(player, NULL);
    }
}

static void uivc_dismissViewController(id self, SEL sel, BOOL anim, id completion) {
    (void)self; (void)sel; (void)anim; (void)completion;
}

static void register_avplayer_objc_classes(void) {
    if (!g_MPMoviePlayerPlaybackDidFinishNotification) {
        g_MPMoviePlayerPlaybackDidFinishNotification =
            dust_nsstring_create("MPMoviePlayerPlaybackDidFinishNotification");
        if (g_MPMoviePlayerPlaybackDidFinishNotification) {
            g_MPMoviePlayerPlaybackDidFinishNotification->retain_count = 0x70000000;
        }
    }

    Class cls_item = dust_objc_register_class("AVPlayerItem", "NSObject", 0);
    if (cls_item) {
        dust_objc_add_method(cls_item, "initWithURL:",   (void *)avitem_init_with_url, "@@:@");
        dust_objc_add_method(cls_item, "initWithAsset:", (void *)avitem_init_with_url, "@@:@");
        dust_objc_add_method(cls_item, "status",         (void *)avitem_status,        "i@:");
        dust_objc_add_method(cls_item, "addOutput:",     (void *)avitem_add_output,    "v@:@");
    }

    Class cls_out = dust_objc_register_class("AVPlayerItemVideoOutput", "NSObject", 0);
    if (cls_out) {
        dust_objc_add_method(cls_out, "hasNewPixelBufferForItemTime:", (void *)avout_has_new_pixel_buf, "c@:?");
        dust_objc_add_method(cls_out, "copyPixelBufferForItemTime:itemTimeForDisplay:", (void *)avout_copy_pixel_buf, "^v@:?^?");
    }

    Class cls_player = dust_objc_register_class("AVPlayer", "NSObject", 0);
    if (cls_player) {
        dust_objc_add_method(cls_player, "initWithPlayerItem:", (void *)avp_objc_init_with_item, "@@:@");
        dust_objc_add_method(cls_player, "initWithURL:",        (void *)avitem_init_with_url,    "@@:@");
        dust_objc_add_method(cls_player, "play",                (void *)avp_objc_play,           "v@:");
        dust_objc_add_method(cls_player, "pause",               (void *)avp_objc_pause,          "v@:");
        dust_objc_add_method(cls_player, "rate",                (void *)avp_objc_rate,           "f@:");
        dust_objc_add_method(cls_player, "volume",              (void *)avp_objc_volume,         "f@:");
        dust_objc_add_method(cls_player, "setVolume:",          (void *)avp_objc_set_volume,     "v@:f");
    }

    Class cls_mp = dust_objc_register_class("MPMoviePlayerController", "NSObject", 0);
    if (cls_mp) {
        dust_objc_add_method(cls_mp, "initWithContentURL:",      (void *)mp_ctrl_initWithContentURL,     "@@:@");
        dust_objc_add_method(cls_mp, "contentURL",               (void *)mp_ctrl_contentURL,             "@@:");
        dust_objc_add_method(cls_mp, "setContentURL:",           (void *)mp_ctrl_setContentURL,          "v@:@");
        dust_objc_add_method(cls_mp, "controlStyle",             (void *)mp_ctrl_controlStyle,           "i@:");
        dust_objc_add_method(cls_mp, "setControlStyle:",         (void *)mp_ctrl_setControlStyle,        "v@:i");
        dust_objc_add_method(cls_mp, "scalingMode",              (void *)mp_ctrl_scalingMode,            "i@:");
        dust_objc_add_method(cls_mp, "setScalingMode:",          (void *)mp_ctrl_setScalingMode,         "v@:i");
        dust_objc_add_method(cls_mp, "repeatMode",               (void *)mp_ctrl_repeatMode,             "i@:");
        dust_objc_add_method(cls_mp, "setRepeatMode:",           (void *)mp_ctrl_setRepeatMode,          "v@:i");
        dust_objc_add_method(cls_mp, "prepareToPlay",            (void *)mp_ctrl_prepareToPlay,          "v@:");
        dust_objc_add_method(cls_mp, "play",                     (void *)mp_ctrl_play,                   "v@:");
        dust_objc_add_method(cls_mp, "pause",                    (void *)mp_ctrl_pause,                  "v@:");
        dust_objc_add_method(cls_mp, "stop",                     (void *)mp_ctrl_stop,                   "v@:");
        dust_objc_add_method(cls_mp, "playbackState",            (void *)mp_ctrl_playbackState,          "i@:");
        dust_objc_add_method(cls_mp, "currentPlaybackTime",      (void *)mp_ctrl_currentPlaybackTime,    "d@:");
        dust_objc_add_method(cls_mp, "setCurrentPlaybackTime:",  (void *)mp_ctrl_setCurrentPlaybackTime, "v@:d");
        dust_objc_add_method(cls_mp, "shouldAutoplay",           (void *)mp_ctrl_shouldAutoplay,         "c@:");
        dust_objc_add_method(cls_mp, "setShouldAutoplay:",       (void *)mp_ctrl_setShouldAutoplay,      "v@:c");
        dust_objc_add_method(cls_mp, "isFullscreen",             (void *)mp_ctrl_isFullscreen,           "c@:");
        dust_objc_add_method(cls_mp, "setFullscreen:",           (void *)mp_ctrl_setFullscreen,          "v@:c");
        dust_objc_add_method(cls_mp, "setFullscreen:animated:",  (void *)mp_ctrl_setFullscreenAnimated,  "v@:cc");
        dust_objc_add_method(cls_mp, "view",                     (void *)mp_ctrl_view,                   "@@:");
    }

    Class cls_mpvc = dust_objc_register_class("MPMoviePlayerViewController", "UIViewController", 0);
    if (cls_mpvc) {
        dust_objc_add_method(cls_mpvc, "initWithContentURL:",    (void *)mp_vc_initWithContentURL,       "@@:@");
        dust_objc_add_method(cls_mpvc, "moviePlayer",            (void *)mp_vc_moviePlayer,              "@@:");
    }

    Class cls_uivc = dust_objc_lookUpClass("UIViewController");
    if (cls_uivc) {
        dust_objc_add_method(cls_uivc, "presentMoviePlayerViewControllerAnimated:", (void *)uivc_presentMoviePlayer,    "v@:@");
        dust_objc_add_method(cls_uivc, "dismissMoviePlayerViewControllerAnimated",  (void *)uivc_dismissMoviePlayer,    "v@:");
        dust_objc_add_method(cls_uivc, "presentViewController:animated:completion:",(void *)uivc_presentViewController, "v@:@c@");
        dust_objc_add_method(cls_uivc, "dismissViewControllerAnimated:completion:", (void *)uivc_dismissViewController, "v@:c@");
    }

    dust_objc_register_class("AVURLAsset", "NSObject", 0);
}

/* ============================================================================
 * Lifecycle hooks & Symbol Table
 * ============================================================================ */

int dust_video_init(void) {
    if (g_vid.inited) {
        return 0;
    }
    memset(&g_vid, 0, sizeof(g_vid));
    g_vid.volume = 1.0f;
#ifdef __vita__
    g_vid.audio_tid = -1;
#endif
    register_avplayer_objc_classes();
    g_vid.inited = 1;
    dust_log("[VIDEO] CoreVideo + SceAvPlayer backend initialized");
    return 0;
}

void dust_video_shutdown(void) {
    if (!g_vid.inited) {
        return;
    }
    dust_video_stop();
    free(g_vid.rgba_buf);
    g_vid.rgba_buf = NULL;
    g_vid.rgba_cap = 0;
#ifdef __vita__
    if (g_vid.gl_tex_id != 0) {
        glDeleteTextures(1, &g_vid.gl_tex_id);
        g_vid.gl_tex_id = 0;
    }
#endif
    g_vid.inited = 0;
}

/* CoreVideo / CoreMedia P/Invokes from Xamarin.iOS */
typedef struct __attribute__((packed, aligned(4))) {
    int64_t  value;
    int32_t  timescale;
    uint32_t flags;
    int64_t  epoch;
} dust_cmtime_t;

static void *shim_CVBufferRetain(void *buf) { return buf; }
static void  shim_CVBufferRelease(void *buf) { (void)buf; }

static DUST_SOFTFP double shim_CMTimeGetSeconds(dust_cmtime_t t) {
    if (t.timescale == 0) return 0.0;
    return (double)t.value / (double)t.timescale;
}

static DUST_SOFTFP dust_cmtime_t shim_CMTimeMakeWithSeconds(double seconds, int32_t preferredTimescale) {
    dust_cmtime_t t;
    t.timescale = (preferredTimescale > 0) ? preferredTimescale : 600;
    t.value = (int64_t)(seconds * (double)t.timescale);
    t.flags = 1; /* kCMTimeFlags_Valid */
    t.epoch = 0;
    return t;
}

static int32_t shim_CMTimeCompare(dust_cmtime_t a, dust_cmtime_t b) {
    double sa = shim_CMTimeGetSeconds(a);
    double sb = shim_CMTimeGetSeconds(b);
    if (sa < sb) return -1;
    if (sa > sb) return 1;
    return 0;
}

static id shim_CMTimeCopyDescription(void *alloc, dust_cmtime_t t) {
    (void)alloc;
    char buf[64];
    snprintf(buf, sizeof(buf), "{%lld/%d}", (long long)t.value, (int)t.timescale);
    return dust_nsstring_create(buf);
}

static const dust_sym_t g_video_symbols[] = {
    { "_CVOpenGLESTextureCacheCreate",                 (void *)shim_CVOpenGLESTextureCacheCreate },
    { "_CVOpenGLESTextureCacheCreateTextureFromImage", (void *)shim_CVOpenGLESTextureCacheCreateTextureFromImage },
    { "_CVOpenGLESTextureCacheFlush",                  (void *)shim_CVOpenGLESTextureCacheFlush },
    { "_CVOpenGLESTextureGetCleanTexCoords",           (void *)shim_CVOpenGLESTextureGetCleanTexCoords },
    { "_CVOpenGLESTextureGetName",                     (void *)shim_CVOpenGLESTextureGetName },
    { "_CVOpenGLESTextureGetTarget",                   (void *)shim_CVOpenGLESTextureGetTarget },
    { "_CVOpenGLESTextureIsFlipped",                   (void *)shim_CVOpenGLESTextureIsFlipped },
    { "_CVBufferRetain",                               (void *)shim_CVBufferRetain },
    { "_CVBufferRelease",                              (void *)shim_CVBufferRelease },
    { "_CMTimeCompare",                                (void *)shim_CMTimeCompare },
    { "_CMTimeCopyDescription",                        (void *)shim_CMTimeCopyDescription },
    { "_CMTimeGetSeconds",                             (void *)shim_CMTimeGetSeconds },
    { "_CMTimeMakeWithSeconds",                        (void *)shim_CMTimeMakeWithSeconds },
    { "_MPMoviePlayerPlaybackDidFinishNotification",   (void *)&g_MPMoviePlayerPlaybackDidFinishNotification },
};

const dust_sym_t *dust_get_video_symbols(size_t *count) {
    if (count) {
        *count = sizeof(g_video_symbols) / sizeof(g_video_symbols[0]);
    }
    return g_video_symbols;
}
