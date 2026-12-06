#ifndef DUST_VIDEO_AVPLAYER_H
#define DUST_VIDEO_AVPLAYER_H

#include <stddef.h>
#include <stdint.h>
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

int      dust_video_init(void);
void     dust_video_shutdown(void);
int      dust_video_play(const char *path);
void     dust_video_stop(void);
int      dust_video_update(void);
void     dust_video_poll_mp_completion(void);
int      dust_video_is_playing(void);
uint32_t dust_video_get_texture(void);
const dust_sym_t *dust_get_video_symbols(size_t *count);

#ifdef __cplusplus
}
#endif

#endif /* DUST_VIDEO_AVPLAYER_H */
