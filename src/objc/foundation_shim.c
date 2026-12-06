#include "objc/foundation_shim.h"
#include "objc/objc_runtime.h"
#include "reimpl/logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <time.h>

#ifdef __vita__
#include <psp2/kernel/processmgr.h>
#include <psp2/io/stat.h>
#include <psp2/io/fcntl.h>
#else
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#endif

/* --------------------------------------------------------------------------
 * Paths
 * -------------------------------------------------------------------------- */
static char g_data_root[256] = "ux0:data/dust";
static char g_save_root[256] = "ux0:data/dust/save";

void dust_foundation_set_paths(const char *data_root, const char *save_root) {
    if (data_root && data_root[0]) {
        snprintf(g_data_root, sizeof(g_data_root), "%s", data_root);
    }
    if (save_root && save_root[0]) {
        snprintf(g_save_root, sizeof(g_save_root), "%s", save_root);
    }
}

/* --------------------------------------------------------------------------
 * Mach-O __cfstring constant string layout
 * -------------------------------------------------------------------------- */
typedef struct dust_cfconst_string {
    void       *isa;
    uint32_t    flags;
    const void *data;
    uint32_t    length;
} dust_cfconst_string_t;

static struct dust_objc_class g_cfconst_meta;
static struct dust_objc_class g_cfconst_class = {
    .isa = &g_cfconst_meta,
    .superclass = NULL, /* wired to NSString in dust_foundation_register_classes */
    .flags = DUST_CLS_REGISTERED,
    .name = "__NSCFConstantString",
    .instance_size = sizeof(dust_cfconst_string_t),
};
static struct dust_objc_class g_cfconst_meta = {
    .isa = NULL,
    .superclass = NULL,
    .flags = DUST_CLS_META | DUST_CLS_REGISTERED,
    .name = "__NSCFConstantString",
    .instance_size = sizeof(struct dust_objc_class),
};

/* --------------------------------------------------------------------------
 * Internal payload structs
 * -------------------------------------------------------------------------- */
typedef struct {
    char  *utf8;
    size_t len;
    size_t cap;
} dust_str_priv_t;

typedef struct {
    id    *items;
    size_t count;
    size_t cap;
} dust_arr_priv_t;

typedef struct {
    char **keys;
    id    *vals;
    size_t count;
    size_t cap;
} dust_dict_priv_t;

typedef struct {
    uint8_t *bytes;
    size_t   len;
    size_t   cap;
} dust_data_priv_t;

typedef struct {
    int64_t ival;
    double  dval;
    int     is_float;
} dust_num_priv_t;

/* --------------------------------------------------------------------------
 * NSObject methods
 * -------------------------------------------------------------------------- */
static id nsobj_alloc(id self, SEL _cmd) {
    (void)_cmd;
    return dust_class_createInstance((Class)self, 0);
}

static id nsobj_allocWithZone(id self, SEL _cmd, void *zone) {
    (void)_cmd; (void)zone;
    return dust_class_createInstance((Class)self, 0);
}

static id nsobj_new(id self, SEL _cmd) {
    (void)_cmd;
    id obj = dust_class_createInstance((Class)self, 0);
    return dust_objc_send0(obj, "init");
}

static id nsobj_init(id self, SEL _cmd) {
    (void)_cmd;
    return self;
}

static id nsobj_retain(id self, SEL _cmd) {
    (void)_cmd;
    return dust_objc_retain_raw(self);
}

static void nsobj_release(id self, SEL _cmd) {
    (void)_cmd;
    dust_objc_release_raw(self);
}

static id nsobj_autorelease(id self, SEL _cmd) {
    (void)_cmd;
    return dust_objc_autorelease(self);
}

static void nsobj_dealloc(id self, SEL _cmd) {
    (void)_cmd;
    if (!self) return;
    dust_objc_removeAssociatedObjects(self);
    free(self);
}

static Class nsobj_class(id self, SEL _cmd) {
    (void)_cmd;
    if (!self) return Nil;
    if (self->isa && (self->isa->flags & DUST_CLS_META)) {
        /* self is already a Class object */
        return (Class)self;
    }
    return self->isa;
}

static Class nsobj_superclass(id self, SEL _cmd) {
    (void)_cmd;
    Class c = nsobj_class(self, _cmd);
    return c ? c->superclass : Nil;
}

static BOOL nsobj_isKindOfClass(id self, SEL _cmd, Class target) {
    (void)_cmd;
    if (!self || !target) return NO;
    Class c = self->isa;
    while (c) {
        if (c == target) return YES;
        c = c->superclass;
    }
    return NO;
}

static BOOL nsobj_isMemberOfClass(id self, SEL _cmd, Class target) {
    (void)_cmd;
    return (self && self->isa == target) ? YES : NO;
}

static BOOL nsobj_respondsToSelector(id self, SEL _cmd, SEL sel) {
    (void)_cmd;
    if (!self || !sel) return NO;
    return dust_class_respondsToSelector(self->isa, sel);
}

static BOOL nsobj_conformsToProtocol(id self, SEL _cmd, Protocol proto) {
    (void)_cmd; (void)self; (void)proto;
    return NO;
}

static BOOL nsobj_isEqual(id self, SEL _cmd, id other) {
    (void)_cmd;
    return (self == other) ? YES : NO;
}

static uintptr_t nsobj_hash(id self, SEL _cmd) {
    (void)_cmd;
    return (uintptr_t)self;
}

static id nsobj_self(id self, SEL _cmd) {
    (void)_cmd;
    return self;
}

static id nsobj_copy(id self, SEL _cmd) {
    (void)_cmd;
    return dust_objc_retain(self);
}

static id nsobj_description(id self, SEL _cmd) {
    (void)_cmd;
    char buf[128];
    snprintf(buf, sizeof(buf), "<%s: %p>", dust_object_getClassName(self), (void *)self);
    return dust_nsstring_create(buf);
}

static id nsobj_performSelector(id self, SEL _cmd, SEL sel) {
    (void)_cmd;
    if (!self || !sel) return nil;
    return dust_objc_send0(self, sel);
}

static id nsobj_performSelectorWithObject(id self, SEL _cmd, SEL sel, id obj) {
    (void)_cmd;
    if (!self || !sel) return nil;
    return dust_objc_send1(self, sel, obj);
}

static void nsobj_performSelectorOnMainThread(id self, SEL _cmd, SEL sel, id obj, BOOL wait) {
    (void)_cmd; (void)wait;
    if (!self || !sel) return;
    dust_objc_send1(self, sel, obj);
}

/* --------------------------------------------------------------------------
 * NSString / NSMutableString / CFString
 * -------------------------------------------------------------------------- */
static int is_cfconst_str(id obj) {
    return obj && obj->isa == &g_cfconst_class;
}

const char *dust_nsstring_utf8(id str) {
    if (!str) return "";
    if (is_cfconst_str(str)) {
        dust_cfconst_string_t *cs = (dust_cfconst_string_t *)str;
        if (!cs->data) return "";
        if ((cs->flags & 0x10u) == 0) {
            return (const char *)cs->data;
        }
        /* UTF-16 constant string fallback: convert into a small static ring buffer */
        static char utf16_buf[8][512];
        static int utf16_idx = 0;
        char *dst = utf16_buf[(utf16_idx++) & 7];
        const uint16_t *src = (const uint16_t *)cs->data;
        size_t n = cs->length < 511 ? cs->length : 511;
        for (size_t i = 0; i < n; i++) {
            dst[i] = (src[i] < 128) ? (char)src[i] : '?';
        }
        dst[n] = '\0';
        return dst;
    }
    dust_str_priv_t *p = (dust_str_priv_t *)str->priv;
    return (p && p->utf8) ? p->utf8 : "";
}

size_t dust_nsstring_length(id str) {
    if (!str) return 0;
    if (is_cfconst_str(str)) {
        dust_cfconst_string_t *cs = (dust_cfconst_string_t *)str;
        return cs->length;
    }
    dust_str_priv_t *p = (dust_str_priv_t *)str->priv;
    return p ? p->len : 0;
}

id dust_nsstring_create_len(const char *utf8, size_t len) {
    Class cls = dust_objc_lookUpClass("NSString");
    id obj = dust_objc_alloc(cls);
    if (!obj) return nil;
    dust_str_priv_t *p = (dust_str_priv_t *)calloc(1, sizeof(dust_str_priv_t));
    if (!p) return obj;
    p->cap = len + 1;
    p->utf8 = (char *)malloc(p->cap);
    if (p->utf8) {
        if (utf8 && len > 0) memcpy(p->utf8, utf8, len);
        p->utf8[len] = '\0';
        p->len = len;
    }
    obj->priv = p;
    return obj;
}

id dust_nsstring_create(const char *utf8) {
    if (!utf8) return dust_nsstring_create_len("", 0);
    return dust_nsstring_create_len(utf8, strlen(utf8));
}

static void nsstr_dealloc(id self, SEL _cmd) {
    if (is_cfconst_str(self)) return;
    dust_str_priv_t *p = (dust_str_priv_t *)self->priv;
    if (p) {
        free(p->utf8);
        free(p);
        self->priv = NULL;
    }
    nsobj_dealloc(self, _cmd);
}

static const char *nsstr_UTF8String(id self, SEL _cmd) {
    (void)_cmd;
    return dust_nsstring_utf8(self);
}

static const char *nsstr_cStringUsingEncoding(id self, SEL _cmd, uintptr_t enc) {
    (void)_cmd; (void)enc;
    return dust_nsstring_utf8(self);
}

static uintptr_t nsstr_length(id self, SEL _cmd) {
    (void)_cmd;
    return (uintptr_t)dust_nsstring_length(self);
}

static uint16_t nsstr_characterAtIndex(id self, SEL _cmd, uintptr_t idx) {
    (void)_cmd;
    const char *s = dust_nsstring_utf8(self);
    size_t len = strlen(s);
    return (idx < len) ? (uint16_t)(unsigned char)s[idx] : 0;
}

static id nsstr_initWithUTF8String(id self, SEL _cmd, const char *cstr);

static id nsstr_initWithCharactersLength(id self, SEL _cmd, const uint16_t *chars, uintptr_t len) {
    (void)_cmd;
    if (!chars || len == 0) {
        return nsstr_initWithUTF8String(self, _cmd, "");
    }
    /* Encode UTF-16LE -> UTF-8 */
    size_t cap = (size_t)len * 3u + 1u;
    char *utf8 = (char *)malloc(cap);
    if (!utf8) return nsstr_initWithUTF8String(self, _cmd, "");
    size_t out = 0;
    for (uintptr_t i = 0; i < len; i++) {
        uint16_t ch = chars[i];
        if (ch < 0x80u) {
            utf8[out++] = (char)ch;
        } else if (ch < 0x800u) {
            utf8[out++] = (char)(0xC0u | (ch >> 6));
            utf8[out++] = (char)(0x80u | (ch & 0x3Fu));
        } else {
            utf8[out++] = (char)(0xE0u | (ch >> 12));
            utf8[out++] = (char)(0x80u | ((ch >> 6) & 0x3Fu));
            utf8[out++] = (char)(0x80u | (ch & 0x3Fu));
        }
    }
    utf8[out] = '\0';
    id res = nsstr_initWithUTF8String(self, _cmd, utf8);
    free(utf8);
    return res;
}

static id nsstr_initWithCharactersNoCopy(id self, SEL _cmd, const uint16_t *chars, uintptr_t len, BOOL freeWhenDone) {
    id res = nsstr_initWithCharactersLength(self, _cmd, chars, len);
    if (freeWhenDone && chars) free((void *)chars);
    return res;
}

static void nsstr_getCharacters(id self, SEL _cmd, uint16_t *buffer) {
    (void)_cmd;
    if (!buffer) return;
    const char *s = dust_nsstring_utf8(self);
    size_t len = strlen(s);
    for (size_t i = 0; i < len; i++) {
        buffer[i] = (uint16_t)(unsigned char)s[i];
    }
}

typedef struct { uintptr_t location; uintptr_t length; } dust_nsrange_t;
static void nsstr_getCharactersRange(id self, SEL _cmd, uint16_t *buffer, dust_nsrange_t range) {
    (void)_cmd;
    if (!buffer) return;
    const char *s = dust_nsstring_utf8(self);
    size_t len = strlen(s);
    for (uintptr_t i = 0; i < range.length; i++) {
        uintptr_t idx = range.location + i;
        buffer[i] = (idx < len) ? (uint16_t)(unsigned char)s[idx] : 0;
    }
}

static uintptr_t nsobj_retainCount(id self, SEL _cmd) {
    (void)_cmd;
    return self ? (uintptr_t)(self->retain_count > 0 ? self->retain_count : 1) : 0;
}

