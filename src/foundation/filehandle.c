/*
 * NSFileHandle HLE over the virtual file system.
 */
#include <psp2/io/fcntl.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "log.h"
#include "objc.h"
#include "sys/hle_lock.h"

#define MAX_FILES 32                 /* bundle files kept open */
#define BLOCK (64 * 1024)
#define NBLOCKS 64                   /* 4 MB of blocks */
#define BLOCK_DIRECT (128 * 1024)    /* larger reads skip the blocks */

typedef struct {
	char host[256];
	SceUID fd;                       /* -1: dropped (written since), opened again when read */
	uint64_t size;
} shared_file;

typedef struct {
	SceUID fd;                       /* own descriptor (written files), else -1 */
	shared_file *sf;                 /* a bundle file, read through the cache */
	uint64_t pos;
} fh_state;

static shared_file files[MAX_FILES];
static int nfiles;
static struct {
	const shared_file *sf;
	uint32_t index;                  /* block number in the file */
	uint32_t len;                    /* bytes valid */
	uint32_t used;                   /* last use (LRU) */
	uint8_t *data;
} blocks[NBLOCKS];
static uint32_t clock_tick;

/* (re)open sf's file; 0 when it cannot be */
static int shared_reopen(shared_file *sf)
{
	if (sf->fd >= 0)
		return 1;
	SceUID fd = sceIoOpen(sf->host, SCE_O_RDONLY, 0);
	if (fd < 0)
		return 0;
	SceOff end = sceIoLseek(fd, 0, SCE_SEEK_END);
	if (end < 0) {
		sceIoClose(fd);
		return 0;
	}
	sf->fd = fd;
	sf->size = (uint64_t)end;
	return 1;
}

static shared_file *shared_open(const char *host)
{
	shared_file *sf = NULL;
	for (int i = 0; i < nfiles && !sf; i++)
		if (!strcmp(files[i].host, host))
			sf = &files[i];
	if (!sf) {
		if (nfiles == MAX_FILES || strlen(host) >= sizeof(files[0].host))
			return NULL;
		sf = &files[nfiles++];
		snprintf(sf->host, sizeof(sf->host), "%s", host);
		sf->fd = -1;
	}
	return shared_reopen(sf) ? sf : NULL;
}

/* host is about to be written: its cached descriptor and blocks go */
static void shared_drop(const char *host)
{
	for (int i = 0; i < nfiles; i++)
		if (!strcmp(files[i].host, host) && files[i].fd >= 0) {
			sceIoClose(files[i].fd);
			files[i].fd = -1;
			for (int b = 0; b < NBLOCKS; b++)
				if (blocks[b].sf == &files[i])
					blocks[b].sf = NULL;
		}
}

/* block `index` of the file, read in if needed; NULL when it cannot be */
static const uint8_t *block_get(const shared_file *sf, uint32_t index, uint32_t *len)
{
	int victim = 0;
	for (int i = 0; i < NBLOCKS; i++) {
		if (blocks[i].sf == sf && blocks[i].index == index && blocks[i].data) {
			blocks[i].used = ++clock_tick;
			*len = blocks[i].len;
			return blocks[i].data;
		}
		if (blocks[i].used < blocks[victim].used)
			victim = i;
	}
	if (!blocks[victim].data && !(blocks[victim].data = malloc(BLOCK)))
		return NULL;
	blocks[victim].sf = NULL;
	int r = sceIoPread(sf->fd, blocks[victim].data, BLOCK, (SceOff)index * BLOCK);
	if (r < 0)
		return NULL;
	blocks[victim].sf = sf;
	blocks[victim].index = index;
	blocks[victim].len = (uint32_t)r;
	blocks[victim].used = ++clock_tick;
	*len = (uint32_t)r;
	return blocks[victim].data;
}

void vfs_changed(const char *host) { shared_drop(host); }

/* up to n bytes at the handle's offset into dst; the bytes read */
static uint32_t shared_read(fh_state *st, uint8_t *dst, uint32_t n)
{
	shared_file *sf = st->sf;
	if (!shared_reopen(sf) || st->pos >= sf->size)
		return 0;
	if (n > sf->size - st->pos)
		n = (uint32_t)(sf->size - st->pos);
	uint32_t got = 0;
	if (n > BLOCK_DIRECT) {
		/* without the HLE lock, so the frame loop goes on while a match loads
		 * (sceIoPread has its own offset; a bundle file's descriptor stays open) */
		SceUID fd = sf->fd;
		uint64_t pos = st->pos;
		HLE_BLOCKING(
			while (got < n) {
				int r = sceIoPread(fd, dst + got, n - got, (SceOff)(pos + got));
				if (r <= 0)
					break;
				got += (uint32_t)r;
			});
	} else {
		while (got < n) {
			uint64_t at = st->pos + got;
			uint32_t len, off = (uint32_t)(at % BLOCK);
			const uint8_t *b = block_get(sf, (uint32_t)(at / BLOCK), &len);
			if (!b || off >= len)
				break;
			uint32_t k = len - off < n - got ? len - off : n - got;
			memcpy(dst + got, b + off, k);
			got += k;
		}
	}
	st->pos += got;
	return got;
}

static void fh_free(void *p)
{
	fh_state *st = p;
	if (st->fd >= 0)
		sceIoClose(st->fd);
	free(st);
}

