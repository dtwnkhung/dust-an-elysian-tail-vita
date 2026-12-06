#ifndef DUST_FOUNDATION_SHIM_H
#define DUST_FOUNDATION_SHIM_H

#include "objc/objc_runtime.h"
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Helpers for creating/reading Foundation objects from C */
id          dust_nsstring_create(const char *utf8);
id          dust_nsstring_create_len(const char *utf8, size_t len);
const char *dust_nsstring_utf8(id str);
size_t      dust_nsstring_length(id str);

id          dust_nsarray_create(id *items, size_t count);
size_t      dust_nsarray_count(id arr);
id          dust_nsarray_object_at(id arr, size_t index);
void        dust_nsarray_add(id arr, id obj);

id          dust_nsdict_create(void);
void        dust_nsdict_set(id dict, const char *key, id value);
id          dust_nsdict_get(id dict, const char *key);

id          dust_nsdata_create(const void *bytes, size_t len);
const void *dust_nsdata_bytes(id data);
size_t      dust_nsdata_length(id data);

id          dust_nsnumber_int(int64_t v);
id          dust_nsnumber_double(double v);
int64_t     dust_nsnumber_as_int(id num);
double      dust_nsnumber_as_double(id num);

/* Notification helper (used by UIKit/Input/Video) */
void        dust_notification_post(const char *name, id object, id userInfo);

/* Set data/save roots from posix_darwin init */
void        dust_foundation_set_paths(const char *data_root, const char *save_root);

#ifdef __cplusplus
}
#endif

#endif /* DUST_FOUNDATION_SHIM_H */
