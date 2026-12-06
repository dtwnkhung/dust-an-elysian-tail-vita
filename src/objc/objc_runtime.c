#include "objc/objc_runtime.h"
#include "loader/macho_loader.h"
#include "reimpl/logger.h"
#include "reimpl/mach_gc_shim.h"
#include "reimpl/mem_profiler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#endif

/* --------------------------------------------------------------------------
 * Locking
 * -------------------------------------------------------------------------- */
#ifdef __vita__
static SceKernelLwMutexWork g_objc_mtx;
static int g_objc_mtx_init = 0;

static void objc_lock(void) {
    if (g_objc_mtx_init) sceKernelLockLwMutex(&g_objc_mtx, 1, NULL);
}
static void objc_unlock(void) {
    if (g_objc_mtx_init) sceKernelUnlockLwMutex(&g_objc_mtx, 1);
}
#else
static pthread_mutex_t g_objc_mtx = PTHREAD_MUTEX_INITIALIZER;
static void objc_lock(void) { pthread_mutex_lock(&g_objc_mtx); }
static void objc_unlock(void) { pthread_mutex_unlock(&g_objc_mtx); }
#endif

/* --------------------------------------------------------------------------
 * Selector intern table
 * -------------------------------------------------------------------------- */
#define MAX_SELECTORS 4096
static char  *g_selectors[MAX_SELECTORS];
static size_t g_selector_count = 0;

SEL dust_sel_registerName(const char *str) {
    if (!str) return NULL;
    objc_lock();
    for (size_t i = 0; i < g_selector_count; i++) {
        if (strcmp(g_selectors[i], str) == 0) {
            SEL res = g_selectors[i];
            objc_unlock();
            return res;
        }
    }
    if (g_selector_count < MAX_SELECTORS) {
        size_t len = strlen(str) + 1;
        char *copy = (char *)malloc(len);
        if (copy) {
            memcpy(copy, str, len);
            g_selectors[g_selector_count++] = copy;
            objc_unlock();
            return copy;
        }
    }
    objc_unlock();
    return str;
}

const char *dust_sel_getName(SEL sel) {
    return sel ? sel : "<null selector>";
}

BOOL dust_sel_isEqual(SEL lhs, SEL rhs) {
    if (lhs == rhs) return YES;
    if (!lhs || !rhs) return NO;
    return strcmp(lhs, rhs) == 0 ? YES : NO;
}

/* --------------------------------------------------------------------------
 * Class registry & static class/metaclass definitions
 * -------------------------------------------------------------------------- */
#define MAX_CLASSES 512
static Class  g_classes[MAX_CLASSES];
static size_t g_class_count = 0;

/* Macro to define static class + metaclass pair for exported _OBJC_CLASS_$_* */
#define DEFINE_BUILTIN_CLASS(cls_name) \
    static struct dust_objc_class g_meta_##cls_name; \
    static struct dust_objc_class g_cls_##cls_name = { \
        .isa = &g_meta_##cls_name, \
        .superclass = NULL, \
        .flags = DUST_CLS_REGISTERED, \
        .name = #cls_name, \
        .instance_size = sizeof(struct dust_objc_object), \
    }; \
    static struct dust_objc_class g_meta_##cls_name = { \
        .isa = &g_meta_NSObject, \
        .superclass = NULL, \
        .flags = DUST_CLS_META | DUST_CLS_REGISTERED, \
        .name = #cls_name, \
        .instance_size = sizeof(struct dust_objc_class), \
    }

/* Forward declare NSObject metaclass for macro */
static struct dust_objc_class g_meta_NSObject;

/* Foundation classes */
DEFINE_BUILTIN_CLASS(NSObject);
DEFINE_BUILTIN_CLASS(NSString);
DEFINE_BUILTIN_CLASS(NSMutableString);
DEFINE_BUILTIN_CLASS(NSArray);
DEFINE_BUILTIN_CLASS(NSMutableArray);
DEFINE_BUILTIN_CLASS(NSDictionary);
DEFINE_BUILTIN_CLASS(NSMutableDictionary);
DEFINE_BUILTIN_CLASS(NSData);
DEFINE_BUILTIN_CLASS(NSMutableData);
DEFINE_BUILTIN_CLASS(NSNumber);
DEFINE_BUILTIN_CLASS(NSValue);
DEFINE_BUILTIN_CLASS(NSNull);
DEFINE_BUILTIN_CLASS(NSSet);
DEFINE_BUILTIN_CLASS(NSMutableSet);
DEFINE_BUILTIN_CLASS(NSBundle);
DEFINE_BUILTIN_CLASS(NSFileManager);
DEFINE_BUILTIN_CLASS(NSLocale);
DEFINE_BUILTIN_CLASS(NSTimeZone);
DEFINE_BUILTIN_CLASS(NSNotificationCenter);
DEFINE_BUILTIN_CLASS(NSNotification);
DEFINE_BUILTIN_CLASS(NSUserDefaults);
DEFINE_BUILTIN_CLASS(NSThread);
DEFINE_BUILTIN_CLASS(NSRunLoop);
DEFINE_BUILTIN_CLASS(NSAutoreleasePool);
DEFINE_BUILTIN_CLASS(NSException);
DEFINE_BUILTIN_CLASS(NSError);
DEFINE_BUILTIN_CLASS(NSMethodSignature);
DEFINE_BUILTIN_CLASS(NSInvocation);
DEFINE_BUILTIN_CLASS(NSDate);
DEFINE_BUILTIN_CLASS(NSTimer);
DEFINE_BUILTIN_CLASS(NSURL);
DEFINE_BUILTIN_CLASS(NSProcessInfo);
DEFINE_BUILTIN_CLASS(NSOperationQueue);
DEFINE_BUILTIN_CLASS(NSKeyedArchiver);
DEFINE_BUILTIN_CLASS(NSKeyedUnarchiver);
DEFINE_BUILTIN_CLASS(NSCharacterSet);

/* UIKit / CoreAnimation / EAGL classes */
DEFINE_BUILTIN_CLASS(UIResponder);
DEFINE_BUILTIN_CLASS(UIApplication);
DEFINE_BUILTIN_CLASS(UIWindow);
DEFINE_BUILTIN_CLASS(UIView);
DEFINE_BUILTIN_CLASS(UIViewController);
DEFINE_BUILTIN_CLASS(UINavigationController);
DEFINE_BUILTIN_CLASS(UIScrollView);
DEFINE_BUILTIN_CLASS(UIAlertView);
DEFINE_BUILTIN_CLASS(UIAlertController);
DEFINE_BUILTIN_CLASS(UIDevice);
DEFINE_BUILTIN_CLASS(UIScreen);
DEFINE_BUILTIN_CLASS(UIColor);
DEFINE_BUILTIN_CLASS(UIImage);
DEFINE_BUILTIN_CLASS(UIFont);
DEFINE_BUILTIN_CLASS(UITouch);
DEFINE_BUILTIN_CLASS(UIEvent);
DEFINE_BUILTIN_CLASS(UIGestureRecognizer);
DEFINE_BUILTIN_CLASS(UITapGestureRecognizer);
DEFINE_BUILTIN_CLASS(UIPanGestureRecognizer);
DEFINE_BUILTIN_CLASS(UIPinchGestureRecognizer);
DEFINE_BUILTIN_CLASS(UILabel);
DEFINE_BUILTIN_CLASS(UIButton);
DEFINE_BUILTIN_CLASS(UITextField);
DEFINE_BUILTIN_CLASS(CALayer);
DEFINE_BUILTIN_CLASS(CAEAGLLayer);
DEFINE_BUILTIN_CLASS(CADisplayLink);
DEFINE_BUILTIN_CLASS(EAGLContext);

/* GameKit / CloudKit / CoreMotion / Social */
DEFINE_BUILTIN_CLASS(GKLocalPlayer);
DEFINE_BUILTIN_CLASS(GKAchievement);
DEFINE_BUILTIN_CLASS(GKScore);
DEFINE_BUILTIN_CLASS(GKLeaderboard);
DEFINE_BUILTIN_CLASS(GKGameCenterViewController);
DEFINE_BUILTIN_CLASS(CKContainer);
DEFINE_BUILTIN_CLASS(CKDatabase);
DEFINE_BUILTIN_CLASS(CKRecord);
DEFINE_BUILTIN_CLASS(CKRecordID);
DEFINE_BUILTIN_CLASS(CKQuery);
DEFINE_BUILTIN_CLASS(CMMotionManager);
DEFINE_BUILTIN_CLASS(SLComposeViewController);
DEFINE_BUILTIN_CLASS(TWTweetComposeViewController);

/* GameController / AVFoundation (populated by @gfx-audio-io) */
DEFINE_BUILTIN_CLASS(GCController);
DEFINE_BUILTIN_CLASS(GCExtendedGamepad);
DEFINE_BUILTIN_CLASS(GCGamepad);
DEFINE_BUILTIN_CLASS(GCControllerButtonInput);
DEFINE_BUILTIN_CLASS(GCControllerDirectionPad);
DEFINE_BUILTIN_CLASS(GCControllerAxisInput);
DEFINE_BUILTIN_CLASS(AVPlayer);
DEFINE_BUILTIN_CLASS(AVPlayerItem);
DEFINE_BUILTIN_CLASS(AVPlayerLayer);
DEFINE_BUILTIN_CLASS(AVURLAsset);
DEFINE_BUILTIN_CLASS(AVAsset);
DEFINE_BUILTIN_CLASS(AVAudioSession);
DEFINE_BUILTIN_CLASS(MPMoviePlayerController);