static id open_handle(id path, int flags)
{
	const char *p = nsstr_utf8(path);
	char host[512];
	if (!p || !vfs_host_path(p, host, sizeof(host)))
		return 0;
	vfs_stat_t vs;
	if (vfs_stat(p, &vs) < 0 || vs.type != VFS_FILE)
		return 0;
	if (flags != SCE_O_RDONLY && !vs.writable)
		return 0;
	fh_state *st = calloc(1, sizeof(*st));
	if (!st)
		return 0;
	st->fd = -1;
	if (flags == SCE_O_RDONLY)
		st->sf = shared_open(host);   /* read through the cache */
	else
		shared_drop(host);
	if (!st->sf) {
		st->fd = sceIoOpen(host, flags, 0666);
		if (st->fd < 0) {
			free(st);
			return 0;
		}
	}
	id h = objc_alloc(CLS("NSFileHandle"));
	objc_set_state(h, st, fh_free);
	return objc_autorelease(h);
}

static fh_state *state_of(id self) { return objc_state(self); }

id fh_m_for_reading(id cls, SEL _cmd, id path)
{
	(void)cls;
	(void)_cmd;
	return open_handle(path, SCE_O_RDONLY);
}
id fh_m_for_writing(id cls, SEL _cmd, id path) { (void)cls; (void)_cmd; return open_handle(path, SCE_O_WRONLY); }
id fh_m_for_updating(id cls, SEL _cmd, id path) { (void)cls; (void)_cmd; return open_handle(path, SCE_O_RDWR); }

/* up to `n` bytes from the current offset, as an autoreleased NSData */

id fh_m_read_length(id self, SEL _cmd, unsigned int n)
{
	(void)_cmd;
	fh_state *st = state_of(self);
	uint8_t *buf = malloc(n ? n : 1);
	uint32_t got = 0;
	if (st && buf) {
		if (st->sf)
			got = shared_read(st, buf, n);
		else if (st->fd >= 0)
			while (got < n) {
				int r = sceIoRead(st->fd, buf + got, n - got);
				if (r <= 0)
					break;
				got += (uint32_t)r;
			}
	}
	if (!buf)
		return MSG(CLS("NSData"), S("data"));
	return MSG(CLS("NSData"), S("dataWithBytesNoCopy:length:freeWhenDone:"), (uint32_t)(uintptr_t)buf, got, 1);
}

uint64_t fh_m_offset(id self, SEL _cmd);
uint64_t fh_m_seek_end(id self, SEL _cmd);
void fh_m_seek(id self, SEL _cmd, uint64_t off);

id fh_m_read_to_end(id self, SEL _cmd)
{
	uint64_t pos = fh_m_offset(self, _cmd), end = fh_m_seek_end(self, _cmd);
	fh_m_seek(self, _cmd, pos);
	return fh_m_read_length(self, _cmd, end > pos ? (unsigned int)(end - pos) : 0);
}

void fh_m_write(id self, SEL _cmd, id data)
{
	(void)_cmd;
	fh_state *st = state_of(self);
	SceUID fd = st ? st->fd : -1;
	const uint8_t *p = (const uint8_t *)(uintptr_t)MSG(data, S("bytes"));
	uint32_t n = MSG(data, S("length"));
	while (fd >= 0 && p && n) {
		int r = sceIoWrite(fd, p, n);
		if (r <= 0) {
			tlog("!! NSFileHandle writeData: failed (0x%08x)", (unsigned)r);
			return;
		}
		p += r;
		n -= r;
	}
}

void fh_m_seek(id self, SEL _cmd, uint64_t off)
{
	(void)_cmd;
	fh_state *st = state_of(self);
	if (!st)
		return;
	if (st->sf)
		st->pos = off;
	else if (st->fd >= 0)
		sceIoLseek(st->fd, (SceOff)off, SCE_SEEK_SET);
}

uint64_t fh_m_seek_end(id self, SEL _cmd)
{
	(void)_cmd;
	fh_state *st = state_of(self);
	if (!st)
		return 0;
	if (st->sf)
		return st->pos = shared_reopen(st->sf) ? st->sf->size : 0;
	SceOff r = st->fd >= 0 ? sceIoLseek(st->fd, 0, SCE_SEEK_END) : 0;
	return r < 0 ? 0 : (uint64_t)r;
}

uint64_t fh_m_offset(id self, SEL _cmd)
{
	(void)_cmd;
	fh_state *st = state_of(self);
	if (!st)
		return 0;
	if (st->sf)
		return st->pos;
	SceOff r = st->fd >= 0 ? sceIoLseek(st->fd, 0, SCE_SEEK_CUR) : 0;
	return r < 0 ? 0 : (uint64_t)r;
}

void fh_m_truncate(id self, SEL _cmd, uint64_t off)
{
	(void)self;
	(void)_cmd;
	(void)off;
	objc_warn_once("fh_truncate", "NSFileHandle truncateFileAtOffset: not supported (ignored)");
}

void fh_m_close(id self, SEL _cmd)
{
	(void)_cmd;
	fh_state *st = state_of(self);
	if (st && st->fd >= 0) {
		sceIoClose(st->fd);
		st->fd = -1;
	}
	if (st)
		st->sf = NULL;               /* the shared descriptor stays open */
}

void fh_m_sync(id self, SEL _cmd) { (void)self; (void)_cmd; }   /* writes are not buffered */