static void dust_objc_vformat(char *out, size_t cap, const char *fmt, va_list ap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!fmt) return;

    size_t pos = 0;
    const char *p = fmt;
    while (*p && pos + 1 < cap) {
        if (*p != '%') {
            out[pos++] = *p++;
            continue;
        }
        const char *spec_start = p++;
        if (*p == '%') {
            out[pos++] = '%';
            p++;
            continue;
        }
        /* Skip flags, width, precision */
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') p++;
        while (*p >= '0' && *p <= '9') p++;
        if (*p == '.') {
            p++;
            if (*p == '*') {
                (void)va_arg(ap, int);
                p++;
            } else {
                while (*p >= '0' && *p <= '9') p++;
            }
        }
        int lcount = 0;
        while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 'j' || *p == 't') {
            if (*p == 'l') lcount++;
            p++;
        }
        char conv = *p ? *p++ : '\0';
        char tmp[1024];
        const char *piece = NULL;
        if (conv == '@') {
            id obj = va_arg(ap, id);
            if (!obj) {
                piece = "(null)";
            } else if (is_cfconst_str(obj) ||
                       (obj->isa && obj->isa->name &&
                        (strcmp(obj->isa->name, "NSString") == 0 ||
                         strcmp(obj->isa->name, "NSMutableString") == 0 ||
                         strcmp(obj->isa->name, "__NSCFConstantString") == 0))) {
                piece = dust_nsstring_utf8(obj);
            } else {
                const char *cname = (obj->isa && obj->isa->name) ? obj->isa->name : "NSObject";
                snprintf(tmp, sizeof(tmp), "<%s: %p>", cname, (void *)obj);
                piece = tmp;
            }
        } else if (conv == 's') {
            const char *s = va_arg(ap, const char *);
            piece = s ? s : "(null)";
        } else if (conv == 'S') {
            const uint16_t *ws = va_arg(ap, const uint16_t *);
            if (!ws) {
                piece = "(null)";
            } else {
                size_t k = 0;
                while (ws[k] && k + 1 < sizeof(tmp)) {
                    uint16_t ch = ws[k++];
                    tmp[k - 1] = (ch < 128) ? (char)ch : '?';
                }
                tmp[k] = '\0';
                piece = tmp;
            }
        } else if (conv == 'c') {
            int ch = va_arg(ap, int);
            tmp[0] = (char)ch;
            tmp[1] = '\0';
            piece = tmp;
        } else if (conv == 'd' || conv == 'i') {
            if (lcount >= 2) {
                long long v = va_arg(ap, long long);
                snprintf(tmp, sizeof(tmp), "%lld", v);
            } else {
                int v = va_arg(ap, int);
                snprintf(tmp, sizeof(tmp), "%d", v);
            }
            piece = tmp;
        } else if (conv == 'u') {
            if (lcount >= 2) {
                unsigned long long v = va_arg(ap, unsigned long long);
                snprintf(tmp, sizeof(tmp), "%llu", v);
            } else {
                unsigned int v = va_arg(ap, unsigned int);
                snprintf(tmp, sizeof(tmp), "%u", v);
            }
            piece = tmp;
        } else if (conv == 'x' || conv == 'X') {
            unsigned int v = va_arg(ap, unsigned int);
            snprintf(tmp, sizeof(tmp), (conv == 'X') ? "%X" : "%x", v);
            piece = tmp;
        } else if (conv == 'p') {
            void *ptr = va_arg(ap, void *);
            snprintf(tmp, sizeof(tmp), "%p", ptr);
            piece = tmp;
        } else if (conv == 'f' || conv == 'g' || conv == 'e' || conv == 'F' || conv == 'G' || conv == 'E') {
            double dv = va_arg(ap, double);
            snprintf(tmp, sizeof(tmp), "%g", dv);
            piece = tmp;
        } else {
            size_t slen = (size_t)(p - spec_start);
            if (slen >= sizeof(tmp)) slen = sizeof(tmp) - 1;
            memcpy(tmp, spec_start, slen);
            tmp[slen] = '\0';
            piece = tmp;
        }
        if (piece) {
            size_t plen = strlen(piece);
            if (pos + plen >= cap) plen = cap - 1 - pos;
            memcpy(out + pos, piece, plen);
            pos += plen;
        }
    }
    out[pos] = '\0';
}

static id nsstr_initWithFormatArguments(id self, SEL _cmd, id fmt_obj, va_list ap) {
    (void)_cmd;
    const char *fmt = dust_nsstring_utf8(fmt_obj);
    char buf[1536];
    dust_objc_vformat(buf, sizeof(buf), fmt, ap);
    return nsstr_initWithUTF8String(self, _cmd, buf);
}

