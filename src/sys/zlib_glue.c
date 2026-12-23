/*
 * zlib import adapters bridging guest z_stream structs to VitaSDK zlib.
 */
#include <stdint.h>

#include <zlib.h>

#include "log.h"

_Static_assert(sizeof(z_stream) == 56, "iOS armv7 z_stream is 56 bytes");
_Static_assert(sizeof(uLong) == 4 && sizeof(uInt) == 4, "uLong and uInt are 32-bit on iOS armv7");
_Static_assert(sizeof(z_crc_t) == 4, "get_crc_table gives 32-bit entries");

static void host_allocator(z_stream *zs, const char *who)
{
	if (zs && (zs->zalloc || zs->zfree)) {
		static int warned;
		if (!warned++)
			tlog("zlib: %s with a guest zalloc/zfree (0x%08x/0x%08x): using zlib's allocator", who,
			     (unsigned)(uintptr_t)zs->zalloc, (unsigned)(uintptr_t)zs->zfree);
		zs->zalloc = Z_NULL;
		zs->zfree = Z_NULL;
		zs->opaque = Z_NULL;
	}
}

int hle_inflateInit_(void *strm, void *version, int size)
{
	host_allocator(strm, "inflateInit_");
	return inflateInit_(strm, version, size);
}

int hle_inflateInit2_(void *strm, int window_bits, void *version, int size)
{
	host_allocator(strm, "inflateInit2_");
	return inflateInit2_(strm, window_bits, version, size);
}

int hle_inflate(void *strm, int flush) { return inflate(strm, flush); }
int hle_inflateEnd(void *strm) { return inflateEnd(strm); }

int hle_deflateInit2_(void *strm, int level, int method, int window_bits, int mem_level, int strategy, void *version, int size)
{
	host_allocator(strm, "deflateInit2_");
	return deflateInit2_(strm, level, method, window_bits, mem_level, strategy, version, size);
}

int hle_deflate(void *strm, int flush) { return deflate(strm, flush); }
int hle_deflateEnd(void *strm) { return deflateEnd(strm); }

int hle_compress(void *dest, void *dest_len, void *src, unsigned int src_len)
{
	uLongf n = *(uLongf *)dest_len;
	int r = compress(dest, &n, src, src_len);
	if (r == Z_OK)
		*(uLongf *)dest_len = n;
	return r;
}

unsigned int hle_compressBound(unsigned int n) { return compressBound(n); }

int hle_uncompress(void *dest, void *dest_len, void *src, unsigned int src_len)
{
	uLongf n = *(uLongf *)dest_len;
	int r = uncompress(dest, &n, src, src_len);
	if (r == Z_OK)
		*(uLongf *)dest_len = n;
	return r;
}

unsigned int hle_crc32(unsigned int crc, void *buf, unsigned int len) { return crc32(crc, buf, len); }

/* the 256-entry table (the first of zlib's tables) */
void *hle_get_crc_table(void) { return (void *)get_crc_table(); }
