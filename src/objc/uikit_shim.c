#include "objc/uikit_shim.h"
#include "objc/foundation_shim.h"
#include "objc/objc_runtime.h"
#include "reimpl/logger.h"
#include "reimpl/mach_gc_shim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <unistd.h>
#include <time.h>
#endif

/* Weak declarations so uikit_shim compiles cleanly in host test mode */
__attribute__((weak)) void dust_input_poll(void) {}
__attribute__((weak)) void dust_video_poll_mp_completion(void) {}
__attribute__((weak)) void dust_gles2_swap_buffers(void) {}
__attribute__((weak)) void dust_gles2_eagl_attach_screen_rbo(void) {}

/* Expose 848x480 (~16:9, matching PS Vita 960:544 aspect ratio within 0.11%)
 * for higher visual sharpness (+23.7% pixels over 432p) while gles2_vita
 * hardware-scales the final screen FBO 0 pass to native 960x544. */
#define VITA_SCREEN_W 848.0f
#define VITA_SCREEN_H 480.0f

static volatile int g_uikit_quit = 0;
static volatile int g_frame_swapped = 0;

void dust_uikit_request_quit(void) {
    g_uikit_quit = 1;
}

static uint64_t now_us(void) {
#ifdef __vita__
    return sceKernelGetProcessTimeWide();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
#endif
}

/* --------------------------------------------------------------------------
 * CADisplayLink registry
 * -------------------------------------------------------------------------- */
typedef struct {
    id       link_obj;
    id       target;
    SEL      selector;
    int      frame_interval;
    int      paused;
    int      active;
    double   timestamp;
} display_link_priv_t;

#define MAX_DISPLAY_LINKS 16
static display_link_priv_t *g_display_links[MAX_DISPLAY_LINKS];
static size_t               g_display_link_count = 0;

static id cadl_displayLinkWithTargetSelector(id self, SEL _cmd, id target, SEL sel) {
    (void)self; (void)_cmd;
    DUST_LOGI("[UIKit] CADisplayLink target=%p (%s) sel=%s",
              (void *)target, (target && target->isa && target->isa->name) ? target->isa->name : "?",
              sel ? sel : "?");
    id obj = dust_objc_alloc(dust_objc_lookUpClass("CADisplayLink"));
    display_link_priv_t *p = (display_link_priv_t *)calloc(1, sizeof(display_link_priv_t));
    if (p) {
        p->link_obj = obj;
        p->target = target ? dust_objc_retain(target) : nil;
        p->selector = sel;
        p->frame_interval = 1;
        p->paused = 0;
        p->active = 0;
        p->timestamp = (double)now_us() / 1000000.0;
        obj->priv = p;
    }
    return obj;
}

static void cadl_addToRunLoopForMode(id self, SEL _cmd, id rl, id mode) {
    (void)_cmd; (void)rl; (void)mode;
    if (!self || !self->priv) return;
    display_link_priv_t *p = (display_link_priv_t *)self->priv;
    p->active = 1;
    for (size_t i = 0; i < g_display_link_count; i++) {
        if (g_display_links[i] == p) return;
    }
    if (g_display_link_count < MAX_DISPLAY_LINKS) {
        g_display_links[g_display_link_count++] = p;
    }
}

static void cadl_removeFromRunLoopForMode(id self, SEL _cmd, id rl, id mode) {
    (void)_cmd; (void)rl; (void)mode;
    if (!self || !self->priv) return;
    display_link_priv_t *p = (display_link_priv_t *)self->priv;
    p->active = 0;
}

static void cadl_invalidate(id self, SEL _cmd) {
    cadl_removeFromRunLoopForMode(self, _cmd, nil, nil);
}

static void cadl_setFrameInterval(id self, SEL _cmd, int interval) {
    (void)_cmd;
    if (self && self->priv) ((display_link_priv_t *)self->priv)->frame_interval = interval > 0 ? interval : 1;
}

static int cadl_frameInterval(id self, SEL _cmd) {
    (void)_cmd;
    return (self && self->priv) ? ((display_link_priv_t *)self->priv)->frame_interval : 1;
}

static void cadl_setPaused(id self, SEL _cmd, BOOL paused) {
    (void)_cmd;
    if (self && self->priv) ((display_link_priv_t *)self->priv)->paused = paused ? 1 : 0;
}

static BOOL cadl_isPaused(id self, SEL _cmd) {
    (void)_cmd;
    return (self && self->priv && ((display_link_priv_t *)self->priv)->paused) ? YES : NO;
}

static DUST_SOFTFP double cadl_timestamp(id self, SEL _cmd) {
    (void)_cmd;
    if (self && self->priv) return ((display_link_priv_t *)self->priv)->timestamp;
    return (double)now_us() / 1000000.0;
}

static DUST_SOFTFP double cadl_duration(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return 1.0 / 60.0;
}

/* --------------------------------------------------------------------------
 * UIScreen / UIDevice / UIApplication
 * -------------------------------------------------------------------------- */
static id g_main_screen = nil;
static id g_current_device = nil;
static id g_shared_app = nil;
static id g_app_delegate = nil;
static id g_key_window = nil;

static id uiscreen_mainScreen(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_main_screen) {
        g_main_screen = dust_objc_alloc(dust_objc_lookUpClass("UIScreen"));
        g_main_screen->retain_count = 0;
    }
    return g_main_screen;
}

static DUST_SOFTFP DustCGRect uiscreen_bounds(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    DustCGRect r = { { 0.0f, 0.0f }, { VITA_SCREEN_W, VITA_SCREEN_H } };
    return r;
}

static DUST_SOFTFP float uiscreen_scale(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return 1.0f;
}

static id uidevice_currentDevice(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_current_device) {
        g_current_device = dust_objc_alloc(dust_objc_lookUpClass("UIDevice"));
        g_current_device->retain_count = 0;
    }
    return g_current_device;
}

static id uidevice_model(id self, SEL _cmd) { (void)self; (void)_cmd; return dust_nsstring_create("iPad"); }
static id uidevice_systemName(id self, SEL _cmd) { (void)self; (void)_cmd; return dust_nsstring_create("iPhone OS"); }
static id uidevice_systemVersion(id self, SEL _cmd) { (void)self; (void)_cmd; return dust_nsstring_create("9.3.5"); }
static id uidevice_name(id self, SEL _cmd) { (void)self; (void)_cmd; return dust_nsstring_create("PSVita"); }
static int uidevice_userInterfaceIdiom(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; /* UIUserInterfaceIdiomPad */ }
static int uidevice_orientation(id self, SEL _cmd) { (void)self; (void)_cmd; return 3; /* UIDeviceOrientationLandscapeLeft */ }
static DUST_SOFTFP float uidevice_batteryLevel(id self, SEL _cmd) { (void)self; (void)_cmd; return 1.0f; }

static id uiapp_sharedApplication(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_shared_app) {
        g_shared_app = dust_objc_alloc(dust_objc_lookUpClass("UIApplication"));
        g_shared_app->retain_count = 0;
    }
    return g_shared_app;
}