static id nsstr_stringWithFormat(id self, SEL _cmd, id fmt_obj, ...) {
    (void)self; (void)_cmd;
    const char *fmt = dust_nsstring_utf8(fmt_obj);
    char buf[1536];
    va_list ap;
    va_start(ap, fmt_obj);
    dust_objc_vformat(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return dust_nsstring_create(buf);
}

static id nsstr_stringWithUTF8String(id self, SEL _cmd, const char *cstr) {
    (void)self; (void)_cmd;
    return dust_nsstring_create(cstr);
}

static id nsstr_initWithUTF8String(id self, SEL _cmd, const char *cstr) {
    (void)_cmd;
    if (!self || is_cfconst_str(self)) return dust_nsstring_create(cstr);
    size_t len = cstr ? strlen(cstr) : 0;
    dust_str_priv_t *p = (dust_str_priv_t *)calloc(1, sizeof(dust_str_priv_t));
    if (p) {
        p->cap = len + 1;
        p->utf8 = (char *)malloc(p->cap);
        if (p->utf8) {
            if (cstr) memcpy(p->utf8, cstr, len);
            p->utf8[len] = '\0';
            p->len = len;
        }
        self->priv = p;
    }
    return self;
}

static id nsstr_initWithBytesLengthEncoding(id self, SEL _cmd, const void *bytes, size_t len, uintptr_t enc) {
    (void)_cmd;
    if (bytes && len >= 2 &&
        (enc == 10u /* NSUnicodeStringEncoding / NSUTF16StringEncoding */ ||
         enc == 0x94000100u /* NSUTF16LittleEndianStringEncoding */ ||
         enc == 0x0100u /* kCFStringEncodingUTF16 */ ||
         enc == 0x14000100u /* kCFStringEncodingUTF16LE */)) {
        return nsstr_initWithCharactersLength(self, _cmd, (const uint16_t *)bytes, len / 2u);
    }
    if (!self || is_cfconst_str(self)) return dust_nsstring_create_len((const char *)bytes, len);
    dust_str_priv_t *p = (dust_str_priv_t *)calloc(1, sizeof(dust_str_priv_t));
    if (p) {
        p->cap = len + 1;
        p->utf8 = (char *)malloc(p->cap);
        if (p->utf8) {
            if (bytes && len > 0) memcpy(p->utf8, bytes, len);
            p->utf8[len] = '\0';
            p->len = len;
        }
        self->priv = p;
    }
    return self;
}

static id nsstr_stringByAppendingPathComponent(id self, SEL _cmd, id comp) {
    (void)_cmd;
    const char *a = dust_nsstring_utf8(self);
    const char *b = dust_nsstring_utf8(comp);
    size_t la = strlen(a);
    size_t lb = strlen(b);
    int need_slash = (la > 0 && a[la - 1] != '/' && b[0] != '/');
    char *buf = (char *)malloc(la + lb + 2);
    if (!buf) return dust_nsstring_create("");
    memcpy(buf, a, la);
    if (need_slash) buf[la++] = '/';
    memcpy(buf + la, b, lb + 1);
    id res = dust_nsstring_create(buf);
    free(buf);
    return res;
}

static id nsstr_stringByAppendingString(id self, SEL _cmd, id other) {
    (void)_cmd;
    const char *a = dust_nsstring_utf8(self);
    const char *b = dust_nsstring_utf8(other);
    size_t la = strlen(a), lb = strlen(b);
    char *buf = (char *)malloc(la + lb + 1);
    if (!buf) return dust_nsstring_create("");
    memcpy(buf, a, la);
    memcpy(buf + la, b, lb + 1);
    id res = dust_nsstring_create(buf);
    free(buf);
    return res;
}

static BOOL nsstr_isEqualToString(id self, SEL _cmd, id other) {
    (void)_cmd;
    if (self == other) return YES;
    if (!other) return NO;
    return strcmp(dust_nsstring_utf8(self), dust_nsstring_utf8(other)) == 0 ? YES : NO;
}

static void nsmstr_append_cstr(id self, const char *add) {
    if (!self || is_cfconst_str(self) || !add) return;
    size_t add_len = strlen(add);
    dust_str_priv_t *p = (dust_str_priv_t *)self->priv;
    if (!p) {
        p = (dust_str_priv_t *)calloc(1, sizeof(dust_str_priv_t));
        self->priv = p;
    }
    if (p->len + add_len + 1 > p->cap) {
        size_t new_cap = (p->len + add_len + 1) * 2;
        char *nb = (char *)realloc(p->utf8, new_cap);
        if (!nb) return;
        p->utf8 = nb;
        p->cap = new_cap;
    }
    memcpy(p->utf8 + p->len, add, add_len + 1);
    p->len += add_len;
}

static void nsmstr_appendString(id self, SEL _cmd, id other) {
    (void)_cmd;
    if (!other) return;
    nsmstr_append_cstr(self, dust_nsstring_utf8(other));
}

static void nsmstr_appendFormat(id self, SEL _cmd, id fmt_obj, ...) {
    (void)_cmd;
    if (!self || !fmt_obj) return;
    const char *fmt = dust_nsstring_utf8(fmt_obj);
    char buf[1536];
    va_list ap;
    va_start(ap, fmt_obj);
    dust_objc_vformat(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    nsmstr_append_cstr(self, buf);
}

static id nsstr_description(id self, SEL _cmd) {
    (void)_cmd;
    return self;
}

static id nsstr_string(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_nsstring_create("");
}

/* --------------------------------------------------------------------------
 * NSArray / NSMutableArray
 * -------------------------------------------------------------------------- */
id dust_nsarray_create(id *items, size_t count) {
    Class cls = dust_objc_lookUpClass("NSArray");
    id obj = dust_objc_alloc(cls);
    if (!obj) return nil;
    dust_arr_priv_t *p = (dust_arr_priv_t *)calloc(1, sizeof(dust_arr_priv_t));
    if (p && count > 0) {
        p->items = (id *)malloc(count * sizeof(id));
        if (p->items) {
            for (size_t i = 0; i < count; i++) {
                p->items[i] = dust_objc_retain(items[i]);
            }
            p->count = count;
            p->cap = count;
        }
    }
    obj->priv = p;
    return obj;
}

size_t dust_nsarray_count(id arr) {
    if (!arr || !arr->priv) return 0;
    return ((dust_arr_priv_t *)arr->priv)->count;
}

id dust_nsarray_object_at(id arr, size_t index) {
    if (!arr || !arr->priv) return nil;
    dust_arr_priv_t *p = (dust_arr_priv_t *)arr->priv;
    return (index < p->count) ? p->items[index] : nil;
}

void dust_nsarray_add(id arr, id obj) {
    if (!arr || !obj) return;
    dust_arr_priv_t *p = (dust_arr_priv_t *)arr->priv;
    if (!p) {
        p = (dust_arr_priv_t *)calloc(1, sizeof(dust_arr_priv_t));
        arr->priv = p;
    }
    if (p->count >= p->cap) {
        size_t nc = p->cap ? p->cap * 2 : 8;
        id *ni = (id *)realloc(p->items, nc * sizeof(id));
        if (!ni) return;
        p->items = ni;
        p->cap = nc;
    }
    p->items[p->count++] = dust_objc_retain(obj);
}

static id nsarr_array(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_nsarray_create(NULL, 0);
}

static id nsarr_arrayWithObject(id self, SEL _cmd, id obj) {
    (void)self; (void)_cmd;
    return obj ? dust_nsarray_create(&obj, 1) : dust_nsarray_create(NULL, 0);
}

static id nsarr_arrayWithObjectsCount(id self, SEL _cmd, id *objs, uintptr_t count) {
    (void)self; (void)_cmd;
    return (objs && count > 0) ? dust_nsarray_create(objs, (size_t)count) : dust_nsarray_create(NULL, 0);
}

static uintptr_t nsarr_count(id self, SEL _cmd) {
    (void)_cmd;
    return (uintptr_t)dust_nsarray_count(self);
}

static id nsarr_objectAtIndex(id self, SEL _cmd, uintptr_t idx) {
    (void)_cmd;
    return dust_nsarray_object_at(self, idx);
}

static id nsarr_firstObject(id self, SEL _cmd) {
    (void)_cmd;
    return dust_nsarray_object_at(self, 0);
}

static id nsarr_lastObject(id self, SEL _cmd) {
    (void)_cmd;
    size_t n = dust_nsarray_count(self);
    return n > 0 ? dust_nsarray_object_at(self, n - 1) : nil;
}

static void nsarr_addObject(id self, SEL _cmd, id obj) {
    (void)_cmd;
    dust_nsarray_add(self, obj);
}

static void nsarr_dealloc(id self, SEL _cmd) {
    dust_arr_priv_t *p = (dust_arr_priv_t *)self->priv;
    if (p) {
        for (size_t i = 0; i < p->count; i++) dust_objc_release(p->items[i]);
        free(p->items);
        free(p);
        self->priv = NULL;
    }
    nsobj_dealloc(self, _cmd);
}

/* --------------------------------------------------------------------------
 * NSDictionary / NSMutableDictionary
 * -------------------------------------------------------------------------- */
id dust_nsdict_create(void) {
    Class cls = dust_objc_lookUpClass("NSMutableDictionary");
    id obj = dust_objc_alloc(cls);
    if (!obj) return nil;
    obj->priv = calloc(1, sizeof(dust_dict_priv_t));
    return obj;
}

void dust_nsdict_set(id dict, const char *key, id value) {
    if (!dict || !key) return;
    dust_dict_priv_t *p = (dust_dict_priv_t *)dict->priv;
    if (!p) {
        p = (dust_dict_priv_t *)calloc(1, sizeof(dust_dict_priv_t));
        dict->priv = p;
    }
    for (size_t i = 0; i < p->count; i++) {
        if (strcmp(p->keys[i], key) == 0) {
            dust_objc_release(p->vals[i]);
            p->vals[i] = dust_objc_retain(value);
            return;
        }
    }
    if (p->count >= p->cap) {
        size_t nc = p->cap ? p->cap * 2 : 8;
        char **nk = (char **)realloc(p->keys, nc * sizeof(char *));
        id *nv = (id *)realloc(p->vals, nc * sizeof(id));
        if (!nk || !nv) return;
        p->keys = nk;
        p->vals = nv;
        p->cap = nc;
    }
    p->keys[p->count] = strdup(key);
    p->vals[p->count] = dust_objc_retain(value);
    p->count++;
}

id dust_nsdict_get(id dict, const char *key) {
    if (!dict || !dict->priv || !key) return nil;
    dust_dict_priv_t *p = (dust_dict_priv_t *)dict->priv;
    for (size_t i = 0; i < p->count; i++) {
        if (strcmp(p->keys[i], key) == 0) return p->vals[i];
    }
    return nil;
}

static id nsdict_dictionary(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_nsdict_create();
}

static id nsdict_dictionaryWithObjectsForKeys(id self, SEL _cmd, id objects, id keys) {
    (void)self; (void)_cmd;
    id dict = dust_nsdict_create();
    size_t n_obj = dust_nsarray_count(objects);
    size_t n_key = dust_nsarray_count(keys);
    size_t n = (n_obj < n_key) ? n_obj : n_key;
    for (size_t i = 0; i < n; i++) {
        dust_nsdict_set(dict, dust_nsarray_object_at(keys, i), dust_nsarray_object_at(objects, i));
    }
    return dict;
}

static id nsdict_objectForKey(id self, SEL _cmd, id key) {
    (void)_cmd;
    if (!key) return nil;
    return dust_nsdict_get(self, dust_nsstring_utf8(key));
}

static void nsdict_setObjectForKey(id self, SEL _cmd, id val, id key) {
    (void)_cmd;
    if (!key) return;
    dust_nsdict_set(self, dust_nsstring_utf8(key), val);
}

static uintptr_t nsdict_count(id self, SEL _cmd) {
    (void)_cmd;
    if (!self || !self->priv) return 0;
    return ((dust_dict_priv_t *)self->priv)->count;
}

static void nsdict_dealloc(id self, SEL _cmd) {
    dust_dict_priv_t *p = (dust_dict_priv_t *)self->priv;
    if (p) {
        for (size_t i = 0; i < p->count; i++) {
            free(p->keys[i]);
            dust_objc_release(p->vals[i]);
        }
        free(p->keys);
        free(p->vals);
        free(p);
        self->priv = NULL;
    }
    nsobj_dealloc(self, _cmd);
}

/* --------------------------------------------------------------------------
 * NSData / NSNumber
 * -------------------------------------------------------------------------- */
id dust_nsdata_create(const void *bytes, size_t len) {
    Class cls = dust_objc_lookUpClass("NSData");
    id obj = dust_objc_alloc(cls);
    if (!obj) return nil;
    dust_data_priv_t *p = (dust_data_priv_t *)calloc(1, sizeof(dust_data_priv_t));
    if (p && len > 0) {
        p->bytes = (uint8_t *)malloc(len);
        if (p->bytes) {
            if (bytes) memcpy(p->bytes, bytes, len);
            else memset(p->bytes, 0, len);
            p->len = len;
            p->cap = len;
        }
    }
    obj->priv = p;
    return obj;
}

const void *dust_nsdata_bytes(id data) {
    if (!data || !data->priv) return NULL;
    return ((dust_data_priv_t *)data->priv)->bytes;
}

size_t dust_nsdata_length(id data) {
    if (!data || !data->priv) return 0;
    return ((dust_data_priv_t *)data->priv)->len;
}

static const void *nsdata_bytes(id self, SEL _cmd) { (void)_cmd; return dust_nsdata_bytes(self); }
static uintptr_t nsdata_length(id self, SEL _cmd) { (void)_cmd; return dust_nsdata_length(self); }
static id nsdata_dataWithBytesLength(id self, SEL _cmd, const void *b, size_t len) {
    (void)self; (void)_cmd;
    return dust_nsdata_create(b, len);
}

static dust_data_priv_t *ensure_data_priv(id self, size_t init_cap) {
    if (!self) return NULL;
    dust_data_priv_t *p = (dust_data_priv_t *)self->priv;
    if (!p) {
        p = (dust_data_priv_t *)calloc(1, sizeof(dust_data_priv_t));
        if (!p) return NULL;
        if (init_cap > 0) {
            p->bytes = (uint8_t *)calloc(1, init_cap);
            if (p->bytes) p->cap = init_cap;
        }
        self->priv = p;
    }
    return p;
}

static id nsmdata_initWithCapacity(id self, SEL _cmd, uintptr_t cap) {
    (void)_cmd;
    ensure_data_priv(self, (size_t)cap);
    return self;
}

static id nsmdata_dataWithCapacity(id self, SEL _cmd, uintptr_t cap) {
    (void)_cmd;
    Class cls = (self && (self->isa->flags & DUST_CLS_META)) ? (Class)self : dust_objc_lookUpClass("NSMutableData");
    id obj = dust_objc_alloc(cls);
    ensure_data_priv(obj, (size_t)cap);
    return obj;
}

static void nsmdata_appendBytesLength(id self, SEL _cmd, const void *bytes, uintptr_t len) {
    (void)_cmd;
    if (!self || !bytes || len == 0) return;
    dust_data_priv_t *p = ensure_data_priv(self, (size_t)len);
    if (!p) return;
    size_t need = p->len + (size_t)len;
    if (need > p->cap) {
        size_t nc = p->cap ? p->cap * 2u : 64u;
        while (nc < need) nc *= 2u;
        uint8_t *nb = (uint8_t *)realloc(p->bytes, nc);
        if (!nb) return;
        p->bytes = nb;
        p->cap = nc;
    }
    memcpy(p->bytes + p->len, bytes, (size_t)len);
    p->len = need;
}

static void nsmdata_appendData(id self, SEL _cmd, id other) {
    (void)_cmd;
    const void *b = dust_nsdata_bytes(other);
    size_t l = dust_nsdata_length(other);
    if (b && l > 0) nsmdata_appendBytesLength(self, _cmd, b, (uintptr_t)l);
}

static void *nsmdata_mutableBytes(id self, SEL _cmd) {
    (void)_cmd;
    dust_data_priv_t *p = ensure_data_priv(self, 0);
    return p ? (void *)p->bytes : NULL;
}

static void nsmdata_setLength(id self, SEL _cmd, uintptr_t new_len) {
    (void)_cmd;
    dust_data_priv_t *p = ensure_data_priv(self, (size_t)new_len);
    if (!p) return;
    if (new_len > p->cap) {
        uint8_t *nb = (uint8_t *)realloc(p->bytes, (size_t)new_len);
        if (!nb) return;
        memset(nb + p->cap, 0, (size_t)new_len - p->cap);
        p->bytes = nb;
        p->cap = (size_t)new_len;
    } else if (new_len > p->len) {
        memset(p->bytes + p->len, 0, (size_t)new_len - p->len);
    }
    p->len = (size_t)new_len;
}

static void nsdata_dealloc(id self, SEL _cmd) {
    dust_data_priv_t *p = (dust_data_priv_t *)self->priv;
    if (p) {
        free(p->bytes);
        free(p);
        self->priv = NULL;
    }
    nsobj_dealloc(self, _cmd);
}

id dust_nsnumber_int(int64_t v) {
    Class cls = dust_objc_lookUpClass("NSNumber");
    id obj = dust_objc_alloc(cls);
    if (!obj) return nil;
    dust_num_priv_t *p = (dust_num_priv_t *)calloc(1, sizeof(dust_num_priv_t));
    if (p) {
        p->ival = v;
        p->dval = (double)v;
        p->is_float = 0;
    }
    obj->priv = p;
    return obj;
}

id dust_nsnumber_double(double v) {
    Class cls = dust_objc_lookUpClass("NSNumber");
    id obj = dust_objc_alloc(cls);
    if (!obj) return nil;
    dust_num_priv_t *p = (dust_num_priv_t *)calloc(1, sizeof(dust_num_priv_t));
    if (p) {
        p->dval = v;
        p->ival = (int64_t)v;
        p->is_float = 1;
    }
    obj->priv = p;
    return obj;
}

int64_t dust_nsnumber_as_int(id num) {
    if (!num || !num->priv) return 0;
    return ((dust_num_priv_t *)num->priv)->ival;
}

double dust_nsnumber_as_double(id num) {
    if (!num || !num->priv) return 0.0;
    return ((dust_num_priv_t *)num->priv)->dval;
}

static id nsnum_numberWithInt(id self, SEL _cmd, int v) { (void)self; (void)_cmd; return dust_nsnumber_int(v); }
static id nsnum_numberWithBool(id self, SEL _cmd, BOOL v) { (void)self; (void)_cmd; return dust_nsnumber_int(v ? 1 : 0); }
static DUST_SOFTFP id nsnum_numberWithFloat(id self, SEL _cmd, float v) { (void)self; (void)_cmd; return dust_nsnumber_double(v); }
static DUST_SOFTFP id nsnum_numberWithDouble(id self, SEL _cmd, double v) { (void)self; (void)_cmd; return dust_nsnumber_double(v); }
static int nsnum_intValue(id self, SEL _cmd) { (void)_cmd; return (int)dust_nsnumber_as_int(self); }
static BOOL nsnum_boolValue(id self, SEL _cmd) { (void)_cmd; return dust_nsnumber_as_int(self) != 0 ? YES : NO; }
static DUST_SOFTFP float nsnum_floatValue(id self, SEL _cmd) { (void)_cmd; return (float)dust_nsnumber_as_double(self); }
static DUST_SOFTFP double nsnum_doubleValue(id self, SEL _cmd) { (void)_cmd; return dust_nsnumber_as_double(self); }

/* --------------------------------------------------------------------------
 * NSBundle, NSFileManager, NSLocale, NSTimeZone, NSNotificationCenter,
 * NSUserDefaults, NSThread, NSRunLoop, NSURL, NSProcessInfo
 * -------------------------------------------------------------------------- */
static id g_main_bundle = nil;
static id g_file_manager = nil;
static id g_locale = nil;
static id g_timezone = nil;
static id g_notif_center = nil;
static id g_user_defaults = nil;
static id g_main_thread = nil;
static id g_main_runloop = nil;
static id g_process_info = nil;

static id nsbundle_mainBundle(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_main_bundle) {
        g_main_bundle = dust_objc_alloc(dust_objc_lookUpClass("NSBundle"));
        g_main_bundle->retain_count = 0; /* immortal singleton */
    }
    return g_main_bundle;
}

static id nsbundle_bundlePath(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_nsstring_create(g_data_root);
}

static id nsbundle_resourcePath(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_nsstring_create(g_data_root);
}

static id nsbundle_bundleIdentifier(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_nsstring_create("com.humblehearts.dust");
}

static id nsbundle_pathForResourceOfType(id self, SEL _cmd, id name, id ext) {
    (void)self; (void)_cmd;
    const char *n = dust_nsstring_utf8(name);
    const char *e = dust_nsstring_utf8(ext);
    char buf[512];
    if (e && e[0]) snprintf(buf, sizeof(buf), "%s/%s.%s", g_data_root, n, e);
    else           snprintf(buf, sizeof(buf), "%s/%s", g_data_root, n);
    return dust_nsstring_create(buf);
}

static id nsbundle_infoDictionary(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    static id info = nil;
    if (!info) {
        info = dust_nsdict_create();
        info->retain_count = 0;
        dust_nsdict_set(info, "CFBundleIdentifier", dust_nsstring_create("com.humblehearts.dust"));
        dust_nsdict_set(info, "CFBundleVersion", dust_nsstring_create("1.7"));
        dust_nsdict_set(info, "CFBundleShortVersionString", dust_nsstring_create("1.7"));
        dust_nsdict_set(info, "CFBundleExecutable", dust_nsstring_create("DAET_iOS"));
    }
    return info;
}

static id nsbundle_objectForInfoDictionaryKey(id self, SEL _cmd, id key) {
    return nsdict_objectForKey(nsbundle_infoDictionary(self, _cmd), _cmd, key);
}

static id nsfm_defaultManager(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_file_manager) {
        g_file_manager = dust_objc_alloc(dust_objc_lookUpClass("NSFileManager"));
        g_file_manager->retain_count = 0;
    }
    return g_file_manager;
}