static void register_builtin_locked(Class cls, Class super_cls) {
    cls->superclass = super_cls;
    if (cls->isa) {
        cls->isa->superclass = super_cls ? super_cls->isa : &g_cls_NSObject;
        cls->isa->isa = &g_meta_NSObject;
    }
    for (size_t i = 0; i < g_class_count; i++) {
        if (g_classes[i] == cls) return;
    }
    if (g_class_count < MAX_CLASSES) {
        g_classes[g_class_count++] = cls;
    }
}

static Class find_class_locked(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; i < g_class_count; i++) {
        if (g_classes[i] && g_classes[i]->name && strcmp(g_classes[i]->name, name) == 0) {
            return g_classes[i];
        }
    }
    return NULL;
}

Class dust_objc_lookUpClass(const char *name) {
    if (!name) return NULL;
    objc_lock();
    Class cls = find_class_locked(name);
    objc_unlock();
    return cls;
}

Class dust_objc_getClass(const char *name) {
    Class cls = dust_objc_lookUpClass(name);
    if (!cls && name) {
        DUST_LOGW("objc_getClass: unknown class '%s'", name);
    }
    return cls;
}

Class dust_objc_getMetaClass(const char *name) {
    Class cls = dust_objc_lookUpClass(name);
    return cls ? cls->isa : NULL;
}

Class dust_objc_allocateClassPair(Class superclass, const char *name, size_t extraBytes) {
    if (!name) return NULL;
    objc_lock();
    Class existing = find_class_locked(name);
    if (existing) {
        objc_unlock();
        return existing;
    }
    objc_unlock();

    Class cls = (Class)calloc(1, sizeof(struct dust_objc_class));
    Class meta = (Class)calloc(1, sizeof(struct dust_objc_class));
    if (!cls || !meta) {
        free(cls);
        free(meta);
        return NULL;
    }

    char *name_copy = strdup(name);
    cls->isa = meta;
    cls->superclass = superclass ? superclass : &g_cls_NSObject;
    cls->name = name_copy;
    cls->instance_size = (cls->superclass ? cls->superclass->instance_size : sizeof(struct dust_objc_object)) + extraBytes;
    cls->flags = 0;

    meta->isa = &g_meta_NSObject;
    meta->superclass = cls->superclass ? cls->superclass->isa : &g_meta_NSObject;
    meta->name = name_copy;
    meta->instance_size = sizeof(struct dust_objc_class);
    meta->flags = DUST_CLS_META;

    return cls;
}

void dust_objc_registerClassPair(Class cls) {
    if (!cls) return;
    objc_lock();
    cls->flags |= DUST_CLS_REGISTERED;
    if (cls->isa) cls->isa->flags |= DUST_CLS_REGISTERED;
    if (!find_class_locked(cls->name) && g_class_count < MAX_CLASSES) {
        g_classes[g_class_count++] = cls;
    }
    objc_unlock();
}

Class dust_objc_register_class(const char *name, const char *super_name, size_t extra_size) {
    if (!name) return NULL;
    Class existing = dust_objc_lookUpClass(name);
    if (existing) return existing;

    Class super_cls = super_name ? dust_objc_lookUpClass(super_name) : &g_cls_NSObject;
    if (!super_cls) super_cls = &g_cls_NSObject;

    Class cls = dust_objc_allocateClassPair(super_cls, name, extra_size);
    if (cls) {
        dust_objc_registerClassPair(cls);
    }
    return cls;
}

/* --------------------------------------------------------------------------
 * Methods & Ivars
 * -------------------------------------------------------------------------- */
static Method find_method_in_class_locked(Class cls, SEL sel) {
    if (!cls || !sel) return NULL;
    if (((uintptr_t)cls & 3u) != 0 || ((uintptr_t)cls->methods & 3u) != 0 || cls->method_count > 4096u) {
        static int s_bad_cls = 0;
        if (s_bad_cls < 16) {
            s_bad_cls++;
            DUST_LOGE("objc_msgSend: CORRUPT Class %p (methods=%p count=%lu super=%p) for sel='%s'",
                      (void *)cls, (void *)cls->methods, (unsigned long)cls->method_count,
                      (void *)cls->superclass, sel);
        }
        return NULL;
    }
    for (size_t i = 0; i < cls->method_count; i++) {
        SEL s = cls->methods[i].sel;
        if (s == sel || (s && strcmp(s, sel) == 0)) {
            return &cls->methods[i];
        }
    }
    return NULL;
}

static Method lookup_method_locked(Class cls, SEL sel) {
    Class cur = cls;
    int depth = 0;
    while (cur && depth < 64) {
        if (((uintptr_t)cur & 3u) != 0 || ((uintptr_t)cur->methods & 3u) != 0 || cur->method_count > 4096u) {
            static int s_bad_chain = 0;
            if (s_bad_chain < 16) {
                s_bad_chain++;
                DUST_LOGE("objc_msgSend: CORRUPT isa chain cur=%p (root=%p) sel='%s'",
                          (void *)cur, (void *)cls, sel);
            }
            return NULL;
        }
        Method m = find_method_in_class_locked(cur, sel);
        if (m) return m;
        cur = cur->superclass;
        depth++;
    }
    return NULL;
}

BOOL dust_class_addMethod(Class cls, SEL name, IMP imp, const char *types) {
    if (!cls || !name || !imp) return NO;
    SEL interned = dust_sel_registerName(name);
    objc_lock();
    if (find_method_in_class_locked(cls, interned)) {
        objc_unlock();
        return NO;
    }
    if (cls->method_count >= cls->method_cap) {
        size_t new_cap = cls->method_cap ? cls->method_cap * 2 : 16;
        struct dust_objc_method *arr = (struct dust_objc_method *)realloc(
            cls->methods, new_cap * sizeof(struct dust_objc_method));
        if (!arr) {
            objc_unlock();
            return NO;
        }
        cls->methods = arr;
        cls->method_cap = new_cap;
    }
    cls->methods[cls->method_count].sel = interned;
    cls->methods[cls->method_count].imp = imp;
    cls->methods[cls->method_count].types = types ? strdup(types) : "@@:";
    cls->method_count++;
    objc_unlock();
    return YES;
}

IMP dust_class_replaceMethod(Class cls, SEL name, IMP imp, const char *types) {
    if (!cls || !name || !imp) return NULL;
    SEL interned = dust_sel_registerName(name);
    objc_lock();
    Method m = find_method_in_class_locked(cls, interned);
    if (m) {
        IMP old = m->imp;
        m->imp = imp;
        if (types) m->types = strdup(types);
        objc_unlock();
        return old;
    }
    objc_unlock();
    dust_class_addMethod(cls, interned, imp, types);
    return NULL;
}

int dust_objc_add_method(Class cls, const char *sel_name, void *imp, const char *types) {
    if (!cls || !sel_name || !imp) return -1;
    dust_class_replaceMethod(cls, dust_sel_registerName(sel_name), (IMP)imp, types);
    return 0;
}

int dust_objc_add_class_method(Class cls, const char *sel_name, void *imp, const char *types) {
    if (!cls || !cls->isa || !sel_name || !imp) return -1;
    dust_class_replaceMethod(cls->isa, dust_sel_registerName(sel_name), (IMP)imp, types);
    return 0;
}

BOOL dust_class_addIvar(Class cls, const char *name, size_t size, uint8_t alignment, const char *types) {
    if (!cls || !name) return NO;
    objc_lock();
    size_t align = (alignment < 20) ? (1u << alignment) : 4u;
    if (align < 1) align = 1;
    size_t off = (cls->instance_size + (align - 1)) & ~(align - 1);

    if (cls->ivar_count >= cls->ivar_cap) {
        size_t new_cap = cls->ivar_cap ? cls->ivar_cap * 2 : 8;
        struct dust_objc_ivar *arr = (struct dust_objc_ivar *)realloc(
            cls->ivars, new_cap * sizeof(struct dust_objc_ivar));
        if (!arr) {
            objc_unlock();
            return NO;
        }
        cls->ivars = arr;
        cls->ivar_cap = new_cap;
    }
    cls->ivars[cls->ivar_count].name = strdup(name);
    cls->ivars[cls->ivar_count].type = types ? strdup(types) : "@";
    cls->ivars[cls->ivar_count].offset = (ptrdiff_t)off;
    cls->ivars[cls->ivar_count].size = size;
    cls->ivar_count++;
    cls->instance_size = off + size;
    objc_unlock();
    return YES;
}

Method dust_class_getInstanceMethod(Class cls, SEL name) {
    if (!cls || !name) return NULL;
    objc_lock();
    Method m = lookup_method_locked(cls, name);
    objc_unlock();
    return m;
}

