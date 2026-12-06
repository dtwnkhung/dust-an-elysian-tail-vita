#ifndef DUST_OBJC_RUNTIME_H
#define DUST_OBJC_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dust_objc_class  *Class;
typedef struct dust_objc_object *id;
typedef const char              *SEL;
typedef void *(*IMP)(id, SEL, ...);
typedef struct dust_objc_method *Method;
typedef struct dust_objc_ivar   *Ivar;
typedef struct dust_objc_proto  *Protocol;
typedef signed char              BOOL;

#ifndef YES
#define YES ((BOOL)1)
#endif
#ifndef NO
#define NO  ((BOOL)0)
#endif
#ifndef nil
#define nil ((id)0)
#endif
#ifndef Nil
#define Nil ((Class)0)
#endif

struct dust_objc_super {
    id    receiver;
    Class super_class;
};

struct dust_objc_method {
    SEL         sel;
    IMP         imp;
    const char *types;
};

struct dust_objc_ivar {
    const char *name;
    const char *type;
    ptrdiff_t   offset;
    size_t      size;
};

/* Base ObjC object header (all instances start with this) */
struct dust_objc_object {
    Class    isa;
    int32_t  retain_count;
    void    *priv;
};

/* ObjC class structure (also an object whose isa points to its metaclass) */
struct dust_objc_class {
    Class                   isa;            /* metaclass */
    Class                   superclass;
    void                   *cache_buckets;
    uint32_t                cache_mask;
    uint32_t                flags;
    const char             *name;
    size_t                  instance_size;
    struct dust_objc_method *methods;
    size_t                  method_count;
    size_t                  method_cap;
    struct dust_objc_ivar  *ivars;
    size_t                  ivar_count;
    size_t                  ivar_cap;
};

#define DUST_CLS_META       (1u << 0)
#define DUST_CLS_REGISTERED (1u << 1)

/* Association policies */
enum {
    OBJC_ASSOCIATION_ASSIGN           = 0,
    OBJC_ASSOCIATION_RETAIN_NONATOMIC = 1,
    OBJC_ASSOCIATION_COPY_NONATOMIC   = 3,
    OBJC_ASSOCIATION_RETAIN           = 01401,
    OBJC_ASSOCIATION_COPY             = 01403
};

/* Core runtime API */
int   dust_objc_init(void);
int   dust_objc_realize_macho(const void *macho_img);
void *dust_objc_lookup_imp(void *self, const char *sel);
void *dust_objc_lookup_super_imp(void *super_struct, const char *sel);
void *dust_objc_lookup_super2_imp(void *super_struct, const char *sel);

/* Helper API for internal shims & @gfx-audio-io (input_mfi.c, video_avplayer.c) */
Class dust_objc_register_class(const char *name, const char *super_name, size_t extra_size);
int   dust_objc_add_method(Class cls, const char *sel_name, void *imp, const char *types);
int   dust_objc_add_class_method(Class cls, const char *sel_name, void *imp, const char *types);
id    dust_objc_alloc(Class cls);
void *dust_objc_get_priv(id obj);
void  dust_objc_set_priv(id obj, void *priv);

/* Convenience C-to-ObjC message dispatch helpers */
id dust_objc_send0(id self, const char *sel);
id dust_objc_send1(id self, const char *sel, void *a1);
id dust_objc_send2(id self, const char *sel, void *a1, void *a2);
id dust_objc_send3(id self, const char *sel, void *a1, void *a2, void *a3);

/* Standard ObjC 2.0 runtime functions */
Class       dust_objc_getClass(const char *name);
Class       dust_objc_lookUpClass(const char *name);
Class       dust_objc_getMetaClass(const char *name);
Class       dust_objc_allocateClassPair(Class superclass, const char *name, size_t extraBytes);
void        dust_objc_registerClassPair(Class cls);
BOOL        dust_class_addMethod(Class cls, SEL name, IMP imp, const char *types);
IMP         dust_class_replaceMethod(Class cls, SEL name, IMP imp, const char *types);
BOOL        dust_class_addIvar(Class cls, const char *name, size_t size, uint8_t alignment, const char *types);
Method      dust_class_getInstanceMethod(Class cls, SEL name);
Method      dust_class_getClassMethod(Class cls, SEL name);
IMP         dust_class_getMethodImplementation(Class cls, SEL name);
BOOL        dust_class_respondsToSelector(Class cls, SEL sel);
Class       dust_class_getSuperclass(Class cls);
const char *dust_class_getName(Class cls);
size_t      dust_class_getInstanceSize(Class cls);
BOOL        dust_class_isMetaClass(Class cls);
Ivar        dust_class_getInstanceVariable(Class cls, const char *name);
id          dust_class_createInstance(Class cls, size_t extraBytes);

Class       dust_object_getClass(id obj);
Class       dust_object_setClass(id obj, Class cls);
const char *dust_object_getClassName(id obj);
id          dust_object_getIvar(id obj, Ivar ivar);
void        dust_object_setIvar(id obj, Ivar ivar, id value);
Ivar        dust_object_getInstanceVariable(id obj, const char *name, void **outValue);
Ivar        dust_object_setInstanceVariable(id obj, const char *name, void *value);

ptrdiff_t   dust_ivar_getOffset(Ivar v);
const char *dust_ivar_getName(Ivar v);
const char *dust_ivar_getTypeEncoding(Ivar v);

SEL         dust_method_getName(Method m);
IMP         dust_method_getImplementation(Method m);
IMP         dust_method_setImplementation(Method m, IMP imp);
const char *dust_method_getTypeEncoding(Method m);

SEL         dust_sel_registerName(const char *str);
const char *dust_sel_getName(SEL sel);
BOOL        dust_sel_isEqual(SEL lhs, SEL rhs);

void        dust_objc_setAssociatedObject(id object, const void *key, id value, uintptr_t policy);
id          dust_objc_getAssociatedObject(id object, const void *key);
void        dust_objc_removeAssociatedObjects(id object);

id          dust_objc_retain_raw(id obj);
void        dust_objc_release_raw(id obj);
id          dust_objc_retain(id obj);
void        dust_objc_release(id obj);
id          dust_objc_autorelease(id obj);
id          dust_objc_retainAutorelease(id obj);
id          dust_objc_retainAutoreleasedReturnValue(id obj);
id          dust_objc_autoreleaseReturnValue(id obj);
void        dust_objc_storeStrong(id *location, id obj);
void       *dust_objc_autoreleasePoolPush(void);
void        dust_objc_autoreleasePoolPop(void *pool);

void        dust_objc_exception_throw(id exception);
void        dust_objc_sync_enter(id obj);
void        dust_objc_sync_exit(id obj);

/* Subsystem registration hooks called by dust_objc_init() */
void dust_foundation_register_classes(void);
void dust_uikit_register_classes(void);

/* Assembly bridges provided by src/loader/abi_bridge.S (weak C fallback on host) */
extern void dust_objc_msgSend(void);
extern void dust_objc_msgSendSuper(void);
extern void dust_objc_msgSendSuper2(void);
extern void dust_objc_msgSend_stret(void);
extern void dust_objc_msgSendSuper_stret(void);
extern void dust_objc_msgSendSuper2_stret(void);

#ifdef __cplusplus
}
#endif

#endif /* DUST_OBJC_RUNTIME_H */