static BOOL nsfm_fileExistsAtPath(id self, SEL _cmd, id path) {
    (void)self; (void)_cmd;
    const char *p = dust_nsstring_utf8(path);
    if (!p || !p[0]) return NO;
#ifdef __vita__
    SceIoStat st;
    return (sceIoGetstat(p, &st) >= 0) ? YES : NO;
#else
    struct stat st;
    return (stat(p, &st) == 0) ? YES : NO;
#endif
}

static BOOL nsfm_fileExistsAtPathIsDir(id self, SEL _cmd, id path, BOOL *isDir) {
    (void)self; (void)_cmd;
    const char *p = dust_nsstring_utf8(path);
    if (!p || !p[0]) {
        if (isDir) *isDir = NO;
        return NO;
    }
#ifdef __vita__
    SceIoStat st;
    if (sceIoGetstat(p, &st) < 0) {
        if (isDir) *isDir = NO;
        return NO;
    }
    if (isDir) *isDir = SCE_S_ISDIR(st.st_mode) ? YES : NO;
    return YES;
#else
    struct stat st;
    if (stat(p, &st) != 0) {
        if (isDir) *isDir = NO;
        return NO;
    }
    if (isDir) *isDir = S_ISDIR(st.st_mode) ? YES : NO;
    return YES;
#endif
}

static id nsfm_URLsForDirectoryInDomains(id self, SEL _cmd, uintptr_t dir, uintptr_t mask) {
    (void)self; (void)_cmd; (void)dir; (void)mask;
    id url = dust_objc_send1((id)dust_objc_lookUpClass("NSURL"), "fileURLWithPath:", dust_nsstring_create(g_save_root));
    return dust_nsarray_create(&url, 1);
}

static id nslocale_currentLocale(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_locale) {
        g_locale = dust_objc_alloc(dust_objc_lookUpClass("NSLocale"));
        g_locale->retain_count = 0;
    }
    return g_locale;
}

static id nslocale_localeIdentifier(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_nsstring_create("en_US");
}

static id nslocale_preferredLanguages(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    id en = dust_nsstring_create("en-US");
    return dust_nsarray_create(&en, 1);
}

static id nslocale_objectForKey(id self, SEL _cmd, id key) {
    (void)self; (void)_cmd;
    const char *k = dust_nsstring_utf8(key);
    if (strstr(k, "Language")) return dust_nsstring_create("en");
    if (strstr(k, "Country")) return dust_nsstring_create("US");
    return dust_nsstring_create("en_US");
}

static id nstz_localTimeZone(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_timezone) {
        g_timezone = dust_objc_alloc(dust_objc_lookUpClass("NSTimeZone"));
        g_timezone->retain_count = 0;
    }
    return g_timezone;
}

static id nstz_name(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return dust_nsstring_create("UTC");
}

static intptr_t nstz_secondsFromGMT(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return 0;
}

/* NSNotificationCenter observer list */
typedef struct {
    id   observer;
    SEL  selector;
    char name[128];
    id   object;
} notif_obs_t;

#define MAX_NOTIF_OBS 128
static notif_obs_t g_notif_obs[MAX_NOTIF_OBS];
static size_t      g_notif_obs_count = 0;

static id nsnc_defaultCenter(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_notif_center) {
        g_notif_center = dust_objc_alloc(dust_objc_lookUpClass("NSNotificationCenter"));
        g_notif_center->retain_count = 0;
    }
    return g_notif_center;
}

static void nsnc_addObserver(id self, SEL _cmd, id observer, SEL sel, id name, id object) {
    (void)self; (void)_cmd;
    if (!observer || !sel || g_notif_obs_count >= MAX_NOTIF_OBS) return;
    notif_obs_t *e = &g_notif_obs[g_notif_obs_count++];
    e->observer = observer;
    e->selector = sel;
    snprintf(e->name, sizeof(e->name), "%s", name ? dust_nsstring_utf8(name) : "");
    e->object = object;
}

static void nsnc_removeObserver(id self, SEL _cmd, id observer) {
    (void)self; (void)_cmd;
    for (size_t i = 0; i < g_notif_obs_count; ) {
        if (g_notif_obs[i].observer == observer) {
            g_notif_obs[i] = g_notif_obs[--g_notif_obs_count];
        } else {
            i++;
        }
    }
}

void dust_notification_post(const char *name, id object, id userInfo) {
    if (!name) return;
    id notif = dust_objc_alloc(dust_objc_lookUpClass("NSNotification"));
    id dict = dust_nsdict_create();
    dust_nsdict_set(dict, "name", dust_nsstring_create(name));
    if (object) dust_nsdict_set(dict, "object", object);
    if (userInfo) dust_nsdict_set(dict, "userInfo", userInfo);
    notif->priv = dict;

    /* Snapshot matching observers before dispatching because callbacks
     * (e.g., MonoGame VideoPlayer.OnStop) often call removeObserver: inline. */
    notif_obs_t snap[MAX_NOTIF_OBS];
    size_t snap_n = 0;
    for (size_t i = 0; i < g_notif_obs_count && snap_n < MAX_NOTIF_OBS; i++) {
        if (g_notif_obs[i].name[0] != '\0' && strcmp(g_notif_obs[i].name, name) != 0) {
            continue;
        }
        if (g_notif_obs[i].object != nil && object != nil && g_notif_obs[i].object != object) {
            continue;
        }
        snap[snap_n++] = g_notif_obs[i];
    }
    for (size_t i = 0; i < snap_n; i++) {
        dust_objc_send1(snap[i].observer, snap[i].selector, notif);
    }
}

static void nsnc_postNotificationName(id self, SEL _cmd, id name, id obj) {
    (void)self; (void)_cmd;
    dust_notification_post(dust_nsstring_utf8(name), obj, nil);
}

static id nsnotif_name(id self, SEL _cmd) {
    (void)_cmd;
    return self && self->priv ? dust_nsdict_get((id)self->priv, "name") : dust_nsstring_create("");
}
static id nsnotif_object(id self, SEL _cmd) {
    (void)_cmd;
    return self && self->priv ? dust_nsdict_get((id)self->priv, "object") : nil;
}
static id nsnotif_userInfo(id self, SEL _cmd) {
    (void)_cmd;
    return self && self->priv ? dust_nsdict_get((id)self->priv, "userInfo") : nil;
}

/* NSUserDefaults */
static id nsud_standardUserDefaults(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_user_defaults) {
        g_user_defaults = dust_objc_alloc(dust_objc_lookUpClass("NSUserDefaults"));
        g_user_defaults->retain_count = 0;
        g_user_defaults->priv = dust_nsdict_create();
    }
    return g_user_defaults;
}

static id nsud_objectForKey(id self, SEL _cmd, id key) {
    (void)_cmd;
    if (!self || !self->priv) return nil;
    return dust_nsdict_get((id)self->priv, dust_nsstring_utf8(key));
}

static void nsud_setObjectForKey(id self, SEL _cmd, id val, id key) {
    (void)_cmd;
    if (!self || !self->priv) return;
    dust_nsdict_set((id)self->priv, dust_nsstring_utf8(key), val);
}

static BOOL nsud_synchronize(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return YES;
}

/* NSThread / NSRunLoop / NSURL / NSProcessInfo / NSAutoreleasePool */
static id nsthread_currentThread(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_main_thread) {
        g_main_thread = dust_objc_alloc(dust_objc_lookUpClass("NSThread"));
        g_main_thread->retain_count = 0;
    }
    return g_main_thread;
}
static BOOL nsthread_isMainThread(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static BOOL nsthread_isMultiThreaded(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static void nsthread_detachNewThreadSelector(id self, SEL _cmd, SEL sel, id target, id arg) {
    (void)self; (void)_cmd; (void)sel; (void)target; (void)arg;
    /* Runtime is already multithreaded; Xamarin invokes this only to enter Cocoa MT mode. */
}
static id nsthread_threadDictionary(id self, SEL _cmd) {
    (void)_cmd;
    if (!self) return nil;
    if (!self->priv) {
        self->priv = dust_nsdict_create();
    }
    return (id)self->priv;
}

static id nsrunloop_currentRunLoop(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_main_runloop) {
        g_main_runloop = dust_objc_alloc(dust_objc_lookUpClass("NSRunLoop"));
        g_main_runloop->retain_count = 0;
    }
    return g_main_runloop;
}

static id nsurl_fileURLWithPath(id self, SEL _cmd, id path) {
    (void)self; (void)_cmd;
    id url = dust_objc_alloc(dust_objc_lookUpClass("NSURL"));
    url->priv = dust_objc_retain(path);
    return url;
}

static id nsurl_fileURLWithPathIsDir(id self, SEL _cmd, id path, BOOL isDir) {
    (void)isDir;
    return nsurl_fileURLWithPath(self, _cmd, path);
}

static id nsurl_initFileURLWithPath(id self, SEL _cmd, id path) {
    (void)_cmd;
    if (!self) return nil;
    if (self->priv) dust_objc_release((id)self->priv);
    self->priv = dust_objc_retain(path);
    return self;
}

static id nsurl_initFileURLWithPathIsDir(id self, SEL _cmd, id path, BOOL isDir) {
    (void)isDir;
    return nsurl_initFileURLWithPath(self, _cmd, path);
}

static id nsurl_path(id self, SEL _cmd) {
    (void)_cmd;
    return (self && self->priv) ? (id)self->priv : dust_nsstring_create("");
}

static id nspi_processInfo(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_process_info) {
        g_process_info = dust_objc_alloc(dust_objc_lookUpClass("NSProcessInfo"));
        g_process_info->retain_count = 0;
    }
    return g_process_info;
}
static uintptr_t nspi_processorCount(id self, SEL _cmd) { (void)self; (void)_cmd; return 3; }
static uint64_t nspi_physicalMemory(id self, SEL _cmd) { (void)self; (void)_cmd; return 512ULL * 1024ULL * 1024ULL; }

static id nsarp_init(id self, SEL _cmd) {
    (void)_cmd;
    if (self) self->priv = dust_objc_autoreleasePoolPush();
    return self;
}
static void nsarp_drain(id self, SEL _cmd) {
    (void)_cmd;
    if (self && self->priv) {
        dust_objc_autoreleasePoolPop(self->priv);
        self->priv = NULL;
    }
}

/* --------------------------------------------------------------------------
 * Register all Foundation classes & methods
 * -------------------------------------------------------------------------- */
static id g_nsnull_singleton = nil;
static id nsnull_null(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    if (!g_nsnull_singleton) {
        Class cls = dust_objc_lookUpClass("NSNull");
        g_nsnull_singleton = cls ? dust_objc_alloc(cls) : nil;
        if (g_nsnull_singleton) g_nsnull_singleton->retain_count = 0x70000000;
    }
    return g_nsnull_singleton;
}

static void init_foundation_constants(void);

