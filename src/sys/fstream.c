/*
 * Minimal libstdc++ std::basic_filebuf / fstream HLE.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fs/vfs.h"
#include "log.h"

enum { IFS_GCOUNT = 0x04, IFS_FILE = 0x54, IFS_CREATED = 0x58 };

static FILE **file_of(void *self) { return (FILE **)((uint8_t *)self + IFS_FILE); }

void *ios_ifs_ctor(void *self)
{
	memset(self, 0, IFS_CREATED + 4);
	return self;
}

void ios_ifs_close(void *self)
{
	FILE **f = file_of(self);
	if (*f)
		fclose(*f);
	*f = NULL;
	((uint8_t *)self)[IFS_CREATED] = 0;
}

void *ios_ifs_dtor(void *self)
{
	ios_ifs_close(self);
	return self;
}

/* open(name, mode): binary or text alike; a failure leaves the file closed,
 * which File::Open sees through is_open */
void ios_ifs_open(void *self, const char *name, int mode)
{
	(void)mode;
	ios_ifs_close(self);
	char host[512];
	if (!name || !vfs_host_path(name, host, sizeof(host)))
		return;
	FILE *f = fopen(host, "rb");
	if (!f)
		return;
	*file_of(self) = f;
	((uint8_t *)self)[IFS_CREATED] = 1;
}

/* __basic_file<char>::is_open() const: this is the filebuf's _M_file */
signed char ios_basic_file_is_open(void *bf) { return *(FILE **)bf != NULL; }

void *ios_ifs_read(void *self, char *buf, int n)
{
	FILE *f = *file_of(self);
	uint32_t got = f && n > 0 ? (uint32_t)fread(buf, 1, (size_t)n, f) : 0;
	memcpy((uint8_t *)self + IFS_GCOUNT, &got, 4);
	return self;
}

/* seekg(off, dir): ios_base::beg 0, cur 1, end 2 as SEEK_SET/CUR/END */
void *ios_ifs_seekg(void *self, int64_t off, int dir)
{
	FILE *f = *file_of(self);
	if (f)
		fseek(f, (long)off, dir == 1 ? SEEK_CUR : dir == 2 ? SEEK_END : SEEK_SET);
	return self;
}

/* tellg(): the fpos<mbstate_t> result (0x88 bytes: the 64-bit offset, then
 * the conversion state) through the hidden pointer */
void ios_ifs_tellg(void *ret, void *self)
{
	FILE *f = *file_of(self);
	int64_t pos = f ? (int64_t)ftell(f) : -1;
	memset(ret, 0, 0x88);
	memcpy(ret, &pos, 8);
}
