#ifndef DUST_UIKIT_SHIM_H
#define DUST_UIKIT_SHIM_H

#include "objc/objc_runtime.h"
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float x;
    float y;
} DustCGPoint;

typedef struct {
    float width;
    float height;
} DustCGSize;

typedef struct {
    DustCGPoint origin;
    DustCGSize  size;
} DustCGRect;

/* Stop the UIApplicationMain loop cleanly */
void dust_uikit_request_quit(void);

#ifdef __cplusplus
}
#endif

#endif /* DUST_UIKIT_SHIM_H */