void dust_foundation_register_classes(void) {
    Class cNSObject = dust_objc_lookUpClass("NSObject");
    Class cNSNull = dust_objc_lookUpClass("NSNull");
    Class cNSString = dust_objc_lookUpClass("NSString");
    Class cNSMutableString = dust_objc_lookUpClass("NSMutableString");
    Class cNSArray = dust_objc_lookUpClass("NSArray");
    Class cNSMutableArray = dust_objc_lookUpClass("NSMutableArray");
    Class cNSDictionary = dust_objc_lookUpClass("NSDictionary");
    Class cNSMutableDictionary = dust_objc_lookUpClass("NSMutableDictionary");
    Class cNSData = dust_objc_lookUpClass("NSData");
    Class cNSNumber = dust_objc_lookUpClass("NSNumber");
    Class cNSBundle = dust_objc_lookUpClass("NSBundle");
    Class cNSFileManager = dust_objc_lookUpClass("NSFileManager");
    Class cNSLocale = dust_objc_lookUpClass("NSLocale");
    Class cNSTimeZone = dust_objc_lookUpClass("NSTimeZone");
    Class cNSNotificationCenter = dust_objc_lookUpClass("NSNotificationCenter");
    Class cNSNotification = dust_objc_lookUpClass("NSNotification");
    Class cNSUserDefaults = dust_objc_lookUpClass("NSUserDefaults");
    Class cNSThread = dust_objc_lookUpClass("NSThread");
    Class cNSRunLoop = dust_objc_lookUpClass("NSRunLoop");
    Class cNSURL = dust_objc_lookUpClass("NSURL");
    Class cNSProcessInfo = dust_objc_lookUpClass("NSProcessInfo");
    Class cNSAutoreleasePool = dust_objc_lookUpClass("NSAutoreleasePool");

    /* Wire ___CFConstantStringClassReference to inherit from NSString */
    g_cfconst_class.superclass = cNSString;
    g_cfconst_meta.superclass = cNSString ? cNSString->isa : NULL;
    g_cfconst_meta.isa = cNSObject ? cNSObject->isa : NULL;

    /* NSNull */
    if (cNSNull) {
        dust_objc_add_class_method(cNSNull, "null", (void *)nsnull_null, "@@:");
    }

    /* NSObject */
    dust_objc_add_class_method(cNSObject, "alloc", (void *)nsobj_alloc, "@@:");
    dust_objc_add_class_method(cNSObject, "allocWithZone:", (void *)nsobj_allocWithZone, "@@:^v");
    dust_objc_add_class_method(cNSObject, "new", (void *)nsobj_new, "@@:");
    dust_objc_add_class_method(cNSObject, "class", (void *)nsobj_class, "#@:");
    dust_objc_add_class_method(cNSObject, "superclass", (void *)nsobj_superclass, "#@:");
    dust_objc_add_class_method(cNSObject, "respondsToSelector:", (void *)nsobj_respondsToSelector, "c@::");
    dust_objc_add_class_method(cNSObject, "instancesRespondToSelector:", (void *)nsobj_respondsToSelector, "c@::");

    dust_objc_add_method(cNSObject, "init", (void *)nsobj_init, "@@:");
    dust_objc_add_method(cNSObject, "retain", (void *)nsobj_retain, "@@:");
    dust_objc_add_method(cNSObject, "release", (void *)nsobj_release, "v@:");
    dust_objc_add_method(cNSObject, "autorelease", (void *)nsobj_autorelease, "@@:");
    dust_objc_add_method(cNSObject, "dealloc", (void *)nsobj_dealloc, "v@:");
    dust_objc_add_method(cNSObject, "class", (void *)nsobj_class, "#@:");
    dust_objc_add_method(cNSObject, "superclass", (void *)nsobj_superclass, "#@:");
    dust_objc_add_method(cNSObject, "isKindOfClass:", (void *)nsobj_isKindOfClass, "c@:#");
    dust_objc_add_method(cNSObject, "isMemberOfClass:", (void *)nsobj_isMemberOfClass, "c@:#");
    dust_objc_add_method(cNSObject, "respondsToSelector:", (void *)nsobj_respondsToSelector, "c@::");
    dust_objc_add_method(cNSObject, "conformsToProtocol:", (void *)nsobj_conformsToProtocol, "c@:@");
    dust_objc_add_method(cNSObject, "isEqual:", (void *)nsobj_isEqual, "c@:@");
    dust_objc_add_method(cNSObject, "hash", (void *)nsobj_hash, "I@:");
    dust_objc_add_method(cNSObject, "self", (void *)nsobj_self, "@@:");
    dust_objc_add_method(cNSObject, "copy", (void *)nsobj_copy, "@@:");
    dust_objc_add_method(cNSObject, "mutableCopy", (void *)nsobj_copy, "@@:");
    dust_objc_add_method(cNSObject, "retainCount", (void *)nsobj_retainCount, "I@:");
    dust_objc_add_method(cNSObject, "description", (void *)nsobj_description, "@@:");
    dust_objc_add_method(cNSObject, "performSelector:", (void *)nsobj_performSelector, "@@::");
    dust_objc_add_method(cNSObject, "performSelector:withObject:", (void *)nsobj_performSelectorWithObject, "@@::@");
    dust_objc_add_method(cNSObject, "performSelectorOnMainThread:withObject:waitUntilDone:", (void *)nsobj_performSelectorOnMainThread, "v@::@c");

    /* NSString / NSMutableString */
    dust_objc_add_class_method(cNSString, "string", (void *)nsstr_string, "@@:");
    dust_objc_add_class_method(cNSString, "stringWithFormat:", (void *)nsstr_stringWithFormat, "@@:@");
    dust_objc_add_class_method(cNSString, "stringWithUTF8String:", (void *)nsstr_stringWithUTF8String, "@@:*");
    dust_objc_add_class_method(cNSString, "stringWithCString:encoding:", (void *)nsstr_stringWithUTF8String, "@@:*I");
    dust_objc_add_method(cNSString, "initWithUTF8String:", (void *)nsstr_initWithUTF8String, "@@:*");
    dust_objc_add_method(cNSString, "initWithCharacters:length:", (void *)nsstr_initWithCharactersLength, "@@:^SI");
    dust_objc_add_method(cNSString, "initWithCharactersNoCopy:length:freeWhenDone:", (void *)nsstr_initWithCharactersNoCopy, "@@:^SIc");
    dust_objc_add_method(cNSString, "getCharacters:", (void *)nsstr_getCharacters, "v@:^S");
    dust_objc_add_method(cNSString, "getCharacters:range:", (void *)nsstr_getCharactersRange, "v@:^S{_NSRange=II}");
    dust_objc_add_method(cNSString, "initWithFormat:arguments:", (void *)nsstr_initWithFormatArguments, "@@:@*");
    dust_objc_add_method(cNSString, "initWithBytes:length:encoding:", (void *)nsstr_initWithBytesLengthEncoding, "@@:^vII");
    dust_objc_add_method(cNSString, "UTF8String", (void *)nsstr_UTF8String, "*@:");
    dust_objc_add_method(cNSString, "cStringUsingEncoding:", (void *)nsstr_cStringUsingEncoding, "*@:I");
    dust_objc_add_method(cNSString, "fileSystemRepresentation", (void *)nsstr_UTF8String, "*@:");
    dust_objc_add_method(cNSString, "length", (void *)nsstr_length, "I@:");
    dust_objc_add_method(cNSString, "characterAtIndex:", (void *)nsstr_characterAtIndex, "S@:I");
    dust_objc_add_method(cNSString, "stringByAppendingPathComponent:", (void *)nsstr_stringByAppendingPathComponent, "@@:@");
    dust_objc_add_method(cNSString, "stringByAppendingString:", (void *)nsstr_stringByAppendingString, "@@:@");
    dust_objc_add_method(cNSString, "isEqualToString:", (void *)nsstr_isEqualToString, "c@:@");
    dust_objc_add_method(cNSString, "isEqual:", (void *)nsstr_isEqualToString, "c@:@");
    dust_objc_add_method(cNSString, "description", (void *)nsstr_description, "@@:");
    dust_objc_add_method(cNSString, "dealloc", (void *)nsstr_dealloc, "v@:");
    dust_objc_add_method(cNSMutableString, "appendString:", (void *)nsmstr_appendString, "v@:@");
    dust_objc_add_method(cNSMutableString, "appendFormat:", (void *)nsmstr_appendFormat, "v@:@");

    /* NSArray / NSMutableArray */
    dust_objc_add_class_method(cNSArray, "array", (void *)nsarr_array, "@@:");
    dust_objc_add_class_method(cNSArray, "arrayWithObject:", (void *)nsarr_arrayWithObject, "@@:@");
    dust_objc_add_class_method(cNSArray, "arrayWithObjects:count:", (void *)nsarr_arrayWithObjectsCount, "@@:^@I");
    dust_objc_add_method(cNSArray, "count", (void *)nsarr_count, "I@:");
    dust_objc_add_method(cNSArray, "objectAtIndex:", (void *)nsarr_objectAtIndex, "@@:I");
    dust_objc_add_method(cNSArray, "firstObject", (void *)nsarr_firstObject, "@@:");
    dust_objc_add_method(cNSArray, "lastObject", (void *)nsarr_lastObject, "@@:");
    dust_objc_add_method(cNSArray, "dealloc", (void *)nsarr_dealloc, "v@:");
    dust_objc_add_method(cNSMutableArray, "addObject:", (void *)nsarr_addObject, "v@:@");

    /* NSDictionary / NSMutableDictionary */
    dust_objc_add_class_method(cNSDictionary, "dictionary", (void *)nsdict_dictionary, "@@:");
    dust_objc_add_class_method(cNSDictionary, "dictionaryWithObjects:forKeys:", (void *)nsdict_dictionaryWithObjectsForKeys, "@@:@@");
    dust_objc_add_method(cNSDictionary, "objectForKey:", (void *)nsdict_objectForKey, "@@:@");
    dust_objc_add_method(cNSDictionary, "valueForKey:", (void *)nsdict_objectForKey, "@@:@");
    dust_objc_add_method(cNSDictionary, "count", (void *)nsdict_count, "I@:");
    dust_objc_add_method(cNSDictionary, "dealloc", (void *)nsdict_dealloc, "v@:");
    dust_objc_add_method(cNSMutableDictionary, "setObject:forKey:", (void *)nsdict_setObjectForKey, "v@:@@");

    /* NSData / NSMutableData / NSNumber */
    Class cNSMutableData = dust_objc_lookUpClass("NSMutableData");
    dust_objc_add_class_method(cNSData, "dataWithBytes:length:", (void *)nsdata_dataWithBytesLength, "@@:^vI");
    dust_objc_add_class_method(cNSData, "data", (void *)nsmdata_dataWithCapacity, "@@:");
    dust_objc_add_method(cNSData, "bytes", (void *)nsdata_bytes, "^v@:");
    dust_objc_add_method(cNSData, "length", (void *)nsdata_length, "I@:");
    dust_objc_add_method(cNSData, "dealloc", (void *)nsdata_dealloc, "v@:");
    dust_objc_add_class_method(cNSMutableData, "dataWithCapacity:", (void *)nsmdata_dataWithCapacity, "@@:I");
    dust_objc_add_class_method(cNSMutableData, "dataWithLength:", (void *)nsmdata_dataWithCapacity, "@@:I");
    dust_objc_add_method(cNSMutableData, "initWithCapacity:", (void *)nsmdata_initWithCapacity, "@@:I");
    dust_objc_add_method(cNSMutableData, "appendBytes:length:", (void *)nsmdata_appendBytesLength, "v@:^vI");
    dust_objc_add_method(cNSMutableData, "appendData:", (void *)nsmdata_appendData, "v@:@");
    dust_objc_add_method(cNSMutableData, "mutableBytes", (void *)nsmdata_mutableBytes, "^v@:");
    dust_objc_add_method(cNSMutableData, "setLength:", (void *)nsmdata_setLength, "v@:I");
    dust_objc_add_class_method(cNSNumber, "numberWithInt:", (void *)nsnum_numberWithInt, "@@:i");
    dust_objc_add_class_method(cNSNumber, "numberWithInteger:", (void *)nsnum_numberWithInt, "@@:i");
    dust_objc_add_class_method(cNSNumber, "numberWithBool:", (void *)nsnum_numberWithBool, "@@:c");
    dust_objc_add_class_method(cNSNumber, "numberWithFloat:", (void *)nsnum_numberWithFloat, "@@:f");
    dust_objc_add_class_method(cNSNumber, "numberWithDouble:", (void *)nsnum_numberWithDouble, "@@:d");
    dust_objc_add_method(cNSNumber, "intValue", (void *)nsnum_intValue, "i@:");
    dust_objc_add_method(cNSNumber, "integerValue", (void *)nsnum_intValue, "i@:");
    dust_objc_add_method(cNSNumber, "boolValue", (void *)nsnum_boolValue, "c@:");
    dust_objc_add_method(cNSNumber, "floatValue", (void *)nsnum_floatValue, "f@:");
    dust_objc_add_method(cNSNumber, "doubleValue", (void *)nsnum_doubleValue, "d@:");

    /* NSBundle / NSFileManager / NSLocale / NSTimeZone */
    dust_objc_add_class_method(cNSBundle, "mainBundle", (void *)nsbundle_mainBundle, "@@:");
    dust_objc_add_method(cNSBundle, "bundlePath", (void *)nsbundle_bundlePath, "@@:");
    dust_objc_add_method(cNSBundle, "resourcePath", (void *)nsbundle_resourcePath, "@@:");
    dust_objc_add_method(cNSBundle, "bundleIdentifier", (void *)nsbundle_bundleIdentifier, "@@:");
    dust_objc_add_method(cNSBundle, "pathForResource:ofType:", (void *)nsbundle_pathForResourceOfType, "@@:@@");
    dust_objc_add_method(cNSBundle, "infoDictionary", (void *)nsbundle_infoDictionary, "@@:");
    dust_objc_add_method(cNSBundle, "objectForInfoDictionaryKey:", (void *)nsbundle_objectForInfoDictionaryKey, "@@:@");

    dust_objc_add_class_method(cNSFileManager, "defaultManager", (void *)nsfm_defaultManager, "@@:");
    dust_objc_add_method(cNSFileManager, "fileExistsAtPath:", (void *)nsfm_fileExistsAtPath, "c@:@");
    dust_objc_add_method(cNSFileManager, "fileExistsAtPath:isDirectory:", (void *)nsfm_fileExistsAtPathIsDir, "c@:@^c");
    dust_objc_add_method(cNSFileManager, "URLsForDirectory:inDomains:", (void *)nsfm_URLsForDirectoryInDomains, "@@:II");

    dust_objc_add_class_method(cNSLocale, "currentLocale", (void *)nslocale_currentLocale, "@@:");
    dust_objc_add_class_method(cNSLocale, "autoupdatingCurrentLocale", (void *)nslocale_currentLocale, "@@:");
    dust_objc_add_class_method(cNSLocale, "preferredLanguages", (void *)nslocale_preferredLanguages, "@@:");
    dust_objc_add_method(cNSLocale, "localeIdentifier", (void *)nslocale_localeIdentifier, "@@:");
    dust_objc_add_method(cNSLocale, "objectForKey:", (void *)nslocale_objectForKey, "@@:@");

    dust_objc_add_class_method(cNSTimeZone, "localTimeZone", (void *)nstz_localTimeZone, "@@:");
    dust_objc_add_class_method(cNSTimeZone, "systemTimeZone", (void *)nstz_localTimeZone, "@@:");
    dust_objc_add_class_method(cNSTimeZone, "defaultTimeZone", (void *)nstz_localTimeZone, "@@:");
    dust_objc_add_method(cNSTimeZone, "name", (void *)nstz_name, "@@:");
    dust_objc_add_method(cNSTimeZone, "secondsFromGMT", (void *)nstz_secondsFromGMT, "i@:");

    /* NSNotificationCenter / NSNotification */
    dust_objc_add_class_method(cNSNotificationCenter, "defaultCenter", (void *)nsnc_defaultCenter, "@@:");
    dust_objc_add_method(cNSNotificationCenter, "addObserver:selector:name:object:", (void *)nsnc_addObserver, "v@:@:@@");
    dust_objc_add_method(cNSNotificationCenter, "removeObserver:", (void *)nsnc_removeObserver, "v@:@");
    dust_objc_add_method(cNSNotificationCenter, "removeObserver:name:object:", (void *)nsnc_removeObserver, "v@:@@@");
    dust_objc_add_method(cNSNotificationCenter, "postNotificationName:object:", (void *)nsnc_postNotificationName, "v@:@@");
    dust_objc_add_method(cNSNotification, "name", (void *)nsnotif_name, "@@:");
    dust_objc_add_method(cNSNotification, "object", (void *)nsnotif_object, "@@:");
    dust_objc_add_method(cNSNotification, "userInfo", (void *)nsnotif_userInfo, "@@:");

    /* NSUserDefaults / NSThread / NSRunLoop / NSURL / NSProcessInfo / NSAutoreleasePool */
    dust_objc_add_class_method(cNSUserDefaults, "standardUserDefaults", (void *)nsud_standardUserDefaults, "@@:");
    dust_objc_add_method(cNSUserDefaults, "objectForKey:", (void *)nsud_objectForKey, "@@:@");
    dust_objc_add_method(cNSUserDefaults, "setObject:forKey:", (void *)nsud_setObjectForKey, "v@:@@");
    dust_objc_add_method(cNSUserDefaults, "synchronize", (void *)nsud_synchronize, "c@:");

    dust_objc_add_class_method(cNSThread, "currentThread", (void *)nsthread_currentThread, "@@:");
    dust_objc_add_class_method(cNSThread, "mainThread", (void *)nsthread_currentThread, "@@:");
    dust_objc_add_class_method(cNSThread, "isMainThread", (void *)nsthread_isMainThread, "c@:");
    dust_objc_add_class_method(cNSThread, "isMultiThreaded", (void *)nsthread_isMultiThreaded, "c@:");
    dust_objc_add_class_method(cNSThread, "detachNewThreadSelector:toTarget:withObject:", (void *)nsthread_detachNewThreadSelector, "v@::@@");
    dust_objc_add_method(cNSThread, "isMainThread", (void *)nsthread_isMainThread, "c@:");
    dust_objc_add_method(cNSThread, "threadDictionary", (void *)nsthread_threadDictionary, "@@:");

    dust_objc_add_class_method(cNSRunLoop, "currentRunLoop", (void *)nsrunloop_currentRunLoop, "@@:");
    dust_objc_add_class_method(cNSRunLoop, "mainRunLoop", (void *)nsrunloop_currentRunLoop, "@@:");

    dust_objc_add_class_method(cNSURL, "fileURLWithPath:", (void *)nsurl_fileURLWithPath, "@@:@");
    dust_objc_add_class_method(cNSURL, "fileURLWithPath:isDirectory:", (void *)nsurl_fileURLWithPathIsDir, "@@:@c");
    dust_objc_add_class_method(cNSURL, "URLWithString:", (void *)nsurl_fileURLWithPath, "@@:@");
    dust_objc_add_method(cNSURL, "initFileURLWithPath:", (void *)nsurl_initFileURLWithPath, "@@:@");
    dust_objc_add_method(cNSURL, "initFileURLWithPath:isDirectory:", (void *)nsurl_initFileURLWithPathIsDir, "@@:@c");
    dust_objc_add_method(cNSURL, "initWithString:", (void *)nsurl_initFileURLWithPath, "@@:@");
    dust_objc_add_method(cNSURL, "path", (void *)nsurl_path, "@@:");
    dust_objc_add_method(cNSURL, "absoluteString", (void *)nsurl_path, "@@:");

    dust_objc_add_class_method(cNSProcessInfo, "processInfo", (void *)nspi_processInfo, "@@:");
    dust_objc_add_method(cNSProcessInfo, "processorCount", (void *)nspi_processorCount, "I@:");
    dust_objc_add_method(cNSProcessInfo, "activeProcessorCount", (void *)nspi_processorCount, "I@:");
    dust_objc_add_method(cNSProcessInfo, "physicalMemory", (void *)nspi_physicalMemory, "Q@:");

    dust_objc_add_method(cNSAutoreleasePool, "init", (void *)nsarp_init, "@@:");
    dust_objc_add_method(cNSAutoreleasePool, "drain", (void *)nsarp_drain, "v@:");
    dust_objc_add_method(cNSAutoreleasePool, "release", (void *)nsarp_drain, "v@:");

    init_foundation_constants();
}