Method dust_class_getClassMethod(Class cls, SEL name) {
    if (!cls || !cls->isa || !name) return NULL;
    return dust_class_getInstanceMethod(cls->isa, name);
}

static void *dust_objc_nil_imp(id self, SEL sel, ...) {
    (void)self;
    (void)sel;
    return NULL;
}

IMP dust_class_getMethodImplementation(Class cls, SEL name) {
    Method m = dust_class_getInstanceMethod(cls, name);
    return m ? m->imp : (IMP)dust_objc_nil_imp;
}

BOOL dust_class_respondsToSelector(Class cls, SEL sel) {
    return dust_class_getInstanceMethod(cls, sel) != NULL ? YES : NO;
}

Class dust_class_getSuperclass(Class cls) {
    return cls ? cls->superclass : NULL;
}

const char *dust_class_getName(Class cls) {
    return (cls && cls->name) ? cls->name : "nil";
}

size_t dust_class_getInstanceSize(Class cls) {
    return cls ? cls->instance_size : 0;
}

BOOL dust_class_isMetaClass(Class cls) {
    return (cls && (cls->flags & DUST_CLS_META)) ? YES : NO;
}

Ivar dust_class_getInstanceVariable(Class cls, const char *name) {
    if (!cls || !name) return NULL;
    objc_lock();
    Class cur = cls;
    while (cur) {
        for (size_t i = 0; i < cur->ivar_count; i++) {
            if (cur->ivars[i].name && strcmp(cur->ivars[i].name, name) == 0) {
                Ivar iv = &cur->ivars[i];
                objc_unlock();
                return iv;
            }
        }
        cur = cur->superclass;
    }
    objc_unlock();
    return NULL;
}

id dust_class_createInstance(Class cls, size_t extraBytes) {
    if (!cls) return nil;
    size_t sz = cls->instance_size + extraBytes;
    if (sz < sizeof(struct dust_objc_object)) sz = sizeof(struct dust_objc_object);
    id obj = (id)calloc(1, sz);
    if (!obj) return nil;
    obj->isa = cls;
    obj->retain_count = 1;
    return obj;
}

id dust_objc_alloc(Class cls) {
    return dust_class_createInstance(cls, 0);
}

void *dust_objc_get_priv(id obj) {
    return obj ? obj->priv : NULL;
}

void dust_objc_set_priv(id obj, void *priv) {
    if (obj) obj->priv = priv;
}

Class dust_object_getClass(id obj) {
    return obj ? obj->isa : Nil;
}

Class dust_object_setClass(id obj, Class cls) {
    if (!obj) return Nil;
    Class old = obj->isa;
    obj->isa = cls;
    return old;
}

const char *dust_object_getClassName(id obj) {
    if (!obj || !obj->isa) return "nil";
    return dust_class_getName(obj->isa);
}

id dust_object_getIvar(id obj, Ivar ivar) {
    if (!obj || !ivar) return nil;
    return *(id *)((uint8_t *)obj + ivar->offset);
}

void dust_object_setIvar(id obj, Ivar ivar, id value) {
    if (!obj || !ivar) return;
    *(id *)((uint8_t *)obj + ivar->offset) = value;
}

Ivar dust_object_getInstanceVariable(id obj, const char *name, void **outValue) {
    if (!obj || !name) return NULL;
    Ivar iv = dust_class_getInstanceVariable(obj->isa, name);
    if (iv && outValue) {
        *outValue = *(void **)((uint8_t *)obj + iv->offset);
    }
    return iv;
}

Ivar dust_object_setInstanceVariable(id obj, const char *name, void *value) {
    if (!obj || !name) return NULL;
    Ivar iv = dust_class_getInstanceVariable(obj->isa, name);
    if (iv) {
        *(void **)((uint8_t *)obj + iv->offset) = value;
    }
    return iv;
}

ptrdiff_t dust_ivar_getOffset(Ivar v) { return v ? v->offset : 0; }
const char *dust_ivar_getName(Ivar v) { return v ? v->name : NULL; }
const char *dust_ivar_getTypeEncoding(Ivar v) { return v ? v->type : NULL; }

SEL dust_method_getName(Method m) { return m ? m->sel : NULL; }
IMP dust_method_getImplementation(Method m) { return m ? m->imp : NULL; }
IMP dust_method_setImplementation(Method m, IMP imp) {
    if (!m) return NULL;
    IMP old = m->imp;
    m->imp = imp;
    return old;
}
const char *dust_method_getTypeEncoding(Method m) { return m ? m->types : NULL; }

/* --------------------------------------------------------------------------
 * IMP Lookup for abi_bridge.S (dust_objc_msgSend / Super / Super2)
 * -------------------------------------------------------------------------- */
static uint32_t g_missing_sel_log_count = 0;

void *dust_objc_lookup_imp(void *self_ptr, const char *sel) {
    dust_mach_gc_poll_safepoint();
    id self = (id)self_ptr;
    if (!self || !sel) return (void *)dust_objc_nil_imp;
    Class cls = self->isa;
    if (!cls) return (void *)dust_objc_nil_imp;

    objc_lock();
    Method m = lookup_method_locked(cls, sel);
    IMP imp = m ? m->imp : NULL;
    objc_unlock();

    if (imp) return (void *)imp;

    if (g_missing_sel_log_count < 200) {
        g_missing_sel_log_count++;
        int bad = (((uintptr_t)cls & 3u) != 0 || ((uintptr_t)cls->methods & 3u) != 0 || cls->method_count > 4096u);
        if (bad) {
            DUST_LOGE("objc_msgSend: BAD self=%p isa=%p sel='%s'", (void *)self, (void *)cls, sel);
        } else {
            DUST_LOGW("objc_msgSend: unhandled %c[%s %s]",
                      (cls->flags & DUST_CLS_META) ? '+' : '-',
                      cls->name ? cls->name : "?",
                      sel);
        }
    }
    return (void *)dust_objc_nil_imp;
}

void *dust_objc_lookup_super_imp(void *super_ptr, const char *sel) {
    struct dust_objc_super *sup = (struct dust_objc_super *)super_ptr;
    if (!sup || !sup->receiver || !sup->super_class || !sel) {
        return (void *)dust_objc_nil_imp;
    }
    objc_lock();
    Method m = lookup_method_locked(sup->super_class, sel);
    IMP imp = m ? m->imp : NULL;
    objc_unlock();
    return imp ? (void *)imp : (void *)dust_objc_nil_imp;
}

void *dust_objc_lookup_super2_imp(void *super_ptr, const char *sel) {
    struct dust_objc_super *sup = (struct dust_objc_super *)super_ptr;
    if (!sup || !sup->receiver || !sup->super_class || !sup->super_class->superclass || !sel) {
        return (void *)dust_objc_nil_imp;
    }
    objc_lock();
    Method m = lookup_method_locked(sup->super_class->superclass, sel);
    IMP imp = m ? m->imp : NULL;
    objc_unlock();
    return imp ? (void *)imp : (void *)dust_objc_nil_imp;
}

/* Convenience C-to-ObjC dispatch */
id dust_objc_send0(id self, const char *sel) {
    if (!self || !sel) return nil;
    typedef id (*fn0_t)(id, SEL);
    fn0_t fn = (fn0_t)dust_objc_lookup_imp(self, sel);
    return fn(self, dust_sel_registerName(sel));
}

id dust_objc_send1(id self, const char *sel, void *a1) {
    if (!self || !sel) return nil;
    typedef id (*fn1_t)(id, SEL, void *);
    fn1_t fn = (fn1_t)dust_objc_lookup_imp(self, sel);
    return fn(self, dust_sel_registerName(sel), a1);
}

id dust_objc_send2(id self, const char *sel, void *a1, void *a2) {
    if (!self || !sel) return nil;
    typedef id (*fn2_t)(id, SEL, void *, void *);
    fn2_t fn = (fn2_t)dust_objc_lookup_imp(self, sel);
    return fn(self, dust_sel_registerName(sel), a1, a2);
}

id dust_objc_send3(id self, const char *sel, void *a1, void *a2, void *a3) {
    if (!self || !sel) return nil;
    typedef id (*fn3_t)(id, SEL, void *, void *, void *);
    fn3_t fn = (fn3_t)dust_objc_lookup_imp(self, sel);
    return fn(self, dust_sel_registerName(sel), a1, a2, a3);
}

/* Weak C fallbacks for host builds without abi_bridge.S */
__attribute__((weak)) void dust_objc_msgSend(void) {}
__attribute__((weak)) void dust_objc_msgSendSuper(void) {}
__attribute__((weak)) void dust_objc_msgSendSuper2(void) {}
__attribute__((weak)) void dust_objc_msgSend_stret(void) {}
__attribute__((weak)) void dust_objc_msgSendSuper_stret(void) {}
__attribute__((weak)) void dust_objc_msgSendSuper2_stret(void) {}

static void *g_objc_empty_cache[4] = { 0, 0, 0, 0 };

/* --------------------------------------------------------------------------
 * Associated objects
 * -------------------------------------------------------------------------- */
typedef struct assoc_entry {
    id          object;
    const void *key;
    id          value;
    uintptr_t   policy;
} assoc_entry_t;