static id uiapp_delegate(id self, SEL _cmd) { (void)self; (void)_cmd; return g_app_delegate; }
static void uiapp_setDelegate(id self, SEL _cmd, id del) {
    (void)self; (void)_cmd;
    if (del == g_app_delegate) return;
    if (del) dust_objc_retain(del);
    if (g_app_delegate) dust_objc_release(g_app_delegate);
    g_app_delegate = del;
}
static id uiapp_keyWindow(id self, SEL _cmd) { (void)self; (void)_cmd; return g_key_window; }
static int uiapp_statusBarOrientation(id self, SEL _cmd) { (void)self; (void)_cmd; return 3; /* LandscapeRight */ }
static BOOL uiapp_isStatusBarHidden(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static void uiapp_setIdleTimerDisabled(id self, SEL _cmd, BOOL dis) { (void)self; (void)_cmd; (void)dis; }
static int uiapp_applicationState(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; /* UIApplicationStateActive */ }

/* --------------------------------------------------------------------------
 * UIView / UIWindow / UIViewController / CALayer / CAEAGLLayer / EAGLContext
 * -------------------------------------------------------------------------- */
typedef struct {
    DustCGRect frame;
    id         layer;
    id         root_vc;
    float      scale;
} uiview_priv_t;

static uiview_priv_t *ensure_view_priv(id self) {
    if (!self) return NULL;
    if (!self->priv) {
        uiview_priv_t *p = (uiview_priv_t *)calloc(1, sizeof(uiview_priv_t));
        p->frame.origin.x = 0.0f;
        p->frame.origin.y = 0.0f;
        p->frame.size.width = VITA_SCREEN_W;
        p->frame.size.height = VITA_SCREEN_H;
        p->scale = 1.0f;
        self->priv = p;
    }
    return (uiview_priv_t *)self->priv;
}

static DUST_SOFTFP id uiview_initWithFrame(id self, SEL _cmd, DustCGRect frame) {
    (void)_cmd;
    uiview_priv_t *p = ensure_view_priv(self);
    if (p) {
        p->frame = frame;
        if (p->frame.size.width <= 0.0f) p->frame.size.width = VITA_SCREEN_W;
        if (p->frame.size.height <= 0.0f) p->frame.size.height = VITA_SCREEN_H;
    }
    return self;
}

static DUST_SOFTFP DustCGRect uiview_bounds(id self, SEL _cmd) {
    (void)_cmd;
    uiview_priv_t *p = ensure_view_priv(self);
    DustCGRect r = { { 0.0f, 0.0f }, { p ? p->frame.size.width : VITA_SCREEN_W, p ? p->frame.size.height : VITA_SCREEN_H } };
    return r;
}

static DUST_SOFTFP DustCGRect uiview_frame(id self, SEL _cmd) {
    (void)_cmd;
    uiview_priv_t *p = ensure_view_priv(self);
    if (p) return p->frame;
    DustCGRect r = { { 0.0f, 0.0f }, { VITA_SCREEN_W, VITA_SCREEN_H } };
    return r;
}

static DUST_SOFTFP void uiview_setFrame(id self, SEL _cmd, DustCGRect f) {
    (void)_cmd;
    uiview_priv_t *p = ensure_view_priv(self);
    if (p) p->frame = f;
}

static id uiview_layer(id self, SEL _cmd) {
    (void)_cmd;
    uiview_priv_t *p = ensure_view_priv(self);
    if (!p) return nil;
    if (!p->layer) {
        p->layer = dust_objc_alloc(dust_objc_lookUpClass("CAEAGLLayer"));
    }
    return p->layer;
}

static Class uiview_layerClass(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_objc_lookUpClass("CAEAGLLayer");
}

static DUST_SOFTFP float uiview_contentScaleFactor(id self, SEL _cmd) {
    (void)_cmd;
    uiview_priv_t *p = ensure_view_priv(self);
    return p ? p->scale : 1.0f;
}

static DUST_SOFTFP void uiview_setContentScaleFactor(id self, SEL _cmd, float s) {
    (void)_cmd;
    uiview_priv_t *p = ensure_view_priv(self);
    if (p) p->scale = (s > 0.0f) ? s : 1.0f;
}

static void uiview_addSubview(id self, SEL _cmd, id subview) {
    (void)_cmd;
    if (!self || !subview) return;
    dust_objc_retain(subview);
    id win = g_key_window ? g_key_window : self;
    if (dust_class_respondsToSelector(subview->isa, dust_sel_registerName("willMoveToWindow:"))) {
        dust_objc_send1(subview, "willMoveToWindow:", win);
    }
    if (dust_class_respondsToSelector(subview->isa, dust_sel_registerName("didMoveToWindow"))) {
        dust_objc_send0(subview, "didMoveToWindow");
    }
    if (dust_class_respondsToSelector(subview->isa, dust_sel_registerName("layoutSubviews"))) {
        dust_objc_send0(subview, "layoutSubviews");
    }
}

static void uiview_noop(id self, SEL _cmd) { (void)self; (void)_cmd; }
static void uiview_noop1(id self, SEL _cmd, id a) { (void)self; (void)_cmd; (void)a; }
static id   uiview_returnNil(id self, SEL _cmd) { (void)self; (void)_cmd; return nil; }
static id   uiview_window(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_key_window) {
        Class cWin = dust_objc_lookUpClass("UIWindow");
        if (cWin) {
            g_key_window = dust_objc_alloc(cWin);
            if (g_key_window) g_key_window->retain_count = 0x70000000;
        }
    }
    return g_key_window;
}

static id uiwindow_screen(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return uiscreen_mainScreen(nil, NULL);
}

static void uiwindow_makeKeyAndVisible(id self, SEL _cmd) {
    (void)_cmd;
    g_key_window = self;
    uiview_priv_t *p = ensure_view_priv(self);
    if (p && p->root_vc) {
        id v = dust_objc_send0(p->root_vc, "view");
        if (v) uiview_addSubview(self, NULL, v);
        if (dust_class_respondsToSelector(p->root_vc->isa, dust_sel_registerName("viewWillAppear:"))) {
            dust_objc_send1(p->root_vc, "viewWillAppear:", (void *)1);
        }
        if (dust_class_respondsToSelector(p->root_vc->isa, dust_sel_registerName("viewDidAppear:"))) {
            dust_objc_send1(p->root_vc, "viewDidAppear:", (void *)1);
        }
    }
}

static id uiwindow_rootViewController(id self, SEL _cmd) {
    (void)_cmd;
    uiview_priv_t *p = ensure_view_priv(self);
    return p ? p->root_vc : nil;
}

static void uiwindow_setRootViewController(id self, SEL _cmd, id vc) {
    (void)_cmd;
    if (self && !g_key_window) g_key_window = self;
    uiview_priv_t *p = ensure_view_priv(self);
    if (p && p->root_vc != vc) {
        if (vc) dust_objc_retain(vc);
        if (p->root_vc) dust_objc_release(p->root_vc);
        p->root_vc = vc;
    }
}

static id uivc_view(id self, SEL _cmd) {
    (void)_cmd;
    if (!self) return nil;
    if (!self->priv) {
        dust_objc_send0(self, "loadView");
        if (!self->priv) {
            self->priv = dust_objc_alloc(dust_objc_lookUpClass("UIView"));
        }
        dust_objc_send0(self, "viewDidLoad");
    }
    return (id)self->priv;
}

static void uivc_setView(id self, SEL _cmd, id v) {
    (void)_cmd;
    if (self && (id)self->priv != v) {
        if (v) dust_objc_retain(v);
        if (self->priv) dust_objc_release((id)self->priv);
        self->priv = v;
    }
}

