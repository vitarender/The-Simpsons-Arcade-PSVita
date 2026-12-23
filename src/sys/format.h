/*
 * printf-style formatting interface for iOS armv6/armv7 va_list.
 */
#ifndef FORMAT_H
#define FORMAT_H

#include <stdint.h>

#include "hle_types.h"

/* C formats (printf family): UTF-8 result, malloc'ed and NUL-terminated;
 * *len (when not NULL) gets its length in bytes. %@ is not a C conversion. */
char *fmt_c(const char *fmt, const uint32_t *va, int *len);

/* NSString formats (stringWithFormat:, NSLog): %@ sends -description,
 * %S / %C are UTF-16. Returns a new NSString with retain count 1. */
id fmt_ns(id format, const uint32_t *va);

/* The same over UTF-16 units: a malloc'ed result of *out_len units. */
uint16_t *fmt_ns_u16(const uint16_t *fmt, uint32_t n, const uint32_t *va, uint32_t *out_len);

/* sscanf over a C string with iOS argument words for the result pointers;
 * returns the number of conversions assigned (or -1 at the end of input). */
int scan_c(const char *input, const char *fmt, const uint32_t *va);

#endif