#define MAX_ASSOC 1024
static assoc_entry_t g_assoc[MAX_ASSOC];
static size_t        g_assoc_count = 0;

void dust_objc_setAssociatedObject(id object, const void *key, id value, uintptr_t policy) {
    if (!object || !key) return;
    objc_lock();
    for (size_t i = 0; i < g_assoc_count; i++) {
        if (g_assoc[i].object == object && g_assoc[i].key == key) {
            if (!value) {
                g_assoc[i] = g_assoc[--g_assoc_count];
            } else {
                g_assoc[i].value = value;
                g_assoc[i].policy = policy;
            }
            objc_unlock();
            return;
        }
    }
    if (value && g_assoc_count < MAX_ASSOC) {
        g_assoc[g_assoc_count].object = object;
        g_assoc[g_assoc_count].key = key;
        g_assoc[g_assoc_count].value = value;
        g_assoc[g_assoc_count].policy = policy;
        g_assoc_count++;
    }
    objc_unlock();
}

id dust_objc_getAssociatedObject(id object, const void *key) {
    if (!object || !key) return nil;
    objc_lock();
    for (size_t i = 0; i < g_assoc_count; i++) {
        if (g_assoc[i].object == object && g_assoc[i].key == key) {
            id v = g_assoc[i].value;
            objc_unlock();
            return v;
        }
    }
    objc_unlock();
    return nil;
}

void dust_objc_removeAssociatedObjects(id object) {
    if (!object) return;
    objc_lock();
    for (size_t i = 0; i < g_assoc_count; ) {
        if (g_assoc[i].object == object) {
            g_assoc[i] = g_assoc[--g_assoc_count];
        } else {
            i++;
        }
    }
    objc_unlock();
}

/* --------------------------------------------------------------------------
 * Reference counting & Autorelease pool
 * -------------------------------------------------------------------------- */
id dust_objc_retain_raw(id obj) {
    if (!obj) return nil;
    if (obj->retain_count > 0) {
        __atomic_add_fetch(&obj->retain_count, 1, __ATOMIC_RELAXED);
    }
    return obj;
}

void dust_objc_release_raw(id obj) {
    if (!obj) return;
    /* Objects with retain_count <= 0 are static/immortal (e.g. CFConstantString or classes) */
    if (obj->retain_count <= 0) return;
    int32_t rc = __atomic_sub_fetch(&obj->retain_count, 1, __ATOMIC_ACQ_REL);
    if (rc == 0) {
        dust_objc_send0(obj, "dealloc");
    }
}

id dust_objc_retain(id obj) {
    if (!obj) return nil;
    if (obj->retain_count <= 0) return obj;
    if (obj->isa && dust_class_respondsToSelector(obj->isa, dust_sel_registerName("retain"))) {
        return dust_objc_send0(obj, "retain");
    }
    return dust_objc_retain_raw(obj);
}

void dust_objc_release(id obj) {
    if (!obj) return;
    if (obj->retain_count <= 0) return;
    if (obj->isa && dust_class_respondsToSelector(obj->isa, dust_sel_registerName("release"))) {
        dust_objc_send0(obj, "release");
        return;
    }
    dust_objc_release_raw(obj);
}

/*
 * Per-thread dynamic linked-page NSAutoreleasePool (zero silent overflow leaks,
 * zero cross-thread pop races). Each page holds 512 entries (~2 KB on 32-bit).
 */
#define AR_PAGE_CAP 512u

typedef struct ar_page {
    struct ar_page *prev;
    uint32_t        count;
    id              objs[AR_PAGE_CAP];
} ar_page_t;

typedef struct {
    ar_page_t *head;
    size_t     total_count;
} ar_thread_state_t;

static pthread_key_t  g_ar_tls_key;
static pthread_once_t g_ar_tls_once = PTHREAD_ONCE_INIT;

static void ar_tls_destroy(void *arg) {
    ar_thread_state_t *st = (ar_thread_state_t *)arg;
    if (!st) return;
    while (st->head) {
        ar_page_t *pg = st->head;
        st->head = pg->prev;
        for (uint32_t i = pg->count; i > 0; i--) {
            id obj = pg->objs[i - 1u];
            if (obj) dust_objc_release(obj);
        }
        free(pg);
        dust_mem_report_objc_ar_pages(-1);
    }
    free(st);
}

static void ar_tls_init_key(void) {
    pthread_key_create(&g_ar_tls_key, ar_tls_destroy);
}

static ar_thread_state_t *ar_get_thread_state(void) {
    pthread_once(&g_ar_tls_once, ar_tls_init_key);
    ar_thread_state_t *st = (ar_thread_state_t *)pthread_getspecific(g_ar_tls_key);
    if (!st) {
        st = (ar_thread_state_t *)calloc(1, sizeof(ar_thread_state_t));
        if (st) {
            pthread_setspecific(g_ar_tls_key, st);
        }
    }
    return st;
}

void *dust_objc_autoreleasePoolPush(void) {
    ar_thread_state_t *st = ar_get_thread_state();
    uintptr_t mark = st ? (uintptr_t)st->total_count : 0u;
    return (void *)(mark + 1u);
}

void dust_objc_autoreleasePoolPop(void *pool) {
    if (!pool) return;
    ar_thread_state_t *st = ar_get_thread_state();
    if (!st) return;
    size_t mark = (size_t)((uintptr_t)pool - 1u);
    if (mark > st->total_count) return;

    while (st->total_count > mark && st->head) {
        ar_page_t *pg = st->head;
        if (pg->count == 0) {
            st->head = pg->prev;
            free(pg);
            dust_mem_report_objc_ar_pages(-1);
            continue;
        }
        id obj = pg->objs[--pg->count];
        st->total_count--;
        if (pg->count == 0 && pg->prev != NULL) {
            st->head = pg->prev;
            free(pg);
            dust_mem_report_objc_ar_pages(-1);
        }
        if (obj) {
            dust_objc_release(obj);
        }
    }
    /* Free the last page when pool drains completely to mark == 0 */
    if (st->total_count == 0 && st->head && st->head->count == 0) {
        free(st->head);
        st->head = NULL;
        dust_mem_report_objc_ar_pages(-1);
    }
}

id dust_objc_autorelease(id obj) {
    if (!obj) return nil;
    ar_thread_state_t *st = ar_get_thread_state();
    if (!st) return obj;
    if (!st->head || st->head->count >= AR_PAGE_CAP) {
        ar_page_t *pg = (ar_page_t *)malloc(sizeof(ar_page_t));
        if (!pg) return obj;
        pg->prev = st->head;
        pg->count = 0;
        st->head = pg;
        dust_mem_report_objc_ar_pages(+1);
    }
    st->head->objs[st->head->count++] = obj;
    st->total_count++;
    return obj;
}

id dust_objc_retainAutorelease(id obj) {
    return dust_objc_autorelease(dust_objc_retain(obj));
}

id dust_objc_retainAutoreleasedReturnValue(id obj) {
    return dust_objc_retain(obj);
}

id dust_objc_autoreleaseReturnValue(id obj) {
    return dust_objc_autorelease(obj);
}

void dust_objc_storeStrong(id *location, id obj) {
    if (!location) return;
    id prev = *location;
    if (prev == obj) return;
    dust_objc_retain(obj);
    *location = obj;
    dust_objc_release(prev);
}

void dust_objc_exception_throw(id exception) {
    DUST_LOGE("objc_exception_throw: %p (class=%s)",
              (void *)exception, dust_object_getClassName(exception));
}

void dust_objc_sync_enter(id obj) {
    (void)obj;
    objc_lock();
}

void dust_objc_sync_exit(id obj) {
    (void)obj;
    objc_unlock();
}

static void dust_objc_enumerationMutation(id obj) {
    DUST_LOGE("objc_enumerationMutation on %p", (void *)obj);
}

static void *dust_objc_getProperty(id self, SEL _cmd, ptrdiff_t offset, BOOL atomic) {
    (void)_cmd; (void)atomic;
    if (!self) return NULL;
    return *(void **)((uint8_t *)self + offset);
}

static void dust_objc_setProperty(id self, SEL _cmd, ptrdiff_t offset, id newValue, BOOL atomic, BOOL shouldCopy) {
    (void)_cmd; (void)atomic; (void)shouldCopy;
    if (!self) return;
    id *slot = (id *)((uint8_t *)self + offset);
    dust_objc_storeStrong(slot, newValue);
}

static void dust_objc_setProperty_nonatomic(id self, SEL _cmd, id newValue, ptrdiff_t offset) {
    dust_objc_setProperty(self, _cmd, offset, newValue, NO, NO);
}

static void dust_objc_setProperty_nonatomic_copy(id self, SEL _cmd, id newValue, ptrdiff_t offset) {
    dust_objc_setProperty(self, _cmd, offset, newValue, NO, YES);
}

static int dust_objc_getClassList(Class *buffer, int bufferCount) {
    objc_lock();
    int total = (int)g_class_count;
    if (buffer && bufferCount > 0) {
        int n = total < bufferCount ? total : bufferCount;
        for (int i = 0; i < n; i++) buffer[i] = g_classes[i];
    }
    objc_unlock();
    return total;
}

