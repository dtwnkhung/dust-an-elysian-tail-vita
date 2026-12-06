#ifndef DUST_LOGGER_H
#define DUST_LOGGER_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

void dust_log_init(const char *path);
void dust_log_flush(void);
void dust_log_close(void);
void dust_log_vprintf(const char *tag, const char *fmt, va_list ap);
void dust_log_printf(const char *tag, const char *fmt, ...);

/* Primary hook declared in dust_sym.h */
void dust_log(const char *fmt, ...);

#define DUST_LOGI(fmt, ...) dust_log_printf("I", fmt, ##__VA_ARGS__)
#define DUST_LOGW(fmt, ...) dust_log_printf("W", fmt, ##__VA_ARGS__)
#define DUST_LOGE(fmt, ...) dust_log_printf("E", fmt, ##__VA_ARGS__)

#ifdef __cplusplus
}
#endif

#endif /* DUST_LOGGER_H */