/* --------------------------------------------------------------------------
 * CoreFoundation & Foundation C functions
 * -------------------------------------------------------------------------- */
typedef void *CFTypeRef;
typedef id    CFStringRef;
typedef id    CFDataRef;
typedef id    CFArrayRef;
typedef id    CFDictionaryRef;
typedef id    CFNumberRef;
typedef id    CFLocaleRef;
typedef id    CFURLRef;
typedef id    CFBundleRef;
typedef void *CFAllocatorRef;
typedef void *CFRunLoopRef;
typedef int32_t CFIndex;

typedef struct {
    CFIndex location;
    CFIndex length;
} CFRange;

static void *g_kCFAllocatorDefault = NULL;
static void *g_kCFAllocatorNull = (void *)1;
static struct dust_objc_object g_cf_bool_true  = { .isa = NULL, .retain_count = 0x70000000, .priv = (void *)1 };
static struct dust_objc_object g_cf_bool_false = { .isa = NULL, .retain_count = 0x70000000, .priv = (void *)0 };
static void *g_kCFBooleanTrue  = &g_cf_bool_true;
static void *g_kCFBooleanFalse = &g_cf_bool_false;
static id g_kCFRunLoopDefaultMode = nil;
static id g_kCFRunLoopCommonModes = nil;
static id g_NSDefaultRunLoopMode  = nil;
static id g_NSRunLoopCommonModes  = nil;
static id g_kCFHTTPVersion1_1     = nil;
static id g_kCFLocaleCountryCode  = nil;
static id g_kCFLocaleLanguageCode = nil;
static id g_kCFLocaleScriptCode   = nil;
static void *g_kCFTypeArrayCallBacks[5];
static void *g_kCFTypeDictionaryKeyCallBacks[6];
static void *g_kCFTypeDictionaryValueCallBacks[5];

static id make_immortal_cfstr(const char *s) {
    id obj = dust_nsstring_create(s);
    if (obj) obj->retain_count = 0x70000000;
    return obj;
}

static void init_foundation_constants(void) {
    Class cNSNumber = dust_objc_lookUpClass("NSNumber");
    g_cf_bool_true.isa  = cNSNumber;
    g_cf_bool_false.isa = cNSNumber;
    g_kCFRunLoopDefaultMode = make_immortal_cfstr("kCFRunLoopDefaultMode");
    g_kCFRunLoopCommonModes = make_immortal_cfstr("kCFRunLoopCommonModes");
    g_NSDefaultRunLoopMode  = make_immortal_cfstr("NSDefaultRunLoopMode");
    g_NSRunLoopCommonModes  = make_immortal_cfstr("NSRunLoopCommonModes");
    g_kCFHTTPVersion1_1     = make_immortal_cfstr("HTTP/1.1");
    g_kCFLocaleCountryCode  = make_immortal_cfstr("kCFLocaleCountryCode");
    g_kCFLocaleLanguageCode = make_immortal_cfstr("kCFLocaleLanguageCode");
    g_kCFLocaleScriptCode   = make_immortal_cfstr("kCFLocaleScriptCode");
}

static CFTypeRef shim_CFRetain(CFTypeRef cf) { return dust_objc_retain((id)cf); }
static void      shim_CFRelease(CFTypeRef cf) { dust_objc_release((id)cf); }
static uintptr_t shim_CFGetTypeID(CFTypeRef cf) { return cf ? (uintptr_t)((id)cf)->isa : 0; }
static uint8_t   shim_CFEqual(CFTypeRef a, CFTypeRef b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    return strcmp(dust_nsstring_utf8((id)a), dust_nsstring_utf8((id)b)) == 0 ? 1 : 0;
}
static uintptr_t shim_CFHash(CFTypeRef cf) { return (uintptr_t)cf; }
static CFAllocatorRef shim_CFAllocatorGetDefault(void) { return g_kCFAllocatorDefault; }