static Class *dust_objc_copyClassList(unsigned int *outCount) {
    objc_lock();
    unsigned int n = (unsigned int)g_class_count;
    Class *list = (Class *)calloc(n + 1, sizeof(Class));
    if (list) {
        for (unsigned int i = 0; i < n; i++) list[i] = g_classes[i];
    }
    if (outCount) *outCount = n;
    objc_unlock();
    return list;
}

/* --------------------------------------------------------------------------
 * ObjC Protocol Registry (used by Xamarin.iOS registrar)
 * -------------------------------------------------------------------------- */
#define DUST_MAX_PROTOCOLS 256
typedef struct {
    char *name;
    int   registered;
} dust_protocol_t;

static dust_protocol_t g_protocols[DUST_MAX_PROTOCOLS];
static size_t          g_protocol_count = 0;

static Protocol dust_objc_getProtocol(const char *name) {
    if (!name || !name[0]) return NULL;
    objc_lock();
    for (size_t i = 0; i < g_protocol_count; i++) {
        if (g_protocols[i].registered && g_protocols[i].name &&
            strcmp(g_protocols[i].name, name) == 0) {
            objc_unlock();
            return (Protocol)&g_protocols[i];
        }
    }
    objc_unlock();
    return NULL;
}

static Protocol dust_objc_allocateProtocol(const char *name) {
    if (!name || !name[0]) return NULL;
    objc_lock();
    for (size_t i = 0; i < g_protocol_count; i++) {
        if (g_protocols[i].name && strcmp(g_protocols[i].name, name) == 0) {
            objc_unlock();
            return NULL; /* Apple docs: returns NULL if protocol already exists */
        }
    }
    if (g_protocol_count >= DUST_MAX_PROTOCOLS) {
        objc_unlock();
        return NULL;
    }
    dust_protocol_t *p = &g_protocols[g_protocol_count++];
    p->name = strdup(name);
    p->registered = 0;
    objc_unlock();
    return (Protocol)p;
}

static void dust_objc_registerProtocol(Protocol proto) {
    if (!proto) return;
    objc_lock();
    ((dust_protocol_t *)proto)->registered = 1;
    objc_unlock();
}

static void dust_protocol_addMethodDescription(Protocol proto, SEL name, const char *types,
                                               BOOL isRequiredMethod, BOOL isInstanceMethod) {
    (void)proto; (void)name; (void)types; (void)isRequiredMethod; (void)isInstanceMethod;
}

static void dust_protocol_addProperty(Protocol proto, const char *name, const void *attributes,
                                      unsigned int attributeCount, BOOL isRequiredProperty,
                                      BOOL isInstanceProperty) {
    (void)proto; (void)name; (void)attributes; (void)attributeCount;
    (void)isRequiredProperty; (void)isInstanceProperty;
}

static void dust_protocol_addProtocol(Protocol proto, Protocol addition) {
    (void)proto; (void)addition;
}

static BOOL dust_class_addProperty(Class cls, const char *name, const void *attributes,
                                   unsigned int attributeCount) {
    (void)cls; (void)name; (void)attributes; (void)attributeCount;
    return YES;
}

static BOOL dust_sel_isMapped(SEL sel) {
    return (sel != NULL && sel[0] != '\0') ? YES : NO;
}

static BOOL dust_class_conformsToProtocol(Class cls, Protocol protocol) {
    (void)cls; (void)protocol;
    return NO;
}

static BOOL dust_class_addProtocol(Class cls, Protocol protocol) {
    (void)cls; (void)protocol;
    return YES;
}

static Method *dust_class_copyMethodList(Class cls, unsigned int *outCount) {
    if (!cls) {
        if (outCount) *outCount = 0;
        return NULL;
    }
    objc_lock();
    unsigned int n = (unsigned int)cls->method_count;
    Method *list = (Method *)calloc(n + 1, sizeof(Method));
    if (list) {
        for (unsigned int i = 0; i < n; i++) list[i] = &cls->methods[i];
    }
    if (outCount) *outCount = n;
    objc_unlock();
    return list;
}

/* --------------------------------------------------------------------------
 * Initialization
 * -------------------------------------------------------------------------- */
static int g_objc_initialized = 0;

int dust_objc_init(void) {
    if (g_objc_initialized) return 0;

#ifdef __vita__
    if (!g_objc_mtx_init) {
        sceKernelCreateLwMutex(&g_objc_mtx, "dust_objc", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
        g_objc_mtx_init = 1;
    }
#else
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_objc_mtx, &attr);
    pthread_mutexattr_destroy(&attr);
#endif

    objc_lock();
    /* Wire up class hierarchy */
    register_builtin_locked(&g_cls_NSObject, NULL);
    register_builtin_locked(&g_cls_NSString, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSMutableString, &g_cls_NSString);
    register_builtin_locked(&g_cls_NSArray, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSMutableArray, &g_cls_NSArray);
    register_builtin_locked(&g_cls_NSDictionary, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSMutableDictionary, &g_cls_NSDictionary);
    register_builtin_locked(&g_cls_NSData, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSMutableData, &g_cls_NSData);
    register_builtin_locked(&g_cls_NSNumber, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSValue, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSNull, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSSet, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSMutableSet, &g_cls_NSSet);
    register_builtin_locked(&g_cls_NSBundle, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSFileManager, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSLocale, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSTimeZone, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSNotificationCenter, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSNotification, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSUserDefaults, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSThread, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSRunLoop, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSAutoreleasePool, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSException, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSError, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSMethodSignature, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSInvocation, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSDate, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSTimer, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSURL, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSProcessInfo, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSOperationQueue, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSKeyedArchiver, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSKeyedUnarchiver, &g_cls_NSObject);
    register_builtin_locked(&g_cls_NSCharacterSet, &g_cls_NSObject);

    /* UIKit */
    register_builtin_locked(&g_cls_UIResponder, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UIApplication, &g_cls_UIResponder);
    register_builtin_locked(&g_cls_UIView, &g_cls_UIResponder);
    register_builtin_locked(&g_cls_UIWindow, &g_cls_UIView);
    register_builtin_locked(&g_cls_UIViewController, &g_cls_UIResponder);
    register_builtin_locked(&g_cls_UINavigationController, &g_cls_UIViewController);
    register_builtin_locked(&g_cls_UIScrollView, &g_cls_UIView);
    register_builtin_locked(&g_cls_UIAlertView, &g_cls_UIView);
    register_builtin_locked(&g_cls_UIAlertController, &g_cls_UIViewController);
    register_builtin_locked(&g_cls_UIDevice, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UIScreen, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UIColor, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UIImage, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UIFont, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UITouch, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UIEvent, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UIGestureRecognizer, &g_cls_NSObject);
    register_builtin_locked(&g_cls_UITapGestureRecognizer, &g_cls_UIGestureRecognizer);
    register_builtin_locked(&g_cls_UIPanGestureRecognizer, &g_cls_UIGestureRecognizer);
    register_builtin_locked(&g_cls_UIPinchGestureRecognizer, &g_cls_UIGestureRecognizer);
    register_builtin_locked(&g_cls_UILabel, &g_cls_UIView);
    register_builtin_locked(&g_cls_UIButton, &g_cls_UIView);
    register_builtin_locked(&g_cls_UITextField, &g_cls_UIView);
    register_builtin_locked(&g_cls_CALayer, &g_cls_NSObject);
    register_builtin_locked(&g_cls_CAEAGLLayer, &g_cls_CALayer);
    register_builtin_locked(&g_cls_CADisplayLink, &g_cls_NSObject);
    register_builtin_locked(&g_cls_EAGLContext, &g_cls_NSObject);

    /* GameKit / CloudKit / CoreMotion / Social */
    register_builtin_locked(&g_cls_GKLocalPlayer, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GKAchievement, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GKScore, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GKLeaderboard, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GKGameCenterViewController, &g_cls_UIViewController);
    register_builtin_locked(&g_cls_CKContainer, &g_cls_NSObject);
    register_builtin_locked(&g_cls_CKDatabase, &g_cls_NSObject);
    register_builtin_locked(&g_cls_CKRecord, &g_cls_NSObject);
    register_builtin_locked(&g_cls_CKRecordID, &g_cls_NSObject);
    register_builtin_locked(&g_cls_CKQuery, &g_cls_NSObject);
    register_builtin_locked(&g_cls_CMMotionManager, &g_cls_NSObject);
    register_builtin_locked(&g_cls_SLComposeViewController, &g_cls_UIViewController);
    register_builtin_locked(&g_cls_TWTweetComposeViewController, &g_cls_UIViewController);

    /* GameController / AVFoundation */
    register_builtin_locked(&g_cls_GCController, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GCExtendedGamepad, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GCGamepad, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GCControllerButtonInput, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GCControllerDirectionPad, &g_cls_NSObject);
    register_builtin_locked(&g_cls_GCControllerAxisInput, &g_cls_NSObject);
    register_builtin_locked(&g_cls_AVPlayer, &g_cls_NSObject);
    register_builtin_locked(&g_cls_AVPlayerItem, &g_cls_NSObject);
    register_builtin_locked(&g_cls_AVPlayerLayer, &g_cls_CALayer);
    register_builtin_locked(&g_cls_AVURLAsset, &g_cls_NSObject);
    register_builtin_locked(&g_cls_AVAsset, &g_cls_NSObject);
    register_builtin_locked(&g_cls_AVAudioSession, &g_cls_NSObject);
    register_builtin_locked(&g_cls_MPMoviePlayerController, &g_cls_NSObject);
    objc_unlock();

    dust_foundation_register_classes();
    dust_uikit_register_classes();

    g_objc_initialized = 1;
    DUST_LOGI("ObjC runtime initialized (%lu built-in classes)", (unsigned long)g_class_count);
    return 0;
}