static BOOL uivc_shouldAutorotate(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static uintptr_t uivc_supportedInterfaceOrientations(id self, SEL _cmd) { (void)self; (void)_cmd; return 0x18; /* Landscape */ }

/* EAGLContext (per-thread currentContext so BackgroundContext never clears MainThread's ctx) */
#define DUST_EAGL_MAX_THREADS 16
typedef struct {
    uintptr_t tid;
    id        ctx;
} dust_eagl_tls_t;
static dust_eagl_tls_t g_eagl_tls[DUST_EAGL_MAX_THREADS];
static id g_eagl_sharegroup = nil;
#ifdef __vita__
static SceKernelLwMutexWork g_eagl_mtx;
static int g_eagl_mtx_init = 0;
static void eagl_lock(void) {
    if (!g_eagl_mtx_init) {
        sceKernelCreateLwMutex(&g_eagl_mtx, "dust_eagl", 0, 0, NULL);
        g_eagl_mtx_init = 1;
    }
    sceKernelLockLwMutex(&g_eagl_mtx, 1, NULL);
}
static void eagl_unlock(void) {
    if (g_eagl_mtx_init) sceKernelUnlockLwMutex(&g_eagl_mtx, 1);
}
static uintptr_t eagl_cur_tid(void) {
    return (uintptr_t)sceKernelGetThreadId();
}
#else
static void eagl_lock(void) {}
static void eagl_unlock(void) {}
static uintptr_t eagl_cur_tid(void) { return 1; }
#endif

static id eagl_initWithAPI(id self, SEL _cmd, uintptr_t api) {
    (void)_cmd; (void)api;
    return self;
}
static id eagl_initWithAPISharegroup(id self, SEL _cmd, uintptr_t api, id sg) {
    (void)_cmd; (void)api; (void)sg;
    return self;
}
static uintptr_t eagl_api(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return 2; /* kEAGLRenderingAPIOpenGLES2 */
}
static id eagl_sharegroup(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    eagl_lock();
    if (!g_eagl_sharegroup) {
        Class cSG = dust_objc_lookUpClass("EAGLSharegroup");
        if (!cSG) cSG = dust_objc_lookUpClass("NSObject");
        g_eagl_sharegroup = dust_objc_alloc(cSG);
        if (g_eagl_sharegroup) g_eagl_sharegroup->retain_count = 0;
    }
    id ret = g_eagl_sharegroup;
    eagl_unlock();
    return ret;
}
static BOOL eagl_setCurrentContext(id self, SEL _cmd, id ctx) {
    (void)self; (void)_cmd;
    uintptr_t tid = eagl_cur_tid();
    id old = nil;
    eagl_lock();
    int slot = -1;
    for (int i = 0; i < DUST_EAGL_MAX_THREADS; i++) {
        if (g_eagl_tls[i].tid == tid) { slot = i; break; }
        if (slot < 0 && g_eagl_tls[i].tid == 0) slot = i;
    }
    if (slot >= 0) {
        old = g_eagl_tls[slot].ctx;
        if (ctx != old) {
            if (ctx) dust_objc_retain(ctx);
            g_eagl_tls[slot].tid = ctx ? tid : 0;
            g_eagl_tls[slot].ctx = ctx;
        } else {
            old = nil;
        }
    }
    eagl_unlock();
    if (old) dust_objc_release(old);
    return YES;
}
static id eagl_currentContext(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    uintptr_t tid = eagl_cur_tid();
    id ret = nil;
    eagl_lock();
    for (int i = 0; i < DUST_EAGL_MAX_THREADS; i++) {
        if (g_eagl_tls[i].tid == tid) {
            ret = g_eagl_tls[i].ctx;
            break;
        }
    }
    eagl_unlock();
    return ret;
}
static BOOL eagl_renderbufferStorageFromDrawable(id self, SEL _cmd, uintptr_t target, id drawable) {
    (void)self; (void)_cmd; (void)target; (void)drawable;
    dust_gles2_eagl_attach_screen_rbo();
    return YES;
}
static BOOL eagl_presentRenderbuffer(id self, SEL _cmd, uintptr_t target) {
    (void)self; (void)_cmd; (void)target;
    dust_gles2_swap_buffers();
    g_frame_swapped = 1;
    return YES;
}

/* GameKit / CloudKit / CoreMotion offline stubs */
static id g_gk_local_player = nil;
static id gk_localPlayer(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_gk_local_player) {
        g_gk_local_player = dust_objc_alloc(dust_objc_lookUpClass("GKLocalPlayer"));
        g_gk_local_player->retain_count = 0;
    }
    return g_gk_local_player;
}
static BOOL gk_isAuthenticated(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static id gk_playerID(id self, SEL _cmd) { (void)self; (void)_cmd; return dust_nsstring_create("PSVitaPlayer"); }
static id gk_alias(id self, SEL _cmd) { (void)self; (void)_cmd; return dust_nsstring_create("Dust"); }
static void gk_setAuthHandler(id self, SEL _cmd, id handler) { (void)self; (void)_cmd; (void)handler; }

static BOOL cmm_returnNo(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }

/* --------------------------------------------------------------------------
 * UIApplicationMain
 * -------------------------------------------------------------------------- */
static int shim_UIApplicationMain(int argc, char *argv[], id principalClassName, id delegateClassName) {
    (void)argc; (void)argv;
    const char *app_cls_name = principalClassName ? dust_nsstring_utf8(principalClassName) : "UIApplication";
    const char *del_cls_name = delegateClassName ? dust_nsstring_utf8(delegateClassName) : "AppDelegate";
    DUST_LOGI("UIApplicationMain(principal='%s', delegate='%s')", app_cls_name, del_cls_name);

    Class app_cls = dust_objc_lookUpClass(app_cls_name);
    if (!app_cls) app_cls = dust_objc_lookUpClass("UIApplication");
    if (!g_shared_app) {
        g_shared_app = dust_objc_send0((id)app_cls, "alloc");
        g_shared_app = dust_objc_send0(g_shared_app, "init");
    }

    Class del_cls = dust_objc_lookUpClass(del_cls_name);
    if (del_cls) {
        g_app_delegate = dust_objc_send0((id)del_cls, "alloc");
        g_app_delegate = dust_objc_send0(g_app_delegate, "init");
    } else {
        DUST_LOGW("UIApplicationMain: delegate class '%s' not found", del_cls_name);
    }

    if (g_app_delegate) {
        if (dust_class_respondsToSelector(g_app_delegate->isa, dust_sel_registerName("application:didFinishLaunchingWithOptions:"))) {
            dust_objc_send2(g_app_delegate, "application:didFinishLaunchingWithOptions:", g_shared_app, nil);
        } else if (dust_class_respondsToSelector(g_app_delegate->isa, dust_sel_registerName("applicationDidFinishLaunching:"))) {
            dust_objc_send1(g_app_delegate, "applicationDidFinishLaunching:", g_shared_app);
        }
        if (dust_class_respondsToSelector(g_app_delegate->isa, dust_sel_registerName("applicationDidBecomeActive:"))) {
            dust_objc_send1(g_app_delegate, "applicationDidBecomeActive:", g_shared_app);
        }
    }
    dust_notification_post("UIApplicationDidFinishLaunchingNotification", g_shared_app, nil);
    dust_notification_post("UIApplicationDidBecomeActiveNotification", g_shared_app, nil);
    DUST_LOGI("[UIKit] Entering 60Hz run loop (display_links=%lu)", (unsigned long)g_display_link_count);

    /* Main 60 Hz run loop */
    uint32_t frame_num = 0;
    while (!g_uikit_quit) {
        dust_mach_gc_poll_safepoint();
        uint64_t t0 = now_us();
        void *pool = dust_objc_autoreleasePoolPush();

        g_frame_swapped = 0;
        dust_input_poll();
        dust_video_poll_mp_completion();

        double ts = (double)t0 / 1000000.0;
        for (size_t i = 0; i < g_display_link_count; i++) {
            display_link_priv_t *dl = g_display_links[i];
            if (dl && dl->active && !dl->paused && dl->target && dl->selector) {
                if (dl->frame_interval <= 1 || (frame_num % (uint32_t)dl->frame_interval) == 0) {
                    dl->timestamp = ts;
                    dust_objc_send1(dl->target, dl->selector, dl->link_obj);
                }
            }
        }

        if (!g_frame_swapped) {
            dust_gles2_swap_buffers();
        }

        dust_objc_autoreleasePoolPop(pool);
        frame_num++;
#ifdef __vita__
        if ((frame_num % 60u) == 0u) {
            sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
        }
#endif

        uint64_t elapsed = now_us() - t0;
        volatile char sp_mark = 0;
        void *tok = dust_mach_gc_enter_blocking((uintptr_t)&sp_mark);
        if (elapsed < 16666ULL) {
#ifdef __vita__
            sceKernelDelayThread((SceUInt)(16666ULL - elapsed));
#else
            usleep((useconds_t)(16666ULL - elapsed));
#endif
        }
        dust_mach_gc_leave_blocking(tok);
    }

    return 0;
}

/* CoreGraphics / CoreAnimation C helpers */
static DUST_SOFTFP double shim_CACurrentMediaTime(void) {
    return (double)now_us() / 1000000.0;
}

static const DustCGRect g_CGRectZero = { { 0.0f, 0.0f }, { 0.0f, 0.0f } };
static const DustCGPoint g_CGPointZero = { 0.0f, 0.0f };
static const DustCGSize  g_CGSizeZero  = { 0.0f, 0.0f };

static id g_kEAGLDrawablePropertyRetainedBacking = nil;
static id g_kEAGLDrawablePropertyColorFormat     = nil;
static id g_kEAGLColorFormatRGBA8                = nil;
static id g_kEAGLColorFormatRGB565               = nil;

static id g_UIApplicationDidBecomeActiveNotification         = nil;
static id g_UIApplicationWillResignActiveNotification        = nil;
static id g_UIApplicationDidEnterBackgroundNotification      = nil;
static id g_UIApplicationWillEnterForegroundNotification     = nil;
static id g_UIApplicationWillTerminateNotification           = nil;
static id g_UIApplicationDidReceiveMemoryWarningNotification = nil;
static id g_UIDeviceOrientationDidChangeNotification         = nil;
static id g_GKPlayerAuthenticationDidChangeNotificationName  = nil;

static id make_immortal_nsstring(const char *s) {
    id obj = dust_nsstring_create(s);
    if (obj) obj->retain_count = 0x70000000;
    return obj;
}

/* --------------------------------------------------------------------------
 * Register UIKit / EAGL / GameKit methods
 * -------------------------------------------------------------------------- */
void dust_uikit_register_classes(void) {
    g_kEAGLDrawablePropertyRetainedBacking = make_immortal_nsstring("EAGLDrawablePropertyRetainedBacking");
    g_kEAGLDrawablePropertyColorFormat     = make_immortal_nsstring("EAGLDrawablePropertyColorFormat");
    g_kEAGLColorFormatRGBA8                = make_immortal_nsstring("EAGLColorFormatRGBA8");
    g_kEAGLColorFormatRGB565               = make_immortal_nsstring("EAGLColorFormatRGB565");

    g_UIApplicationDidBecomeActiveNotification         = make_immortal_nsstring("UIApplicationDidBecomeActiveNotification");
    g_UIApplicationWillResignActiveNotification        = make_immortal_nsstring("UIApplicationWillResignActiveNotification");
    g_UIApplicationDidEnterBackgroundNotification      = make_immortal_nsstring("UIApplicationDidEnterBackgroundNotification");
    g_UIApplicationWillEnterForegroundNotification     = make_immortal_nsstring("UIApplicationWillEnterForegroundNotification");
    g_UIApplicationWillTerminateNotification           = make_immortal_nsstring("UIApplicationWillTerminateNotification");
    g_UIApplicationDidReceiveMemoryWarningNotification = make_immortal_nsstring("UIApplicationDidReceiveMemoryWarningNotification");
    g_UIDeviceOrientationDidChangeNotification         = make_immortal_nsstring("UIDeviceOrientationDidChangeNotification");
    g_GKPlayerAuthenticationDidChangeNotificationName  = make_immortal_nsstring("GKPlayerAuthenticationDidChangeNotificationName");
    Class cUIScreen = dust_objc_lookUpClass("UIScreen");
    Class cUIDevice = dust_objc_lookUpClass("UIDevice");
    Class cUIApplication = dust_objc_lookUpClass("UIApplication");
    Class cUIView = dust_objc_lookUpClass("UIView");
    Class cUIWindow = dust_objc_lookUpClass("UIWindow");
    Class cUIViewController = dust_objc_lookUpClass("UIViewController");
    Class cCALayer = dust_objc_lookUpClass("CALayer");
    Class cCAEAGLLayer = dust_objc_lookUpClass("CAEAGLLayer");
    Class cCADisplayLink = dust_objc_lookUpClass("CADisplayLink");
    Class cEAGLContext = dust_objc_lookUpClass("EAGLContext");
    Class cGKLocalPlayer = dust_objc_lookUpClass("GKLocalPlayer");
    Class cCMMotionManager = dust_objc_lookUpClass("CMMotionManager");

    /* UIScreen */
    dust_objc_add_class_method(cUIScreen, "mainScreen", (void *)uiscreen_mainScreen, "@@:");
    dust_objc_add_method(cUIScreen, "bounds", (void *)uiscreen_bounds, "{CGRect={CGPoint=ff}{CGSize=ff}}@:");
    dust_objc_add_method(cUIScreen, "applicationFrame", (void *)uiscreen_bounds, "{CGRect={CGPoint=ff}{CGSize=ff}}@:");
    dust_objc_add_method(cUIScreen, "nativeBounds", (void *)uiscreen_bounds, "{CGRect={CGPoint=ff}{CGSize=ff}}@:");
    dust_objc_add_method(cUIScreen, "scale", (void *)uiscreen_scale, "f@:");
    dust_objc_add_method(cUIScreen, "nativeScale", (void *)uiscreen_scale, "f@:");
    dust_objc_add_method(cUIScreen, "displayLinkWithTarget:selector:", (void *)cadl_displayLinkWithTargetSelector, "@@:@:");

    /* UIDevice */
    dust_objc_add_class_method(cUIDevice, "currentDevice", (void *)uidevice_currentDevice, "@@:");
    dust_objc_add_method(cUIDevice, "model", (void *)uidevice_model, "@@:");
    dust_objc_add_method(cUIDevice, "systemName", (void *)uidevice_systemName, "@@:");
    dust_objc_add_method(cUIDevice, "systemVersion", (void *)uidevice_systemVersion, "@@:");
    dust_objc_add_method(cUIDevice, "name", (void *)uidevice_name, "@@:");
    dust_objc_add_method(cUIDevice, "userInterfaceIdiom", (void *)uidevice_userInterfaceIdiom, "i@:");
    dust_objc_add_method(cUIDevice, "orientation", (void *)uidevice_orientation, "i@:");
    dust_objc_add_method(cUIDevice, "batteryLevel", (void *)uidevice_batteryLevel, "f@:");

    /* UIApplication */
    dust_objc_add_class_method(cUIApplication, "sharedApplication", (void *)uiapp_sharedApplication, "@@:");
    dust_objc_add_method(cUIApplication, "delegate", (void *)uiapp_delegate, "@@:");
    dust_objc_add_method(cUIApplication, "setDelegate:", (void *)uiapp_setDelegate, "v@:@");
    dust_objc_add_method(cUIApplication, "keyWindow", (void *)uiapp_keyWindow, "@@:");
    dust_objc_add_method(cUIApplication, "statusBarOrientation", (void *)uiapp_statusBarOrientation, "i@:");
    dust_objc_add_method(cUIApplication, "isStatusBarHidden", (void *)uiapp_isStatusBarHidden, "c@:");
    dust_objc_add_method(cUIApplication, "setStatusBarHidden:withAnimation:", (void *)uiapp_setIdleTimerDisabled, "v@:ci");
    dust_objc_add_method(cUIApplication, "setStatusBarHidden:", (void *)uiapp_setIdleTimerDisabled, "v@:c");
    dust_objc_add_method(cUIApplication, "setIdleTimerDisabled:", (void *)uiapp_setIdleTimerDisabled, "v@:c");
    dust_objc_add_method(cUIApplication, "applicationState", (void *)uiapp_applicationState, "i@:");

    /* UIView & UIWindow */
    dust_objc_add_class_method(cUIView, "layerClass", (void *)uiview_layerClass, "#@:");
    dust_objc_add_method(cUIView, "initWithFrame:", (void *)uiview_initWithFrame, "@@:{CGRect={CGPoint=ff}{CGSize=ff}}");
    dust_objc_add_method(cUIView, "bounds", (void *)uiview_bounds, "{CGRect={CGPoint=ff}{CGSize=ff}}@:");
    dust_objc_add_method(cUIView, "frame", (void *)uiview_frame, "{CGRect={CGPoint=ff}{CGSize=ff}}@:");
    dust_objc_add_method(cUIView, "setFrame:", (void *)uiview_setFrame, "v@:{CGRect={CGPoint=ff}{CGSize=ff}}");
    dust_objc_add_method(cUIView, "layer", (void *)uiview_layer, "@@:");
    dust_objc_add_method(cUIView, "contentScaleFactor", (void *)uiview_contentScaleFactor, "f@:");
    dust_objc_add_method(cUIView, "setContentScaleFactor:", (void *)uiview_setContentScaleFactor, "v@:f");
    dust_objc_add_method(cUIView, "addSubview:", (void *)uiview_addSubview, "v@:@");
    dust_objc_add_method(cUIView, "removeFromSuperview", (void *)uiview_noop, "v@:");
    dust_objc_add_method(cUIView, "window", (void *)uiview_window, "@@:");
    dust_objc_add_method(cUIView, "setNeedsLayout", (void *)uiview_noop, "v@:");
    dust_objc_add_method(cUIView, "layoutIfNeeded", (void *)uiview_noop, "v@:");
    dust_objc_add_method(cUIView, "layoutSubviews", (void *)uiview_noop, "v@:");
    dust_objc_add_method(cUIView, "willMoveToWindow:", (void *)uiview_noop1, "v@:@");
    dust_objc_add_method(cUIView, "didMoveToWindow", (void *)uiview_noop, "v@:");
    dust_objc_add_method(cUIView, "setMultipleTouchEnabled:", (void *)uiview_noop1, "v@:c");
    dust_objc_add_method(cUIView, "setUserInteractionEnabled:", (void *)uiview_noop1, "v@:c");
    dust_objc_add_method(cUIView, "setAutoresizingMask:", (void *)uiview_noop1, "v@:I");
    dust_objc_add_method(cUIView, "setBackgroundColor:", (void *)uiview_noop1, "v@:@");
    dust_objc_add_method(cUIView, "becomeFirstResponder", (void *)uivc_shouldAutorotate, "c@:");

    dust_objc_add_method(cUIWindow, "makeKeyAndVisible", (void *)uiwindow_makeKeyAndVisible, "v@:");
    dust_objc_add_method(cUIWindow, "rootViewController", (void *)uiwindow_rootViewController, "@@:");
    dust_objc_add_method(cUIWindow, "setRootViewController:", (void *)uiwindow_setRootViewController, "v@:@");
    dust_objc_add_method(cUIWindow, "screen", (void *)uiwindow_screen, "@@:");

    /* UIViewController */
    dust_objc_add_method(cUIViewController, "view", (void *)uivc_view, "@@:");
    dust_objc_add_method(cUIViewController, "setView:", (void *)uivc_setView, "v@:@");
    dust_objc_add_method(cUIViewController, "viewDidLoad", (void *)uiview_noop, "v@:");
    dust_objc_add_method(cUIViewController, "viewWillAppear:", (void *)uiview_noop1, "v@:c");
    dust_objc_add_method(cUIViewController, "viewDidAppear:", (void *)uiview_noop1, "v@:c");
    dust_objc_add_method(cUIViewController, "shouldAutorotate", (void *)uivc_shouldAutorotate, "c@:");
    dust_objc_add_method(cUIViewController, "supportedInterfaceOrientations", (void *)uivc_supportedInterfaceOrientations, "I@:");

    /* CALayer / CAEAGLLayer */
    dust_objc_add_method(cCALayer, "bounds", (void *)uiview_bounds, "{CGRect={CGPoint=ff}{CGSize=ff}}@:");
    dust_objc_add_method(cCALayer, "frame", (void *)uiview_frame, "{CGRect={CGPoint=ff}{CGSize=ff}}@:");
    dust_objc_add_method(cCALayer, "contentsScale", (void *)uiview_contentScaleFactor, "f@:");
    dust_objc_add_method(cCALayer, "setContentsScale:", (void *)uiview_setContentScaleFactor, "v@:f");
    dust_objc_add_method(cCAEAGLLayer, "setDrawableProperties:", (void *)uiview_noop1, "v@:@");
    dust_objc_add_method(cCAEAGLLayer, "drawableProperties", (void *)uiview_returnNil, "@@:");

    /* CADisplayLink */
    dust_objc_add_class_method(cCADisplayLink, "displayLinkWithTarget:selector:", (void *)cadl_displayLinkWithTargetSelector, "@@:@:");
    dust_objc_add_method(cCADisplayLink, "addToRunLoop:forMode:", (void *)cadl_addToRunLoopForMode, "v@:@@");
    dust_objc_add_method(cCADisplayLink, "removeFromRunLoop:forMode:", (void *)cadl_removeFromRunLoopForMode, "v@:@@");
    dust_objc_add_method(cCADisplayLink, "invalidate", (void *)cadl_invalidate, "v@:");
    dust_objc_add_method(cCADisplayLink, "setFrameInterval:", (void *)cadl_setFrameInterval, "v@:i");
    dust_objc_add_method(cCADisplayLink, "frameInterval", (void *)cadl_frameInterval, "i@:");
    dust_objc_add_method(cCADisplayLink, "setPaused:", (void *)cadl_setPaused, "v@:c");
    dust_objc_add_method(cCADisplayLink, "isPaused", (void *)cadl_isPaused, "c@:");
    dust_objc_add_method(cCADisplayLink, "timestamp", (void *)cadl_timestamp, "d@:");
    dust_objc_add_method(cCADisplayLink, "duration", (void *)cadl_duration, "d@:");

    /* EAGLContext */
    dust_objc_add_class_method(cEAGLContext, "setCurrentContext:", (void *)eagl_setCurrentContext, "c@:@");
    dust_objc_add_class_method(cEAGLContext, "currentContext", (void *)eagl_currentContext, "@@:");
    dust_objc_add_method(cEAGLContext, "initWithAPI:", (void *)eagl_initWithAPI, "@@:I");
    dust_objc_add_method(cEAGLContext, "initWithAPI:sharegroup:", (void *)eagl_initWithAPISharegroup, "@@:I@");
    dust_objc_add_method(cEAGLContext, "API", (void *)eagl_api, "I@:");
    dust_objc_add_method(cEAGLContext, "sharegroup", (void *)eagl_sharegroup, "@@:");
    dust_objc_add_method(cEAGLContext, "renderbufferStorage:fromDrawable:", (void *)eagl_renderbufferStorageFromDrawable, "c@:I@");
    dust_objc_add_method(cEAGLContext, "presentRenderbuffer:", (void *)eagl_presentRenderbuffer, "c@:I");

    /* GameKit / CoreMotion */
    dust_objc_add_class_method(cGKLocalPlayer, "localPlayer", (void *)gk_localPlayer, "@@:");
    dust_objc_add_method(cGKLocalPlayer, "isAuthenticated", (void *)gk_isAuthenticated, "c@:");
    dust_objc_add_method(cGKLocalPlayer, "playerID", (void *)gk_playerID, "@@:");
    dust_objc_add_method(cGKLocalPlayer, "alias", (void *)gk_alias, "@@:");
    dust_objc_add_method(cGKLocalPlayer, "setAuthenticateHandler:", (void *)gk_setAuthHandler, "v@:@");

    /* UIImage (BMP decoder + CGImage bridge for MonoGame Texture2D.FromStream) */
    Class cUIImage = dust_objc_lookUpClass("UIImage");
    if (cUIImage) {
        extern id dust_uiimage_imageWithData(id self, SEL _cmd, id data);
        extern id dust_uiimage_initWithData(id self, SEL _cmd, id data);
        extern void *dust_uiimage_CGImage(id self, SEL _cmd);
        extern DUST_SOFTFP DustCGSize dust_uiimage_size(id self, SEL _cmd);
        extern DUST_SOFTFP float dust_uiimage_scale(id self, SEL _cmd);
        extern void dust_uiimage_dealloc(id self, SEL _cmd);
        dust_objc_add_class_method(cUIImage, "imageWithData:", (void *)dust_uiimage_imageWithData, "@@:@");
        dust_objc_add_class_method(cUIImage, "imageWithData:scale:", (void *)dust_uiimage_imageWithData, "@@:@f");
        dust_objc_add_method(cUIImage, "initWithData:", (void *)dust_uiimage_initWithData, "@@:@");
        dust_objc_add_method(cUIImage, "CGImage", (void *)dust_uiimage_CGImage, "^v@:");
        dust_objc_add_method(cUIImage, "size", (void *)dust_uiimage_size, "{CGSize=ff}@:");
        dust_objc_add_method(cUIImage, "scale", (void *)dust_uiimage_scale, "f@:");
        dust_objc_add_method(cUIImage, "dealloc", (void *)dust_uiimage_dealloc, "v@:");
    }

    dust_objc_add_method(cCMMotionManager, "isAccelerometerAvailable", (void *)cmm_returnNo, "c@:");
    dust_objc_add_method(cCMMotionManager, "isGyroAvailable", (void *)cmm_returnNo, "c@:");
    dust_objc_add_method(cCMMotionManager, "isDeviceMotionAvailable", (void *)cmm_returnNo, "c@:");
}

/* --------------------------------------------------------------------------
 * CoreGraphics / UIKit Graphics / QuartzCore P/Invokes (Xamarin.iOS)
 * -------------------------------------------------------------------------- */
typedef struct {
    int32_t  refcount;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_row;
    void    *data;
    int      owns_data;
} dust_cg_image_t;

typedef struct {
    int32_t refcount;
    void   *data;
    size_t  size;
} dust_cg_provider_t;

typedef struct {
    int32_t refcount;
    float   rgba[4];
} dust_cg_color_t;

static dust_cg_image_t *g_uigraphics_ctx = NULL;

static void *shim_CGColorSpaceCreateDeviceRGB(void) {
    int32_t *cs = (int32_t *)calloc(1, sizeof(int32_t));
    if (cs) *cs = 1;
    return cs;
}
static void *shim_CGColorSpaceRetain(void *cs) {
    if (cs) (*(int32_t *)cs)++;
    return cs;
}
static void shim_CGColorSpaceRelease(void *cs) {
    if (cs && --(*(int32_t *)cs) <= 0) free(cs);
}

static void *shim_CGDataProviderCreateWithData(void *info, const void *data, size_t size, void *releaseData) {
    (void)info; (void)releaseData;
    dust_cg_provider_t *p = (dust_cg_provider_t *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->refcount = 1;
    p->data = (void *)data;
    p->size = size;
    return p;
}
static void *shim_CGDataProviderRetain(void *p) {
    if (p) ((dust_cg_provider_t *)p)->refcount++;
    return p;
}
static void shim_CGDataProviderRelease(void *p) {
    if (p && --((dust_cg_provider_t *)p)->refcount <= 0) free(p);
}

static void *shim_CGImageCreate(size_t w, size_t h, size_t bpc, size_t bpp, size_t bpr,
                                void *cs, uint32_t bitmapInfo, void *provider,
                                const float *decode, uint8_t shouldInterpolate, int intent) {
    (void)bpc; (void)bpp; (void)cs; (void)bitmapInfo; (void)decode;
    (void)shouldInterpolate; (void)intent;
    dust_cg_image_t *img = (dust_cg_image_t *)calloc(1, sizeof(*img));
    if (!img) return NULL;
    img->refcount = 1;
    img->width = (uint32_t)w;
    img->height = (uint32_t)h;
    img->bytes_per_row = (uint32_t)(bpr ? bpr : w * 4);
    if (provider && ((dust_cg_provider_t *)provider)->data) {
        size_t sz = (size_t)img->bytes_per_row * img->height;
        img->data = malloc(sz ? sz : 4);
        if (img->data) {
            size_t copy = ((dust_cg_provider_t *)provider)->size;
            if (copy > sz) copy = sz;
            memcpy(img->data, ((dust_cg_provider_t *)provider)->data, copy);
            img->owns_data = 1;
        }
    }
    return img;
}
static size_t shim_CGImageGetWidth(void *img) { return img ? ((dust_cg_image_t *)img)->width : 0; }
static size_t shim_CGImageGetHeight(void *img) { return img ? ((dust_cg_image_t *)img)->height : 0; }
static void *shim_CGImageRetain(void *img) {
    if (img) ((dust_cg_image_t *)img)->refcount++;
    return img;
}
static void shim_CGImageRelease(void *img) {
    if (!img) return;
    dust_cg_image_t *g = (dust_cg_image_t *)img;
    if (--g->refcount <= 0) {
        if (g->owns_data) free(g->data);
        free(g);
    }
}

static void *shim_CGBitmapContextCreate(void *data, size_t w, size_t h, size_t bpc,
                                        size_t bpr, void *cs, uint32_t bitmapInfo) {
    (void)bpc; (void)cs; (void)bitmapInfo;
    dust_cg_image_t *ctx = (dust_cg_image_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->refcount = 1;
    ctx->width = (uint32_t)w;
    ctx->height = (uint32_t)h;
    ctx->bytes_per_row = (uint32_t)(bpr ? bpr : w * 4);
    if (data) {
        ctx->data = data;
        ctx->owns_data = 0;
    } else {
        size_t sz = (size_t)ctx->bytes_per_row * ctx->height;
        ctx->data = calloc(1, sz ? sz : 4);
        ctx->owns_data = 1;
    }
    return ctx;
}
static void *shim_CGContextRetain(void *ctx) { return shim_CGImageRetain(ctx); }
static void  shim_CGContextRelease(void *ctx) { shim_CGImageRelease(ctx); }
static void  shim_CGContextSetBlendMode(void *ctx, int mode) { (void)ctx; (void)mode; }
static DUST_SOFTFP void shim_CGContextDrawImage(void *ctx_v, DustCGRect rect, void *img_v) {
    (void)rect;
    dust_cg_image_t *ctx = (dust_cg_image_t *)ctx_v;
    dust_cg_image_t *img = (dust_cg_image_t *)img_v;
    if (!ctx || !img || !ctx->data || !img->data) return;
    uint32_t rows = (ctx->height < img->height) ? ctx->height : img->height;
    uint32_t bpr  = (ctx->bytes_per_row < img->bytes_per_row) ? ctx->bytes_per_row : img->bytes_per_row;
    for (uint32_t y = 0; y < rows; y++) {
        memcpy((uint8_t *)ctx->data + (size_t)y * ctx->bytes_per_row,
               (const uint8_t *)img->data + (size_t)y * img->bytes_per_row, bpr);
    }
}

static void *shim_CGColorRetain(void *c) {
    if (c) ((dust_cg_color_t *)c)->refcount++;
    return c;
}
static void shim_CGColorRelease(void *c) {
    if (c && --((dust_cg_color_t *)c)->refcount <= 0) free(c);
}
static uint8_t shim_CGColorEqualToColor(void *a, void *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    return memcmp(((dust_cg_color_t *)a)->rgba, ((dust_cg_color_t *)b)->rgba, sizeof(float) * 4) == 0 ? 1 : 0;
}
static const float *shim_CGColorGetComponents(void *c) {
    static const float fallback[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    return c ? ((dust_cg_color_t *)c)->rgba : fallback;
}
static size_t shim_CGColorGetNumberOfComponents(void *c) { (void)c; return 4; }

static uint8_t shim_CATransform3DEqualToTransform(const void *a, const void *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    return memcmp(a, b, 64) == 0 ? 1 : 0;
}

static id shim_NSStringFromUIEdgeInsets(float top, float left, float bottom, float right) {
    char buf[96];
    snprintf(buf, sizeof(buf), "{%g, %g, %g, %g}", top, left, bottom, right);
    return dust_nsstring_create(buf);
}

static DUST_SOFTFP void shim_UIGraphicsBeginImageContextWithOptions(DustCGSize size, uint8_t opaque, float scale) {
    (void)opaque; (void)scale;
    if (g_uigraphics_ctx) {
        shim_CGContextRelease(g_uigraphics_ctx);
        g_uigraphics_ctx = NULL;
    }
    size_t w = (size.width > 0.0f) ? (size_t)size.width : 1u;
    size_t h = (size.height > 0.0f) ? (size_t)size.height : 1u;
    g_uigraphics_ctx = (dust_cg_image_t *)shim_CGBitmapContextCreate(NULL, w, h, 8, w * 4, NULL, 0);
}
static void shim_UIGraphicsEndImageContext(void) {
    if (g_uigraphics_ctx) {
        shim_CGContextRelease(g_uigraphics_ctx);
        g_uigraphics_ctx = NULL;
    }
}
static void *shim_UIGraphicsGetCurrentContext(void) {
    return g_uigraphics_ctx;
}
static id shim_UIGraphicsGetImageFromCurrentImageContext(void) {
    Class cUIImage = dust_objc_lookUpClass("UIImage");
    return cUIImage ? dust_objc_alloc(cUIImage) : nil;
}

static dust_cg_image_t *decode_image_bytes(const uint8_t *raw, size_t len) {
    uint32_t w = 1, h = 1;
    uint8_t *rgba = NULL;
    /* Decode uncompressed 24-bit or 32-bit Windows BMP (e.g. Content/gfx/ui/1x1.bmp) */
    if (raw && len >= 54 && raw[0] == 'B' && raw[1] == 'M') {
        uint32_t px_off = (uint32_t)raw[10] | ((uint32_t)raw[11] << 8) |
                          ((uint32_t)raw[12] << 16) | ((uint32_t)raw[13] << 24);
        int32_t bw = (int32_t)((uint32_t)raw[18] | ((uint32_t)raw[19] << 8) |
                               ((uint32_t)raw[20] << 16) | ((uint32_t)raw[21] << 24));
        int32_t bh = (int32_t)((uint32_t)raw[22] | ((uint32_t)raw[23] << 8) |
                               ((uint32_t)raw[24] << 16) | ((uint32_t)raw[25] << 24));
        uint16_t bpp = (uint16_t)(raw[28] | (raw[29] << 8));
        int top_down = (bh < 0);
        uint32_t abs_h = (uint32_t)(top_down ? -bh : bh);
        if (bw > 0 && bw <= 4096 && abs_h > 0 && abs_h <= 4096 && (bpp == 24 || bpp == 32) && px_off < len) {
            w = (uint32_t)bw;
            h = abs_h;
            uint32_t row_stride = ((w * (bpp / 8u) + 3u) & ~3u);
            rgba = (uint8_t *)calloc((size_t)w * h, 4);
            if (rgba) {
                for (uint32_t y = 0; y < h; y++) {
                    uint32_t sy = top_down ? y : (h - 1u - y);
                    size_t src_row = px_off + (size_t)sy * row_stride;
                    for (uint32_t x = 0; x < w; x++) {
                        size_t sp = src_row + (size_t)x * (bpp / 8u);
                        uint8_t *dp = rgba + ((size_t)y * w + x) * 4u;
                        if (sp + (bpp / 8u) <= len) {
                            dp[0] = raw[sp + 2]; /* R */
                            dp[1] = raw[sp + 1]; /* G */
                            dp[2] = raw[sp + 0]; /* B */
                            dp[3] = (bpp == 32) ? raw[sp + 3] : 255u;
                        } else {
                            dp[0] = dp[1] = dp[2] = dp[3] = 255u;
                        }
                    }
                }
            }
        }
    }
    if (!rgba) {
        w = 1; h = 1;
        rgba = (uint8_t *)malloc(4);
        if (rgba) { rgba[0] = 255; rgba[1] = 255; rgba[2] = 255; rgba[3] = 255; }
    }
    dust_cg_image_t *img = (dust_cg_image_t *)calloc(1, sizeof(*img));
    if (!img) { free(rgba); return NULL; }
    img->refcount = 1;
    img->width = w;
    img->height = h;
    img->bytes_per_row = w * 4u;
    img->data = rgba;
    img->owns_data = 1;
    return img;
}

id dust_uiimage_initWithData(id self, SEL _cmd, id data) {
    (void)_cmd;
    if (!self) return nil;
    const uint8_t *raw = (const uint8_t *)dust_nsdata_bytes(data);
    size_t len = dust_nsdata_length(data);
    if (self->priv) shim_CGImageRelease(self->priv);
    self->priv = decode_image_bytes(raw, len);
    return self;
}

id dust_uiimage_imageWithData(id self, SEL _cmd, id data) {
    (void)self; (void)_cmd;
    if (!data) return nil;
    Class cUIImage = dust_objc_lookUpClass("UIImage");
    id obj = cUIImage ? dust_objc_alloc(cUIImage) : nil;
    if (!obj) return nil;
    return dust_uiimage_initWithData(obj, _cmd, data);
}

void *dust_uiimage_CGImage(id self, SEL _cmd) {
    (void)_cmd;
    if (!self) return NULL;
    if (!self->priv) self->priv = decode_image_bytes(NULL, 0);
    return self->priv;
}

DUST_SOFTFP DustCGSize dust_uiimage_size(id self, SEL _cmd) {
    (void)_cmd;
    DustCGSize sz = { 1.0f, 1.0f };
    if (self && self->priv) {
        dust_cg_image_t *img = (dust_cg_image_t *)self->priv;
        sz.width = (float)img->width;
        sz.height = (float)img->height;
    }
    return sz;
}

DUST_SOFTFP float dust_uiimage_scale(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return 1.0f;
}

void dust_uiimage_dealloc(id self, SEL _cmd) {
    (void)_cmd;
    if (self && self->priv) {
        shim_CGImageRelease(self->priv);
        self->priv = NULL;
    }
    free(self);
}

/* --------------------------------------------------------------------------
 * Symbol table export
 * -------------------------------------------------------------------------- */
static const dust_sym_t g_uikit_syms[] = {
    { "_UIApplicationMain",                              (void *)shim_UIApplicationMain },
    { "_CACurrentMediaTime",                             (void *)shim_CACurrentMediaTime },
    { "_CGRectZero",                                     (void *)&g_CGRectZero },
    { "_CGPointZero",                                    (void *)&g_CGPointZero },
    { "_CGSizeZero",                                     (void *)&g_CGSizeZero },
    { "_kEAGLDrawablePropertyRetainedBacking",           (void *)&g_kEAGLDrawablePropertyRetainedBacking },
    { "_kEAGLDrawablePropertyColorFormat",               (void *)&g_kEAGLDrawablePropertyColorFormat },
    { "_kEAGLColorFormatRGBA8",                          (void *)&g_kEAGLColorFormatRGBA8 },
    { "_kEAGLColorFormatRGB565",                         (void *)&g_kEAGLColorFormatRGB565 },
    { "_UIApplicationDidBecomeActiveNotification",       (void *)&g_UIApplicationDidBecomeActiveNotification },
    { "_UIApplicationWillResignActiveNotification",      (void *)&g_UIApplicationWillResignActiveNotification },
    { "_UIApplicationDidEnterBackgroundNotification",    (void *)&g_UIApplicationDidEnterBackgroundNotification },
    { "_UIApplicationWillEnterForegroundNotification",   (void *)&g_UIApplicationWillEnterForegroundNotification },
    { "_UIApplicationWillTerminateNotification",         (void *)&g_UIApplicationWillTerminateNotification },
    { "_UIApplicationDidReceiveMemoryWarningNotification",(void *)&g_UIApplicationDidReceiveMemoryWarningNotification },
    { "_UIDeviceOrientationDidChangeNotification",       (void *)&g_UIDeviceOrientationDidChangeNotification },
    { "_GKPlayerAuthenticationDidChangeNotificationName",(void *)&g_GKPlayerAuthenticationDidChangeNotificationName },
    /* CoreGraphics / UIKit Graphics / QuartzCore */
    { "_CGBitmapContextCreate",                          (void *)shim_CGBitmapContextCreate },
    { "_CGContextDrawImage",                             (void *)shim_CGContextDrawImage },
    { "_CGContextSetBlendMode",                          (void *)shim_CGContextSetBlendMode },
    { "_CGContextRetain",                                (void *)shim_CGContextRetain },
    { "_CGContextRelease",                               (void *)shim_CGContextRelease },
    { "_CGImageCreate",                                  (void *)shim_CGImageCreate },
    { "_CGImageGetWidth",                                (void *)shim_CGImageGetWidth },
    { "_CGImageGetHeight",                               (void *)shim_CGImageGetHeight },
    { "_CGImageRetain",                                  (void *)shim_CGImageRetain },
    { "_CGImageRelease",                                 (void *)shim_CGImageRelease },
    { "_CGColorSpaceCreateDeviceRGB",                    (void *)shim_CGColorSpaceCreateDeviceRGB },
    { "_CGColorSpaceRetain",                             (void *)shim_CGColorSpaceRetain },
    { "_CGColorSpaceRelease",                            (void *)shim_CGColorSpaceRelease },
    { "_CGDataProviderCreateWithData",                   (void *)shim_CGDataProviderCreateWithData },
    { "_CGDataProviderRetain",                           (void *)shim_CGDataProviderRetain },
    { "_CGDataProviderRelease",                          (void *)shim_CGDataProviderRelease },
    { "_CGColorEqualToColor",                            (void *)shim_CGColorEqualToColor },
    { "_CGColorGetComponents",                           (void *)shim_CGColorGetComponents },
    { "_CGColorGetNumberOfComponents",                   (void *)shim_CGColorGetNumberOfComponents },
    { "_CGColorRetain",                                  (void *)shim_CGColorRetain },
    { "_CGColorRelease",                                 (void *)shim_CGColorRelease },
    { "_CATransform3DEqualToTransform",                  (void *)shim_CATransform3DEqualToTransform },
    { "_NSStringFromUIEdgeInsets",                       (void *)shim_NSStringFromUIEdgeInsets },
    { "_UIGraphicsBeginImageContextWithOptions",         (void *)shim_UIGraphicsBeginImageContextWithOptions },
    { "_UIGraphicsEndImageContext",                      (void *)shim_UIGraphicsEndImageContext },
    { "_UIGraphicsGetCurrentContext",                    (void *)shim_UIGraphicsGetCurrentContext },
    { "_UIGraphicsGetImageFromCurrentImageContext",      (void *)shim_UIGraphicsGetImageFromCurrentImageContext },
};

const dust_sym_t *dust_get_uikit_symbols(size_t *count) {
    if (count) *count = sizeof(g_uikit_syms) / sizeof(g_uikit_syms[0]);
    return g_uikit_syms;
}