static CFStringRef shim_CFStringCreateWithCString(CFAllocatorRef alloc, const char *cStr, uint32_t enc) {
    (void)alloc; (void)enc;
    return dust_nsstring_create(cStr);
}
static CFStringRef shim_CFStringCreateWithCharacters(CFAllocatorRef alloc, const uint16_t *chars, CFIndex numChars);
static CFStringRef shim_CFStringCreateWithBytes(CFAllocatorRef alloc, const uint8_t *bytes, CFIndex numBytes, uint32_t enc, uint8_t isExt) {
    (void)alloc; (void)isExt;
    if (bytes && numBytes >= 2 &&
        (enc == 0x0100u /* kCFStringEncodingUTF16 */ ||
         enc == 0x14000100u /* kCFStringEncodingUTF16LE */ ||
         enc == 10u)) {
        return shim_CFStringCreateWithCharacters(alloc, (const uint16_t *)bytes, numBytes / 2);
    }
    return dust_nsstring_create_len((const char *)bytes, numBytes > 0 ? (size_t)numBytes : 0);
}
static CFStringRef shim_CFStringCreateWithCharacters(CFAllocatorRef alloc, const uint16_t *chars, CFIndex numChars) {
    (void)alloc;
    if (!chars || numChars <= 0) return dust_nsstring_create("");
    char *buf = (char *)malloc((size_t)numChars + 1);
    if (!buf) return dust_nsstring_create("");
    for (CFIndex i = 0; i < numChars; i++) buf[i] = (chars[i] < 128) ? (char)chars[i] : '?';
    buf[numChars] = '\0';
    id s = dust_nsstring_create_len(buf, (size_t)numChars);
    free(buf);
    return s;
}
static CFStringRef shim_CFStringCreateCopy(CFAllocatorRef alloc, CFStringRef str) {
    (void)alloc;
    return dust_nsstring_create(dust_nsstring_utf8(str));
}
static CFIndex shim_CFStringGetLength(CFStringRef str) {
    return (CFIndex)dust_nsstring_length(str);
}
static const char *shim_CFStringGetCStringPtr(CFStringRef str, uint32_t enc) {
    (void)enc;
    return dust_nsstring_utf8(str);
}
static uint8_t shim_CFStringGetCString(CFStringRef str, char *buffer, CFIndex bufferSize, uint32_t enc) {
    (void)enc;
    if (!buffer || bufferSize <= 0) return 0;
    const char *s = dust_nsstring_utf8(str);
    size_t len = strlen(s);
    if ((CFIndex)(len + 1) > bufferSize) {
        memcpy(buffer, s, (size_t)(bufferSize - 1));
        buffer[bufferSize - 1] = '\0';
        return 0;
    }
    memcpy(buffer, s, len + 1);
    return 1;
}
static void shim_CFStringGetCharacters(CFStringRef str, CFRange range, uint16_t *buffer) {
    if (!buffer || range.length <= 0) return;
    const char *s = dust_nsstring_utf8(str);
    size_t slen = strlen(s);
    for (CFIndex i = 0; i < range.length; i++) {
        CFIndex idx = range.location + i;
        buffer[i] = (idx >= 0 && (size_t)idx < slen) ? (uint16_t)(unsigned char)s[idx] : 0;
    }
}
static CFIndex shim_CFStringGetBytes(CFStringRef str, CFRange range, uint32_t enc, uint8_t lossByte, uint8_t isExt, uint8_t *buffer, CFIndex maxBufLen, CFIndex *usedBufLen) {
    (void)enc; (void)lossByte; (void)isExt;
    const char *s = dust_nsstring_utf8(str);
    size_t slen = strlen(s);
    if (range.location < 0 || (size_t)range.location >= slen) {
        if (usedBufLen) *usedBufLen = 0;
        return 0;
    }
    size_t avail = slen - (size_t)range.location;
    size_t n = (size_t)range.length < avail ? (size_t)range.length : avail;
    if (buffer && maxBufLen > 0) {
        if (n > (size_t)maxBufLen) n = (size_t)maxBufLen;
        memcpy(buffer, s + range.location, n);
    }
    if (usedBufLen) *usedBufLen = (CFIndex)n;
    return (CFIndex)n;
}
static CFIndex shim_CFStringGetMaximumSizeForEncoding(CFIndex length, uint32_t enc) {
    (void)enc;
    return length * 4 + 1;
}
static int32_t shim_CFStringCompare(CFStringRef a, CFStringRef b, uint32_t opts) {
    (void)opts;
    int r = strcmp(dust_nsstring_utf8(a), dust_nsstring_utf8(b));
    return r < 0 ? -1 : (r > 0 ? 1 : 0);
}

static const uint16_t *shim_CFStringGetCharactersPtr(CFStringRef str) {
    (void)str;
    return NULL; /* Caller falls back to CFStringGetCharacters() per CF contract */
}
static CFURLRef shim_CFURLCreateWithString(CFAllocatorRef alloc, CFStringRef urlStr, CFURLRef baseURL) {
    (void)alloc; (void)baseURL;
    return nsurl_fileURLWithPath(nil, NULL, urlStr);
}
static CFDictionaryRef shim_CFDictionaryCreateMutableCopy(CFAllocatorRef alloc, CFIndex cap, CFDictionaryRef src) {
    (void)alloc; (void)cap;
    id dst = dust_nsdict_create();
    if (src && src->priv) {
        dust_dict_priv_t *p = (dust_dict_priv_t *)src->priv;
        for (size_t i = 0; i < p->count; i++) {
            dust_nsdict_set(dst, p->keys[i], p->vals[i]);
        }
    }
    return dst;
}
static void shim_CFDictionaryRemoveValue(CFDictionaryRef d, const void *key) {
    if (!d || !d->priv || !key) return;
    const char *k = dust_nsstring_utf8((id)key);
    dust_dict_priv_t *p = (dust_dict_priv_t *)d->priv;
    for (size_t i = 0; i < p->count; i++) {
        if (strcmp(p->keys[i], k) == 0) {
            free(p->keys[i]);
            dust_objc_release(p->vals[i]);
            p->keys[i] = p->keys[p->count - 1];
            p->vals[i] = p->vals[p->count - 1];
            p->count--;
            return;
        }
    }
}
static void shim_NSSetUncaughtExceptionHandler(void *handler) {
    (void)handler;
}

static CFDataRef shim_CFDataCreate(CFAllocatorRef alloc, const uint8_t *bytes, CFIndex len) {
    (void)alloc;
    return dust_nsdata_create(bytes, len > 0 ? (size_t)len : 0);
}
static const uint8_t *shim_CFDataGetBytePtr(CFDataRef d) { return (const uint8_t *)dust_nsdata_bytes(d); }
static CFIndex shim_CFDataGetLength(CFDataRef d) { return (CFIndex)dust_nsdata_length(d); }

static CFArrayRef shim_CFArrayCreate(CFAllocatorRef alloc, const void **values, CFIndex numValues, const void *cbs) {
    (void)alloc; (void)cbs;
    return dust_nsarray_create((id *)values, numValues > 0 ? (size_t)numValues : 0);
}
static CFArrayRef shim_CFArrayCreateMutable(CFAllocatorRef alloc, CFIndex cap, const void *cbs) {
    (void)alloc; (void)cap; (void)cbs;
    return dust_nsarray_create(NULL, 0);
}
static CFIndex shim_CFArrayGetCount(CFArrayRef arr) { return (CFIndex)dust_nsarray_count(arr); }
static const void *shim_CFArrayGetValueAtIndex(CFArrayRef arr, CFIndex idx) {
    return (const void *)dust_nsarray_object_at(arr, idx >= 0 ? (size_t)idx : 0);
}
static void shim_CFArrayAppendValue(CFArrayRef arr, const void *val) {
    dust_nsarray_add(arr, (id)val);
}

static CFDictionaryRef shim_CFDictionaryCreate(CFAllocatorRef alloc, const void **keys, const void **values, CFIndex numValues, const void *kcb, const void *vcb) {
    (void)alloc; (void)kcb; (void)vcb;
    id d = dust_nsdict_create();
    for (CFIndex i = 0; i < numValues; i++) {
        dust_nsdict_set(d, dust_nsstring_utf8((id)keys[i]), (id)values[i]);
    }
    return d;
}
static CFDictionaryRef shim_CFDictionaryCreateMutable(CFAllocatorRef alloc, CFIndex cap, const void *kcb, const void *vcb) {
    (void)alloc; (void)cap; (void)kcb; (void)vcb;
    return dust_nsdict_create();
}
static CFIndex shim_CFDictionaryGetCount(CFDictionaryRef d) {
    return (CFIndex)nsdict_count(d, NULL);
}
static const void *shim_CFDictionaryGetValue(CFDictionaryRef d, const void *key) {
    return (const void *)dust_nsdict_get(d, dust_nsstring_utf8((id)key));
}
static void shim_CFDictionarySetValue(CFDictionaryRef d, const void *key, const void *val) {
    dust_nsdict_set(d, dust_nsstring_utf8((id)key), (id)val);
}

static CFNumberRef shim_CFNumberCreate(CFAllocatorRef alloc, int type, const void *valuePtr) {
    (void)alloc;
    if (!valuePtr) return dust_nsnumber_int(0);
    if (type == 5 || type == 12) return dust_nsnumber_double(*(const float *)valuePtr);
    if (type == 6 || type == 13) return dust_nsnumber_double(*(const double *)valuePtr);
    if (type == 4 || type == 11) return dust_nsnumber_int(*(const int64_t *)valuePtr);
    return dust_nsnumber_int(*(const int32_t *)valuePtr);
}
static uint8_t shim_CFNumberGetValue(CFNumberRef num, int type, void *valuePtr) {
    if (!valuePtr) return 0;
    if (type == 5 || type == 12) *(float *)valuePtr = (float)dust_nsnumber_as_double(num);
    else if (type == 6 || type == 13) *(double *)valuePtr = dust_nsnumber_as_double(num);
    else if (type == 4 || type == 11) *(int64_t *)valuePtr = dust_nsnumber_as_int(num);
    else *(int32_t *)valuePtr = (int32_t)dust_nsnumber_as_int(num);
    return 1;
}
static uint8_t shim_CFBooleanGetValue(CFTypeRef b) {
    return (b == g_kCFBooleanTrue) ? 1 : 0;
}

static CFLocaleRef shim_CFLocaleCopyCurrent(void) { return nslocale_currentLocale(nil, NULL); }
static CFStringRef shim_CFLocaleGetIdentifier(CFLocaleRef loc) { (void)loc; return dust_nsstring_create("en_US"); }
static CFArrayRef  shim_CFLocaleCopyPreferredLanguages(void) { return nslocale_preferredLanguages(nil, NULL); }
static CFTypeRef   shim_CFLocaleGetValue(CFLocaleRef loc, CFStringRef key) { return nslocale_objectForKey(loc, NULL, key); }

static CFRunLoopRef shim_CFRunLoopGetCurrent(void) { return (CFRunLoopRef)nsrunloop_currentRunLoop(nil, NULL); }
static CFRunLoopRef shim_CFRunLoopGetMain(void) { return (CFRunLoopRef)nsrunloop_currentRunLoop(nil, NULL); }
static void shim_CFRunLoopRun(void) {}
static DUST_SOFTFP int32_t shim_CFRunLoopRunInMode(CFStringRef mode, double seconds, uint8_t retAfterSource) {
    (void)mode; (void)seconds; (void)retAfterSource;
    return 2; /* kCFRunLoopRunStopped */
}
static void shim_CFRunLoopStop(CFRunLoopRef rl) { (void)rl; }
static void shim_CFRunLoopWakeUp(CFRunLoopRef rl) { (void)rl; }
static void shim_CFRunLoopAddSource(CFRunLoopRef rl, void *src, CFStringRef mode) { (void)rl; (void)src; (void)mode; }
static void shim_CFRunLoopRemoveSource(CFRunLoopRef rl, void *src, CFStringRef mode) { (void)rl; (void)src; (void)mode; }
static void *shim_CFRunLoopSourceCreate(CFAllocatorRef alloc, CFIndex order, void *ctx) { (void)alloc; (void)order; (void)ctx; return calloc(1, 16); }
static void shim_CFRunLoopSourceSignal(void *src) { (void)src; }

static id shim_CFTimeZoneCopyDefault(void) { return nstz_localTimeZone(nil, NULL); }
static id shim_CFTimeZoneCopySystem(void) { return nstz_localTimeZone(nil, NULL); }
static CFStringRef shim_CFTimeZoneGetName(id tz) { (void)tz; return dust_nsstring_create("UTC"); }
static DUST_SOFTFP double shim_CFTimeZoneGetSecondsFromGMT(id tz, double at) { (void)tz; (void)at; return 0.0; }
static DUST_SOFTFP double shim_CFAbsoluteTimeGetCurrent(void) {
    /* Seconds since 2001-01-01 00:00:00 UTC (978307200 after Unix epoch) */
    time_t t = time(NULL);
    return (double)t - 978307200.0;
}

static CFBundleRef shim_CFBundleGetMainBundle(void) { return nsbundle_mainBundle(nil, NULL); }
static CFURLRef shim_CFBundleCopyBundleURL(CFBundleRef b) {
    (void)b;
    return nsurl_fileURLWithPath(nil, NULL, dust_nsstring_create(g_data_root));
}
static CFURLRef shim_CFBundleCopyResourcesDirectoryURL(CFBundleRef b) {
    (void)b;
    return nsurl_fileURLWithPath(nil, NULL, dust_nsstring_create(g_data_root));
}
static CFTypeRef shim_CFBundleGetValueForInfoDictionaryKey(CFBundleRef b, CFStringRef key) {
    return nsbundle_objectForInfoDictionaryKey(b, NULL, key);
}
static CFURLRef shim_CFURLCreateWithFileSystemPath(CFAllocatorRef alloc, CFStringRef filePath,
                                                   int pathStyle, uint8_t isDirectory) {
    (void)alloc; (void)pathStyle; (void)isDirectory;
    return nsurl_fileURLWithPath(nil, NULL, filePath);
}
static CFStringRef shim_CFURLGetString(CFURLRef url) {
    return nsurl_path(url, NULL);
}
static void *shim_NSDefaultMallocZone(void) {
    return (void *)0x1;
}

static CFStringRef shim_CFURLCopyFileSystemPath(CFURLRef url, int pathStyle) {
    (void)pathStyle;
    return nsurl_path(url, NULL);
}
static uint8_t shim_CFURLGetFileSystemRepresentation(CFURLRef url, uint8_t resolve, uint8_t *buf, CFIndex maxLen) {
    (void)resolve;
    return shim_CFStringGetCString(nsurl_path(url, NULL), (char *)buf, maxLen, 0);
}