/* --------------------------------------------------------------------------
 * Symbol table export
 * -------------------------------------------------------------------------- */
#define EXPORT_OBJC_CLASS(name) \
    { "_OBJC_CLASS_$_" #name,     (void *)&g_cls_##name }, \
    { "_OBJC_METACLASS_$_" #name, (void *)&g_meta_##name }

static const dust_sym_t g_objc_syms[] = {
    /* Message dispatch & cache */
    { "__objc_empty_cache",         (void *)&g_objc_empty_cache },
    { "_objc_msgSend",              (void *)dust_objc_msgSend },
    { "_objc_msgSend_stret",        (void *)dust_objc_msgSend_stret },
    { "_objc_msgSend_fpret",        (void *)dust_objc_msgSend },
    { "_objc_msgSendSuper",         (void *)dust_objc_msgSendSuper },
    { "_objc_msgSendSuper_stret",   (void *)dust_objc_msgSendSuper_stret },
    { "_objc_msgSendSuper2",        (void *)dust_objc_msgSendSuper2 },
    { "_objc_msgSendSuper2_stret",  (void *)dust_objc_msgSendSuper2_stret },

    /* Class & Object API */
    { "_objc_getClass",                 (void *)dust_objc_getClass },
    { "_objc_lookUpClass",              (void *)dust_objc_lookUpClass },
    { "_objc_getMetaClass",             (void *)dust_objc_getMetaClass },
    { "_objc_getRequiredClass",         (void *)dust_objc_getClass },
    { "_objc_getClassList",             (void *)dust_objc_getClassList },
    { "_objc_copyClassList",            (void *)dust_objc_copyClassList },
    { "_objc_allocateClassPair",        (void *)dust_objc_allocateClassPair },
    { "_objc_registerClassPair",        (void *)dust_objc_registerClassPair },
    { "_class_addMethod",               (void *)dust_class_addMethod },
    { "_class_replaceMethod",           (void *)dust_class_replaceMethod },
    { "_class_addIvar",                 (void *)dust_class_addIvar },
    { "_class_getInstanceMethod",       (void *)dust_class_getInstanceMethod },
    { "_class_getClassMethod",          (void *)dust_class_getClassMethod },
    { "_class_getMethodImplementation", (void *)dust_class_getMethodImplementation },
    { "_class_getMethodImplementation_stret", (void *)dust_class_getMethodImplementation },
    { "_class_respondsToSelector",      (void *)dust_class_respondsToSelector },
    { "_class_getSuperclass",           (void *)dust_class_getSuperclass },
    { "_class_getName",                 (void *)dust_class_getName },
    { "_class_getInstanceSize",         (void *)dust_class_getInstanceSize },
    { "_class_isMetaClass",             (void *)dust_class_isMetaClass },
    { "_class_getInstanceVariable",     (void *)dust_class_getInstanceVariable },
    { "_class_createInstance",          (void *)dust_class_createInstance },
    { "_class_conformsToProtocol",      (void *)dust_class_conformsToProtocol },
    { "_class_addProtocol",             (void *)dust_class_addProtocol },
    { "_class_addProperty",             (void *)dust_class_addProperty },
    { "_class_copyMethodList",          (void *)dust_class_copyMethodList },

    { "_object_getClass",               (void *)dust_object_getClass },
    { "_object_setClass",               (void *)dust_object_setClass },
    { "_object_getClassName",           (void *)dust_object_getClassName },
    { "_object_getIvar",                (void *)dust_object_getIvar },
    { "_object_setIvar",                (void *)dust_object_setIvar },
    { "_object_getInstanceVariable",    (void *)dust_object_getInstanceVariable },
    { "_object_setInstanceVariable",    (void *)dust_object_setInstanceVariable },

    { "_ivar_getOffset",                (void *)dust_ivar_getOffset },
    { "_ivar_getName",                  (void *)dust_ivar_getName },
    { "_ivar_getTypeEncoding",          (void *)dust_ivar_getTypeEncoding },

    { "_method_getName",                (void *)dust_method_getName },
    { "_method_getImplementation",      (void *)dust_method_getImplementation },
    { "_method_setImplementation",      (void *)dust_method_setImplementation },
    { "_method_getTypeEncoding",        (void *)dust_method_getTypeEncoding },

    { "_sel_registerName",              (void *)dust_sel_registerName },
    { "_sel_getName",                   (void *)dust_sel_getName },
    { "_sel_isEqual",                   (void *)dust_sel_isEqual },
    { "_sel_isMapped",                  (void *)dust_sel_isMapped },
    { "_objc_getProtocol",              (void *)dust_objc_getProtocol },
    { "_objc_allocateProtocol",         (void *)dust_objc_allocateProtocol },
    { "_objc_registerProtocol",         (void *)dust_objc_registerProtocol },
    { "_protocol_addMethodDescription", (void *)dust_protocol_addMethodDescription },
    { "_protocol_addProperty",          (void *)dust_protocol_addProperty },
    { "_protocol_addProtocol",          (void *)dust_protocol_addProtocol },

    /* Associated objects */
    { "_objc_setAssociatedObject",      (void *)dust_objc_setAssociatedObject },
    { "_objc_getAssociatedObject",      (void *)dust_objc_getAssociatedObject },
    { "_objc_removeAssociatedObjects",  (void *)dust_objc_removeAssociatedObjects },

    /* ARC / Refcounting / Autorelease */
    { "_objc_retain",                       (void *)dust_objc_retain },
    { "_objc_release",                      (void *)dust_objc_release },
    { "_objc_autorelease",                  (void *)dust_objc_autorelease },
    { "_objc_retainAutorelease",            (void *)dust_objc_retainAutorelease },
    { "_objc_retainAutoreleasedReturnValue",(void *)dust_objc_retainAutoreleasedReturnValue },
    { "_objc_autoreleaseReturnValue",       (void *)dust_objc_autoreleaseReturnValue },
    { "_objc_storeStrong",                  (void *)dust_objc_storeStrong },
    { "_objc_autoreleasePoolPush",          (void *)dust_objc_autoreleasePoolPush },
    { "_objc_autoreleasePoolPop",           (void *)dust_objc_autoreleasePoolPop },
    { "_objc_exception_throw",              (void *)dust_objc_exception_throw },
    { "_objc_sync_enter",                   (void *)dust_objc_sync_enter },
    { "_objc_sync_exit",                    (void *)dust_objc_sync_exit },
    { "_objc_enumerationMutation",          (void *)dust_objc_enumerationMutation },
    { "_objc_getProperty",                  (void *)dust_objc_getProperty },
    { "_objc_setProperty",                  (void *)dust_objc_setProperty },
    { "_objc_setProperty_nonatomic",        (void *)dust_objc_setProperty_nonatomic },
    { "_objc_setProperty_nonatomic_copy",   (void *)dust_objc_setProperty_nonatomic_copy },

    /* Built-in classes & metaclasses */
    EXPORT_OBJC_CLASS(NSObject),
    EXPORT_OBJC_CLASS(NSString),
    EXPORT_OBJC_CLASS(NSMutableString),
    EXPORT_OBJC_CLASS(NSArray),
    EXPORT_OBJC_CLASS(NSMutableArray),
    EXPORT_OBJC_CLASS(NSDictionary),
    EXPORT_OBJC_CLASS(NSMutableDictionary),
    EXPORT_OBJC_CLASS(NSData),
    EXPORT_OBJC_CLASS(NSMutableData),
    EXPORT_OBJC_CLASS(NSNumber),
    EXPORT_OBJC_CLASS(NSValue),
    EXPORT_OBJC_CLASS(NSNull),
    EXPORT_OBJC_CLASS(NSSet),
    EXPORT_OBJC_CLASS(NSMutableSet),
    EXPORT_OBJC_CLASS(NSBundle),
    EXPORT_OBJC_CLASS(NSFileManager),
    EXPORT_OBJC_CLASS(NSLocale),
    EXPORT_OBJC_CLASS(NSTimeZone),
    EXPORT_OBJC_CLASS(NSNotificationCenter),
    EXPORT_OBJC_CLASS(NSNotification),
    EXPORT_OBJC_CLASS(NSUserDefaults),
    EXPORT_OBJC_CLASS(NSThread),
    EXPORT_OBJC_CLASS(NSRunLoop),
    EXPORT_OBJC_CLASS(NSAutoreleasePool),
    EXPORT_OBJC_CLASS(NSException),
    EXPORT_OBJC_CLASS(NSError),
    EXPORT_OBJC_CLASS(NSMethodSignature),
    EXPORT_OBJC_CLASS(NSInvocation),
    EXPORT_OBJC_CLASS(NSDate),
    EXPORT_OBJC_CLASS(NSTimer),
    EXPORT_OBJC_CLASS(NSURL),
    EXPORT_OBJC_CLASS(NSProcessInfo),
    EXPORT_OBJC_CLASS(NSOperationQueue),
    EXPORT_OBJC_CLASS(NSKeyedArchiver),
    EXPORT_OBJC_CLASS(NSKeyedUnarchiver),
    EXPORT_OBJC_CLASS(NSCharacterSet),

    EXPORT_OBJC_CLASS(UIResponder),
    EXPORT_OBJC_CLASS(UIApplication),
    EXPORT_OBJC_CLASS(UIWindow),
    EXPORT_OBJC_CLASS(UIView),
    EXPORT_OBJC_CLASS(UIViewController),
    EXPORT_OBJC_CLASS(UINavigationController),
    EXPORT_OBJC_CLASS(UIScrollView),
    EXPORT_OBJC_CLASS(UIAlertView),
    EXPORT_OBJC_CLASS(UIAlertController),
    EXPORT_OBJC_CLASS(UIDevice),
    EXPORT_OBJC_CLASS(UIScreen),
    EXPORT_OBJC_CLASS(UIColor),
    EXPORT_OBJC_CLASS(UIImage),
    EXPORT_OBJC_CLASS(UIFont),
    EXPORT_OBJC_CLASS(UITouch),
    EXPORT_OBJC_CLASS(UIEvent),
    EXPORT_OBJC_CLASS(UIGestureRecognizer),
    EXPORT_OBJC_CLASS(UITapGestureRecognizer),
    EXPORT_OBJC_CLASS(UIPanGestureRecognizer),
    EXPORT_OBJC_CLASS(UIPinchGestureRecognizer),
    EXPORT_OBJC_CLASS(UILabel),
    EXPORT_OBJC_CLASS(UIButton),
    EXPORT_OBJC_CLASS(UITextField),
    EXPORT_OBJC_CLASS(CALayer),
    EXPORT_OBJC_CLASS(CAEAGLLayer),
    EXPORT_OBJC_CLASS(CADisplayLink),
    EXPORT_OBJC_CLASS(EAGLContext),

    EXPORT_OBJC_CLASS(GKLocalPlayer),
    EXPORT_OBJC_CLASS(GKAchievement),
    EXPORT_OBJC_CLASS(GKScore),
    EXPORT_OBJC_CLASS(GKLeaderboard),
    EXPORT_OBJC_CLASS(GKGameCenterViewController),
    EXPORT_OBJC_CLASS(CKContainer),
    EXPORT_OBJC_CLASS(CKDatabase),
    EXPORT_OBJC_CLASS(CKRecord),
    EXPORT_OBJC_CLASS(CKRecordID),
    EXPORT_OBJC_CLASS(CKQuery),
    EXPORT_OBJC_CLASS(CMMotionManager),
    EXPORT_OBJC_CLASS(SLComposeViewController),
    EXPORT_OBJC_CLASS(TWTweetComposeViewController),

    EXPORT_OBJC_CLASS(GCController),
    EXPORT_OBJC_CLASS(GCExtendedGamepad),
    EXPORT_OBJC_CLASS(GCGamepad),
    EXPORT_OBJC_CLASS(GCControllerButtonInput),
    EXPORT_OBJC_CLASS(GCControllerDirectionPad),
    EXPORT_OBJC_CLASS(GCControllerAxisInput),
    EXPORT_OBJC_CLASS(AVPlayer),
    EXPORT_OBJC_CLASS(AVPlayerItem),
    EXPORT_OBJC_CLASS(AVPlayerLayer),
    EXPORT_OBJC_CLASS(AVURLAsset),
    EXPORT_OBJC_CLASS(AVAsset),
    EXPORT_OBJC_CLASS(AVAudioSession),
    EXPORT_OBJC_CLASS(MPMoviePlayerController),
};

/* --------------------------------------------------------------------------
 * Realize statically compiled ARMv7 ObjC2 sections from loaded Mach-O image:
 *   - __DATA,__objc_selrefs   (intern selector C strings)
 *   - __DATA,__objc_classlist (register all 40 Xamarin/MonoGame classes + IMPs)
 *   - __DATA,__objc_classrefs / __objc_superrefs (remap raw class_t -> realized)
 * -------------------------------------------------------------------------- */
typedef struct {
    uint32_t sel_ptr;
    uint32_t types_ptr;
    uint32_t imp_ptr;
} objc2_method_32_t;

typedef struct {
    uint32_t entsize;
    uint32_t count;
} objc2_method_list_32_t;

typedef struct {
    uint32_t flags;
    uint32_t instanceStart;
    uint32_t instanceSize;
    uint32_t ivarLayout;
    uint32_t name_ptr;
    uint32_t baseMethods_ptr;
    uint32_t baseProtocols_ptr;
    uint32_t ivars_ptr;
    uint32_t weakIvarLayout;
    uint32_t baseProperties_ptr;
} objc2_class_ro_32_t;

typedef struct {
    uint32_t isa_ptr;
    uint32_t superclass_ptr;
    uint32_t cache_ptr;
    uint32_t vtable_ptr;
    uint32_t data_ptr;
} objc2_class_32_t;

static void register_extra_ios_framework_stubs(void) {
    static const char *const k_stubs[] = {
        "AVAudioPlayer", "CMLogItem", "CMAccelerometerData", "CMDeviceMotion",
        "NSUserActivity", "NSAttributedString", "NSCoder", "NSEnumerator",
        "NSUbiquitousKeyValueStore", "NSProgress", "NSItemProvider",
        "NSTextAttachment", "NSTextContainer",
        "MPMediaEntity", "MPMediaItem", "MPMediaItemArtwork",
        "MPMediaItemCollection", "MPMediaPredicate", "MPMediaPropertyPredicate",
        "MPMediaQuery",
        "UIControl", "UIBarItem", "UIBarButtonItem", "UIBezierPath",
        "UIToolbar", "UITraitCollection", "UILocalNotification",
        "UIUserNotificationSettings", "UIApplicationShortcutItem",
        "UITextPosition", "UITextRange", "UITextSelectionRect",
        "UILongPressGestureRecognizer", "UIRotationGestureRecognizer",
        "UISwipeGestureRecognizer", "UIScreenEdgePanGestureRecognizer",
        "EAGLSharegroup", "GCControllerElement",
        "GKBasePlayer", "GKPlayer", "GKMatch", "GKMatchRequest",
        "GKSession", "GKPeerPickerController", "GKAchievementDescription",
        "GKAchievementViewController", "GKLeaderboardViewController",
        "GKMatchmakerViewController", "CKShareMetadata",
        "UIDragInteraction", "UIDragItem", "UIDropInteraction", "UIDropProposal",
        "UIFocusAnimationCoordinator", "UIFocusUpdateContext", "UIPasteConfiguration",
        "INIntent", "INIntentResponse", "UITargetedDragPreview", "UITextDropProposal",
        "__NSStackBlock", "__NSGlobalBlock", "__NSMallocBlock"
    };
    for (size_t i = 0; i < sizeof(k_stubs) / sizeof(k_stubs[0]); i++) {
        if (!dust_objc_lookUpClass(k_stubs[i])) {
            dust_objc_register_class(k_stubs[i], "NSObject", 0);
        }
    }
}

typedef struct {
    uint32_t offset_ptr;
    uint32_t name_ptr;
    uint32_t type_ptr;
    uint32_t alignment;
    uint32_t size;
} objc2_ivar_32_t;

typedef struct {
    uint32_t entsize;
    uint32_t count;
} objc2_ivar_list_32_t;

int dust_objc_realize_macho(const void *macho_img_void) {
    const dust_macho_t *img = (const dust_macho_t *)macho_img_void;
    if (!img) return -1;

    register_extra_ios_framework_stubs();

    /* 1. Intern __DATA,__objc_selrefs */
    void *sel_addr = NULL;
    uint32_t sel_sz = 0;
    uint32_t sel_count = 0;
    if (dust_macho_get_section(img, "__DATA", "__objc_selrefs", &sel_addr, &sel_sz) == 0 && sel_addr) {
        uint32_t *slots = (uint32_t *)sel_addr;
        uint32_t n = sel_sz / 4u;
        for (uint32_t i = 0; i < n; i++) {
            const char *s = (const char *)(uintptr_t)slots[i];
            if (s && s[0]) {
                SEL interned = dust_sel_registerName(s);
                slots[i] = (uint32_t)(uintptr_t)interned;
                sel_count++;
            }
        }
    }

    /* 2. Realize __DATA,__objc_classlist (up to 128 static ObjC classes) in two passes
     *    so superclasses appearing later in classlist (e.g. iPhoneOSGameView -> iOSGameView)
     *    are wired properly and non-fragile ivars in __DATA,__objc_ivar are slid past
     *    struct dust_objc_object ({isa, retain_count, priv} = 12 bytes) + superclass ivars. */
    void *cl_addr = NULL;
    uint32_t cl_sz = 0;
    uint32_t raw_ptrs[128];
    Class    realized[128];
    const objc2_class_32_t    *raw_cls[128];
    const objc2_class_ro_32_t *raw_ro[128];
    uint32_t cls_count = 0;
    uint32_t meth_total = 0;
    uint32_t ivar_slid = 0;

    if (dust_macho_get_section(img, "__DATA", "__objc_classlist", &cl_addr, &cl_sz) == 0 && cl_addr) {
        uint32_t *slots = (uint32_t *)cl_addr;
        uint32_t n = cl_sz / 4u;
        if (n > 128u) n = 128u;

        /* Pass A: allocate/register all classes with placeholder superclass first */
        for (uint32_t i = 0; i < n; i++) {
            objc2_class_32_t *rc = (objc2_class_32_t *)(uintptr_t)slots[i];
            if (!rc) continue;
            objc2_class_ro_32_t *ro = (objc2_class_ro_32_t *)(uintptr_t)(rc->data_ptr & ~3u);
            if (!ro) continue;
            const char *cname = (const char *)(uintptr_t)ro->name_ptr;
            if (!cname || !cname[0]) continue;

            Class cls = dust_objc_lookUpClass(cname);
            if (!cls) {
                cls = dust_objc_allocateClassPair(dust_objc_lookUpClass("NSObject"), cname, 0);
                if (cls) dust_objc_registerClassPair(cls);
            }
            if (!cls) continue;

            raw_ptrs[cls_count] = slots[i];
            realized[cls_count] = cls;
            raw_cls[cls_count]  = rc;
            raw_ro[cls_count]   = ro;
            cls_count++;
        }

        /* Pass B: wire exact superclasses (resolving forward refs inside classlist) */
        for (uint32_t i = 0; i < cls_count; i++) {
            const objc2_class_32_t *rc = raw_cls[i];
            Class cls = realized[i];
            Class super_cls = (Class)(uintptr_t)rc->superclass_ptr;
            for (uint32_t k = 0; k < cls_count; k++) {
                if (rc->superclass_ptr == raw_ptrs[k]) {
                    super_cls = realized[k];
                    break;
                }
            }
            if (!super_cls) super_cls = dust_objc_lookUpClass("NSObject");
            if (cls != super_cls) {
                cls->superclass = super_cls;
                if (cls->isa && super_cls->isa) {
                    cls->isa->superclass = super_cls->isa;
                }
            }
        }

        /* Pass C: slide non-fragile ivars in topological order (superclasses before subclasses) */
        uint8_t sized[128];
        memset(sized, 0, sizeof(sized));
        for (uint32_t round = 0; round < cls_count; round++) {
            int progressed = 0;
            for (uint32_t i = 0; i < cls_count; i++) {
                if (sized[i]) continue;
                Class cls = realized[i];
                /* Wait if superclass is also in realized[] and not sized yet */
                int super_pending = 0;
                for (uint32_t k = 0; k < cls_count; k++) {
                    if (k != i && realized[k] == cls->superclass && !sized[k]) {
                        super_pending = 1;
                        break;
                    }
                }
                if (super_pending) continue;

                const objc2_class_ro_32_t *ro = raw_ro[i];
                size_t super_sz = (cls->superclass && cls->superclass->instance_size >= sizeof(struct dust_objc_object))
                                      ? cls->superclass->instance_size
                                      : sizeof(struct dust_objc_object);
                uint32_t ro_start = ro->instanceStart ? ro->instanceStart : 4u;
                uint32_t ro_size  = (ro->instanceSize > ro_start) ? ro->instanceSize : ro_start;
                uint32_t own_bytes = ro_size - ro_start;
                uint32_t slide = (super_sz > ro_start) ? (uint32_t)(super_sz - ro_start) : 0u;

                /* Slide each ivar offset in __DATA,__objc_ivar and register with runtime */
                if (ro->ivars_ptr) {
                    const objc2_ivar_list_32_t *il = (const objc2_ivar_list_32_t *)(uintptr_t)ro->ivars_ptr;
                    const objc2_ivar_32_t *iarr = (const objc2_ivar_32_t *)(il + 1);
                    for (uint32_t v = 0; v < il->count; v++) {
                        uint32_t *off_slot = (uint32_t *)(uintptr_t)iarr[v].offset_ptr;
                        if (off_slot && slide > 0) {
                            *off_slot += slide;
                            ivar_slid++;
                        }
                        const char *iname = (const char *)(uintptr_t)iarr[v].name_ptr;
                        const char *itype = (const char *)(uintptr_t)iarr[v].type_ptr;
                        if (iname && off_slot) {
                            /* Record ivar with exact slid offset */
                            if (cls->ivar_count < cls->ivar_cap ||
                                (cls->ivars = (struct dust_objc_ivar *)realloc(
                                     cls->ivars, (cls->ivar_cap ? cls->ivar_cap * 2 : 4) * sizeof(struct dust_objc_ivar))) != NULL) {
                                if (cls->ivar_count >= cls->ivar_cap) {
                                    cls->ivar_cap = cls->ivar_cap ? cls->ivar_cap * 2 : 4;
                                }
                                struct dust_objc_ivar *iv = &cls->ivars[cls->ivar_count++];
                                iv->name = iname;
                                iv->type = itype ? itype : "^v";
                                iv->offset = (ptrdiff_t)(*off_slot);
                                iv->size = iarr[v].size ? iarr[v].size : 4u;
                            }
                        }
                    }
                }

                size_t new_sz = (super_sz + own_bytes + 3u) & ~(size_t)3u;
                if (new_sz > cls->instance_size) cls->instance_size = new_sz;
                sized[i] = 1;
                progressed = 1;
            }
            if (!progressed) break;
        }

        /* Pass D: attach instance and class methods */
        for (uint32_t i = 0; i < cls_count; i++) {
            Class cls = realized[i];
            const objc2_class_32_t *rc = raw_cls[i];
            const objc2_class_ro_32_t *ro = raw_ro[i];

            if (ro->baseMethods_ptr) {
                const objc2_method_list_32_t *ml = (const objc2_method_list_32_t *)(uintptr_t)ro->baseMethods_ptr;
                const objc2_method_32_t *marr = (const objc2_method_32_t *)(ml + 1);
                for (uint32_t m = 0; m < ml->count; m++) {
                    const char *mname = (const char *)(uintptr_t)marr[m].sel_ptr;
                    const char *mtypes = (const char *)(uintptr_t)marr[m].types_ptr;
                    void *mimp = (void *)(uintptr_t)marr[m].imp_ptr;
                    if (mname && mimp) {
                        dust_objc_add_method(cls, mname, mimp, mtypes ? mtypes : "v@:");
                        meth_total++;
                    }
                }
            }

            if (rc->isa_ptr) {
                const objc2_class_32_t *meta = (const objc2_class_32_t *)(uintptr_t)rc->isa_ptr;
                const objc2_class_ro_32_t *mro = (const objc2_class_ro_32_t *)(uintptr_t)(meta->data_ptr & ~3u);
                if (mro && mro->baseMethods_ptr) {
                    const objc2_method_list_32_t *ml = (const objc2_method_list_32_t *)(uintptr_t)mro->baseMethods_ptr;
                    const objc2_method_32_t *marr = (const objc2_method_32_t *)(ml + 1);
                    for (uint32_t m = 0; m < ml->count; m++) {
                        const char *mname = (const char *)(uintptr_t)marr[m].sel_ptr;
                        const char *mtypes = (const char *)(uintptr_t)marr[m].types_ptr;
                        void *mimp = (void *)(uintptr_t)marr[m].imp_ptr;
                        if (mname && mimp) {
                            dust_objc_add_class_method(cls, mname, mimp, mtypes ? mtypes : "v@:");
                            meth_total++;
                        }
                    }
                }
            }
        }
    }

    /* 3. Remap __DATA,__objc_classrefs and __DATA,__objc_superrefs to realized classes */
    const char *ref_sects[2] = { "__objc_classrefs", "__objc_superrefs" };
    uint32_t remapped = 0;
    for (int s = 0; s < 2; s++) {
        void *raddr = NULL;
        uint32_t rsz = 0;
        if (dust_macho_get_section(img, "__DATA", ref_sects[s], &raddr, &rsz) == 0 && raddr) {
            uint32_t *slots = (uint32_t *)raddr;
            uint32_t n = rsz / 4u;
            for (uint32_t i = 0; i < n; i++) {
                for (uint32_t c = 0; c < cls_count; c++) {
                    if (slots[i] == raw_ptrs[c]) {
                        slots[i] = (uint32_t)(uintptr_t)realized[c];
                        remapped++;
                        break;
                    }
                }
            }
        }
    }

    DUST_LOGI("Realized Mach-O ObjC2: %u classes, %u methods, %u ivars slid, %u selrefs, %u classrefs remapped",
              (unsigned)cls_count, (unsigned)meth_total, (unsigned)ivar_slid,
              (unsigned)sel_count, (unsigned)remapped);
    return (int)cls_count;
}

const dust_sym_t *dust_get_objc_symbols(size_t *count) {
    if (count) *count = sizeof(g_objc_syms) / sizeof(g_objc_syms[0]);
    return g_objc_syms;
}
