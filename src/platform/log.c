/* Minimal release logging helper (silent; VitaRender handles optional support logs). */
#include <psp2/io/stat.h>

#include "log.h"

void log_init(void)
{
	sceIoMkdir("ux0:data", 0777);
	sceIoMkdir(DATA_DIR, 0777);
}

void tlog_raw(const char *text, int len)
{
	(void)text;
	(void)len;
}

void tlogv(const char *fmt, va_list ap)
{
	(void)fmt;
	(void)ap;
}

void tlog(const char *fmt, ...)
{
	(void)fmt;
}