/* Foundation C helpers */
static id shim_NSSearchPathForDirectoriesInDomains(uintptr_t dir, uintptr_t mask, BOOL expandTilde) {
    (void)dir; (void)mask; (void)expandTilde;
    id p = dust_nsstring_create(g_save_root);
    return dust_nsarray_create(&p, 1);
}

static id shim_NSTemporaryDirectory(void) {
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s/tmp", g_save_root);
    return dust_nsstring_create(tmp);
}

static void shim_NSLog(id fmt, ...) {
    if (!fmt) return;
    char buf[1536];
    va_list ap;
    va_start(ap, fmt);
    dust_objc_vformat(buf, sizeof(buf), dust_nsstring_utf8(fmt), ap);
    va_end(ap);
    DUST_LOGI("[NSLog] %s", buf);
}

static void shim_NSLogv(id fmt, va_list ap) {
    if (!fmt) return;
    char buf[1536];
    dust_objc_vformat(buf, sizeof(buf), dust_nsstring_utf8(fmt), ap);
    DUST_LOGI("[NSLog] %s", buf);
}

static void shim_xamarin_log(const uint16_t *utf16) {
    if (!utf16) return;
    char buf[1536];
    size_t k = 0;
    while (utf16[k] && k + 1 < sizeof(buf)) {
        uint16_t ch = utf16[k++];
        buf[k - 1] = (ch < 128) ? (char)ch : '?';
    }
    buf[k] = '\0';
    DUST_LOGI("[XAMARIN] %s", buf);
}

static char *shim_xamarin_GetFolderPath(int folder) {
    /* Mono P/Invoke marshals char* return as UTF-8 string and frees it */
    const char *path = (folder == 0x20 /* InternetCache */) ? "/tmp" : g_save_root;
    return strdup(path ? path : "/save");
}

/* Offline CFNetwork / SystemConfiguration stubs */
static void *shim_cfnet_stub_null(void) { return NULL; }
static int   shim_cfnet_stub_zero(void) { return 0; }
static void  shim_cfnet_stub_void(void) {}

static const dust_sym_t g_foundation_syms[] = {
    /* Constant string class reference */
    { "___CFConstantStringClassReference", (void *)&g_cfconst_class },

    /* CF Constants */
    { "_kCFAllocatorDefault",              (void *)&g_kCFAllocatorDefault },
    { "_kCFAllocatorNull",                 (void *)&g_kCFAllocatorNull },
    { "_kCFBooleanTrue",                   (void *)&g_kCFBooleanTrue },
    { "_kCFBooleanFalse",                  (void *)&g_kCFBooleanFalse },
    { "_kCFRunLoopDefaultMode",            (void *)&g_kCFRunLoopDefaultMode },
    { "_kCFRunLoopCommonModes",            (void *)&g_kCFRunLoopCommonModes },
    { "_NSDefaultRunLoopMode",             (void *)&g_NSDefaultRunLoopMode },
    { "_NSRunLoopCommonModes",             (void *)&g_NSRunLoopCommonModes },
    { "_kCFHTTPVersion1_1",                (void *)&g_kCFHTTPVersion1_1 },
    { "_kCFLocaleCountryCode",             (void *)&g_kCFLocaleCountryCode },
    { "_kCFLocaleLanguageCode",            (void *)&g_kCFLocaleLanguageCode },
    { "_kCFLocaleScriptCode",              (void *)&g_kCFLocaleScriptCode },
    { "_kCFTypeArrayCallBacks",            (void *)&g_kCFTypeArrayCallBacks },
    { "_kCFTypeDictionaryKeyCallBacks",    (void *)&g_kCFTypeDictionaryKeyCallBacks },
    { "_kCFTypeDictionaryValueCallBacks",  (void *)&g_kCFTypeDictionaryValueCallBacks },

    /* CoreFoundation core */
    { "_CFRetain",                         (void *)shim_CFRetain },
    { "_CFRelease",                        (void *)shim_CFRelease },
    { "_CFGetTypeID",                      (void *)shim_CFGetTypeID },
    { "_CFEqual",                          (void *)shim_CFEqual },
    { "_CFHash",                           (void *)shim_CFHash },
    { "_CFAllocatorGetDefault",            (void *)shim_CFAllocatorGetDefault },

    /* CFString */
    { "_CFStringCreateWithCString",        (void *)shim_CFStringCreateWithCString },
    { "_CFStringCreateWithBytes",          (void *)shim_CFStringCreateWithBytes },
    { "_CFStringCreateWithCharacters",     (void *)shim_CFStringCreateWithCharacters },
    { "_CFStringCreateCopy",               (void *)shim_CFStringCreateCopy },
    { "_CFStringGetLength",                (void *)shim_CFStringGetLength },
    { "_CFStringGetCStringPtr",            (void *)shim_CFStringGetCStringPtr },
    { "_CFStringGetCString",               (void *)shim_CFStringGetCString },
    { "_CFStringGetCharacters",            (void *)shim_CFStringGetCharacters },
    { "_CFStringGetCharactersPtr",         (void *)shim_CFStringGetCharactersPtr },
    { "_CFStringGetBytes",                 (void *)shim_CFStringGetBytes },
    { "_CFStringGetMaximumSizeForEncoding",(void *)shim_CFStringGetMaximumSizeForEncoding },
    { "_CFStringCompare",                  (void *)shim_CFStringCompare },

    /* CFData / CFArray / CFDictionary / CFNumber / CFBoolean */
    { "_CFDataCreate",                     (void *)shim_CFDataCreate },
    { "_CFDataGetBytePtr",                 (void *)shim_CFDataGetBytePtr },
    { "_CFDataGetLength",                  (void *)shim_CFDataGetLength },
    { "_CFArrayCreate",                    (void *)shim_CFArrayCreate },
    { "_CFArrayCreateMutable",             (void *)shim_CFArrayCreateMutable },
    { "_CFArrayGetCount",                  (void *)shim_CFArrayGetCount },
    { "_CFArrayGetValueAtIndex",           (void *)shim_CFArrayGetValueAtIndex },
    { "_CFArrayAppendValue",               (void *)shim_CFArrayAppendValue },
    { "_CFDictionaryCreate",               (void *)shim_CFDictionaryCreate },
    { "_CFDictionaryCreateMutable",        (void *)shim_CFDictionaryCreateMutable },
    { "_CFDictionaryCreateMutableCopy",    (void *)shim_CFDictionaryCreateMutableCopy },
    { "_CFDictionaryGetCount",             (void *)shim_CFDictionaryGetCount },
    { "_CFDictionaryGetValue",             (void *)shim_CFDictionaryGetValue },
    { "_CFDictionarySetValue",             (void *)shim_CFDictionarySetValue },
    { "_CFDictionaryRemoveValue",          (void *)shim_CFDictionaryRemoveValue },
    { "_CFNumberCreate",                   (void *)shim_CFNumberCreate },
    { "_CFNumberGetValue",                 (void *)shim_CFNumberGetValue },
    { "_CFBooleanGetValue",                (void *)shim_CFBooleanGetValue },

    /* CFLocale / CFRunLoop / CFTimeZone / CFBundle / CFURL */
    { "_CFLocaleCopyCurrent",              (void *)shim_CFLocaleCopyCurrent },
    { "_CFLocaleGetIdentifier",            (void *)shim_CFLocaleGetIdentifier },
    { "_CFLocaleCopyPreferredLanguages",   (void *)shim_CFLocaleCopyPreferredLanguages },
    { "_CFLocaleGetValue",                 (void *)shim_CFLocaleGetValue },
    { "_CFRunLoopGetCurrent",              (void *)shim_CFRunLoopGetCurrent },
    { "_CFRunLoopGetMain",                 (void *)shim_CFRunLoopGetMain },
    { "_CFRunLoopRun",                     (void *)shim_CFRunLoopRun },
    { "_CFRunLoopRunInMode",               (void *)shim_CFRunLoopRunInMode },
    { "_CFRunLoopStop",                    (void *)shim_CFRunLoopStop },
    { "_CFRunLoopWakeUp",                  (void *)shim_CFRunLoopWakeUp },
    { "_CFRunLoopAddSource",               (void *)shim_CFRunLoopAddSource },
    { "_CFRunLoopRemoveSource",            (void *)shim_CFRunLoopRemoveSource },
    { "_CFRunLoopSourceCreate",            (void *)shim_CFRunLoopSourceCreate },
    { "_CFRunLoopSourceSignal",            (void *)shim_CFRunLoopSourceSignal },
    { "_CFTimeZoneCopyDefault",            (void *)shim_CFTimeZoneCopyDefault },
    { "_CFTimeZoneCopySystem",             (void *)shim_CFTimeZoneCopySystem },
    { "_CFTimeZoneGetName",                (void *)shim_CFTimeZoneGetName },
    { "_CFTimeZoneGetSecondsFromGMT",      (void *)shim_CFTimeZoneGetSecondsFromGMT },
    { "_CFAbsoluteTimeGetCurrent",         (void *)shim_CFAbsoluteTimeGetCurrent },
    { "_CFBundleGetMainBundle",            (void *)shim_CFBundleGetMainBundle },
    { "_CFBundleCopyBundleURL",            (void *)shim_CFBundleCopyBundleURL },
    { "_CFBundleCopyResourcesDirectoryURL",(void *)shim_CFBundleCopyResourcesDirectoryURL },
    { "_CFBundleGetValueForInfoDictionaryKey", (void *)shim_CFBundleGetValueForInfoDictionaryKey },
    { "_CFURLCopyFileSystemPath",          (void *)shim_CFURLCopyFileSystemPath },
    { "_CFURLCreateWithFileSystemPath",    (void *)shim_CFURLCreateWithFileSystemPath },
    { "_CFURLGetString",                   (void *)shim_CFURLGetString },
    { "_CFURLGetFileSystemRepresentation", (void *)shim_CFURLGetFileSystemRepresentation },
    { "_CFURLCreateWithString",            (void *)shim_CFURLCreateWithString },

    /* Foundation C APIs */
    { "_NSDefaultMallocZone",                 (void *)shim_NSDefaultMallocZone },
    { "_NSSearchPathForDirectoriesInDomains", (void *)shim_NSSearchPathForDirectoriesInDomains },
    { "_NSTemporaryDirectory",                (void *)shim_NSTemporaryDirectory },
    { "_NSLog",                               (void *)shim_NSLog },
    { "_NSLogv",                              (void *)shim_NSLogv },
    { "_xamarin_log",                         (void *)shim_xamarin_log },
    { "_xamarin_logW",                        (void *)shim_xamarin_log },
    { "_xamarin_GetFolderPath",               (void *)shim_xamarin_GetFolderPath },
    { "_xamarin_GetFolderPathA",              (void *)shim_xamarin_GetFolderPath },
    { "_NSSetUncaughtExceptionHandler",       (void *)shim_NSSetUncaughtExceptionHandler },

    /* CFNetwork / Stream offline stubs */
    { "_CFNetworkCopySystemProxySettings",             (void *)shim_cfnet_stub_null },
    { "_CFNetworkCopyProxiesForURL",                   (void *)shim_cfnet_stub_null },
    { "_CFNetworkCopyProxiesForAutoConfigurationScript",(void *)shim_cfnet_stub_null },
    { "_CFNetworkExecuteProxyAutoConfigurationURL",    (void *)shim_cfnet_stub_null },
    { "_CFHTTPMessageCreateRequest",          (void *)shim_cfnet_stub_null },
    { "_CFHTTPMessageSetHeaderFieldValue",    (void *)shim_cfnet_stub_void },
    { "_CFHTTPMessageSetBody",                (void *)shim_cfnet_stub_void },
    { "_CFReadStreamCreateForHTTPRequest",    (void *)shim_cfnet_stub_null },
    { "_CFReadStreamOpen",                    (void *)shim_cfnet_stub_zero },
    { "_CFReadStreamRead",                    (void *)shim_cfnet_stub_zero },
    { "_CFReadStreamClose",                   (void *)shim_cfnet_stub_void },
    { "_CFReadStreamGetStatus",               (void *)shim_cfnet_stub_zero },
    { "_CFReadStreamSetProperty",             (void *)shim_cfnet_stub_zero },
    { "_CFReadStreamCopyProperty",            (void *)shim_cfnet_stub_null },
    { "_CFReadStreamScheduleWithRunLoop",     (void *)shim_cfnet_stub_void },
    { "_CFReadStreamUnscheduleFromRunLoop",   (void *)shim_cfnet_stub_void },
    { "_CFReadStreamSetClient",               (void *)shim_cfnet_stub_zero },
    { "_SCNetworkReachabilityCreateWithName", (void *)shim_cfnet_stub_null },
    { "_SCNetworkReachabilityGetFlags",       (void *)shim_cfnet_stub_zero },
};

const dust_sym_t *dust_get_foundation_symbols(size_t *count) {
    if (count) *count = sizeof(g_foundation_syms) / sizeof(g_foundation_syms[0]);
    return g_foundation_syms;
}
