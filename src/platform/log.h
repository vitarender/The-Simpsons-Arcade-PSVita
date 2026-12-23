#ifndef LOG_H
#define LOG_H

#include <stdarg.h>

#define DATA_DIR "ux0:data/thesimpsonsarcade"

void log_init(void);
void tlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void tlogv(const char *fmt, va_list ap);
/* Raw text from the game's stdout/stderr (no newline added). */
void tlog_raw(const char *text, int len);

#endif
