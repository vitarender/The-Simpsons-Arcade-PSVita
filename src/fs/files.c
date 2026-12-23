/*
 * Darwin libc stdio and POSIX file I/O HLE over the virtual file system.
 */
#include <psp2/io/fcntl.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "log.h"
#include "objc.h"
#include "sys/format.h"

#define IOS_FILE_SIZE 88    /* sizeof(FILE), 32-bit Darwin */
#define STAT_SIZE 108       /* sizeof(struct stat), 64-bit inodes (the only kind on iOS) */
#define FILE_BUF (32 * 1024)
#define IOS_EOF (-1)

typedef struct ios_file {
	uint8_t image[IOS_FILE_SIZE];   /* what the game points at */
	struct ios_file *next;          /* open files */
	int std;                        /* 0..2: stdin / stdout / stderr; -1: a file */
	SceUID fd;
	uint8_t readable, writable, append, eof, err;
	int64_t pos;                    /* the stream position */
	int64_t fdpos;                  /* the descriptor's own offset (-1: unknown) */
	uint8_t *buf;                   /* read buffer: bytes [buf_off, buf_off + buf_len) of the file */
	int64_t buf_off;
	uint32_t buf_len;
	char *line;                     /* std streams: the unfinished line */
	uint32_t line_len, line_cap;
	char *ios_path;                 /* fopen's path, for fstat(fileno(f)) */
} ios_file;

static ios_file std_files[3];
static ios_file *open_files;
static int next_fd = 3;

/* FILE *__stdinp / __stdoutp / __stderrp (X lines): the addresses of std_files[] */
char files_stdinp[4] __attribute__((aligned(4))), files_stdoutp[4] __attribute__((aligned(4))),
	files_stderrp[4] __attribute__((aligned(4)));

static void set_image(ios_file *f, uint16_t flags, int16_t fd)
{
	memset(f->image, 0, sizeof(f->image));
	memcpy(f->image + 12, &flags, 2);   /* _flags */
	memcpy(f->image + 14, &fd, 2);      /* _file */
}

void files_init(void)
{
	for (int i = 0; i < 3; i++) {
		ios_file *f = &std_files[i];
		f->std = i;
		f->fd = -1;
		f->readable = i == 0;
		f->writable = i != 0;
		/* __SRD; __SWR with __SLBF (stdout) or __SNBF (stderr) */
		set_image(f, i == 0 ? 0x4 : 0x8 | (i == 2 ? 0x2 : 0x1), (int16_t)i);
	}
	uint32_t p = (uint32_t)(uintptr_t)&std_files[0];
	memcpy(files_stdinp, &p, 4);
	p = (uint32_t)(uintptr_t)&std_files[1];
	memcpy(files_stdoutp, &p, 4);
	p = (uint32_t)(uintptr_t)&std_files[2];
	memcpy(files_stderrp, &p, 4);
}

static ios_file *file_of(const void *fp)
{
	if (!fp)
		return NULL;
	for (int i = 0; i < 3; i++)
		if (fp == (const void *)&std_files[i])
			return &std_files[i];
	for (ios_file *f = open_files; f; f = f->next)
		if (fp == (const void *)f)
			return f;
	return NULL;
}

/* ---- std streams: line-buffered into the log ------------------------------------------ */

static void std_emit(ios_file *f)
{
	if (f->std == 2)
		tlog_raw("[stderr] ", 9);
	tlog_raw(f->line, (int)f->line_len);
	tlog_raw("\n", 1);
	f->line_len = 0;
}

static void std_write(ios_file *f, const uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if (b[i] == '\n') {
			std_emit(f);
			continue;
		}
		if (f->line_len == f->line_cap) {
			uint32_t cap = f->line_cap ? f->line_cap * 2 : 256;
			char *l = realloc(f->line, cap);
			if (!l)
				return;
			f->line = l;
			f->line_cap = cap;
		}
		f->line[f->line_len++] = (char)b[i];
	}
	if (f->line_len > 65536)
		std_emit(f);
}

/* ---- files ------------------------------------------------------------------------- */

static int seek_fd(ios_file *f, int64_t at)
{
	if (f->fdpos == at)
		return 0;
	SceOff r = sceIoLseek(f->fd, at, SCE_SEEK_SET);
	f->fdpos = r == at ? at : -1;
	return r == at ? 0 : -1;
}

static int64_t file_size(ios_file *f)
{
	SceOff r = sceIoLseek(f->fd, 0, SCE_SEEK_END);
	f->fdpos = r >= 0 ? r : -1;
	return r;
}

/* reads up to n bytes at the stream position; returns how many */
static uint32_t file_read(ios_file *f, uint8_t *dst, uint32_t n)
{
	uint32_t done = 0;
	while (done < n) {
		if (f->buf_len && f->pos >= f->buf_off && f->pos < f->buf_off + f->buf_len) {
			uint32_t at = (uint32_t)(f->pos - f->buf_off), k = f->buf_len - at;
			if (k > n - done)
				k = n - done;
			memcpy(dst + done, f->buf + at, k);
			done += k;
			f->pos += k;
			continue;
		}
		uint32_t left = n - done;
		if (left >= FILE_BUF) {   /* large reads go straight to the caller */
			if (seek_fd(f, f->pos) < 0)
				break;
			SceSSize r = sceIoRead(f->fd, dst + done, left);
			if (r <= 0) {
				if (r < 0)
					f->fdpos = -1;
				break;
			}
			f->fdpos += r;
			done += (uint32_t)r;
			f->pos += r;
			if ((uint32_t)r < left)
				break;   /* the end of the file */
			continue;
		}
		if (!f->buf && !(f->buf = malloc(FILE_BUF)))
			break;
		f->buf_len = 0;
		if (seek_fd(f, f->pos) < 0)
			break;
		SceSSize r = sceIoRead(f->fd, f->buf, FILE_BUF);
		if (r <= 0) {
			if (r < 0)
				f->fdpos = -1;
			break;
		}
		f->fdpos += r;
		f->buf_off = f->pos;
		f->buf_len = (uint32_t)r;
	}
	return done;
}

/* writes at the stream position (at the end for "a" streams); 0 on failure */
static int file_write(ios_file *f, const uint8_t *src, uint32_t n)
{
	static const uint8_t zeros[4096];
	int64_t size = file_size(f);
	if (size < 0)
		return 0;
	int64_t at = f->append ? size : f->pos;
	f->buf_len = 0;   /* the read buffer may hold the old bytes */
	if (at > size) {  /* a gap after the end reads as zeros */
		if (seek_fd(f, size) < 0)
			return 0;
		while (size < at) {
			uint32_t k = at - size > (int64_t)sizeof(zeros) ? (uint32_t)sizeof(zeros) : (uint32_t)(at - size);
			SceSSize w = sceIoWrite(f->fd, zeros, k);
			if (w <= 0) {
				f->fdpos = -1;
				return 0;
			}
			size += w;
			f->fdpos += w;
		}
	}
	if (seek_fd(f, at) < 0)
		return 0;
	uint32_t done = 0;
	while (done < n) {
		SceSSize w = sceIoWrite(f->fd, src + done, n - done);
		if (w <= 0) {
			f->fdpos = -1;
			return 0;
		}
		done += (uint32_t)w;
		f->fdpos += w;
	}
	f->pos = at + n;
	return 1;
}

/* write bytes to a stream; 0 on error (the stream's error flag is set) */
static int stream_write(void *fp, const void *data, uint32_t n)
{
	ios_file *f = file_of(fp);
	if (!f) {
		char key[40];
		snprintf(key, sizeof(key), "files-bad-%08x", (unsigned)(uintptr_t)fp);
		objc_warn_once(key, "files: write to unknown FILE* 0x%08x", (unsigned)(uintptr_t)fp);
		return 0;
	}
	if (!f->writable) {
		f->err = 1;
		return 0;
	}
	if (f->std >= 0) {
		std_write(f, data, n);
		return 1;
	}
	if (!file_write(f, data, n)) {
		f->err = 1;
		return 0;
	}
	return 1;
}

/* ---- fopen and friends ------------------------------------------------------------------ */

typedef struct {
	uint8_t readable, writable, append, create, trunc, excl;
} fmode;

/* "r", "w", "a", then '+' and 'x' anywhere after (other letters such as 'b' are ignored) */
static int parse_mode(const char *mode, fmode *m)
{
	memset(m, 0, sizeof(*m));
	if (!mode)
		return 0;
	switch (mode[0]) {
	case 'r': m->readable = 1; break;
	case 'w': m->writable = m->create = m->trunc = 1; break;
	case 'a': m->writable = m->create = m->append = 1; break;
	default: return 0;   /* EINVAL */
	}
	for (const char *c = mode + 1; *c; c++) {
		if (*c == '+')
			m->readable = m->writable = 1;
		else if (*c == 'x')
			m->excl = 1;
	}
	return 1;
}

static ios_file *open_stream(const char *path, const fmode *m)
{
	vfs_stat_t st;
	char host[512];
	int have = vfs_stat(path, &st) == 0, flags;
	if (have && st.type == VFS_DIR)
		return NULL;                                 /* EISDIR */
	if (!vfs_host_path(path, host, sizeof(host)))
		return NULL;                                 /* outside the home, or absent from the bundle */
	if (have && !st.writable) {                      /* a bundle file */
		if (m->writable)
			return NULL;                             /* read-only file system */
		flags = SCE_O_RDONLY;
	} else {
		if (!have && !m->create)
			return NULL;                             /* ENOENT */
		if (have && m->excl)
			return NULL;                             /* EEXIST */
		flags = 0;
		if (m->trunc || !have) {
			if (have)
				sceIoRemove(host);                   /* Vita3K ignores SCE_O_TRUNC */
			flags = SCE_O_CREAT | SCE_O_TRUNC;
		}
		flags |= m->readable && m->writable ? SCE_O_RDWR : m->writable ? SCE_O_WRONLY : SCE_O_RDONLY;
		if (m->writable && vfs_changed)
			vfs_changed(host);
	}
	SceUID fd = sceIoOpen(host, flags, 0666);
	if (fd < 0)
		return NULL;                                 /* e.g. the folder is missing */
	ios_file *f = calloc(1, sizeof(*f));
	f->std = -1;
	f->fd = fd;
	f->readable = m->readable;
	f->writable = m->writable;
	f->append = m->append;
	if (m->append)
		f->pos = file_size(f);   /* FreeBSD positions "a" and "a+" at the end */
	return f;
}

void *hle_fopen(void *path, void *mode)
{
	fmode m;
	if (!path || !parse_mode(mode, &m))
		return NULL;
	ios_file *f = open_stream(path, &m);
	if (!f)
		return NULL;
	f->ios_path = strdup(path);
	/* __SRW / __SWR / __SRD, __SAPP */
	set_image(f, (uint16_t)((f->readable && f->writable ? 0x10 : f->writable ? 0x8 : 0x4) | (f->append ? 0x100 : 0)),
	          (int16_t)next_fd++);
	f->next = open_files;
	open_files = f;
	return f;
}

void *hle_fdopen(int fd, void *mode)
{
	fmode m;
	if (!parse_mode(mode, &m))
		return NULL;
	if (fd >= 0 && fd < 3)
		return &std_files[fd];
	return NULL;   /* EBADF: no other descriptors exist */
}

int hle_fclose(void *fp)
{
	ios_file *f = file_of(fp);
	if (!f)
		return IOS_EOF;
	if (f->std >= 0) {   /* std streams stay open; a pending line goes out */
		if (f->line_len)
			std_emit(f);
		return 0;
	}
	for (ios_file **p = &open_files; *p; p = &(*p)->next) {
		if (*p == f) {
			*p = f->next;
			break;
		}
	}
	sceIoClose(f->fd);
	free(f->buf);
	free(f->ios_path);
	free(f);
	return 0;
}

size_t hle_fread(void *buf, size_t size, size_t n, void *fp)
{
	ios_file *f = file_of(fp);
	uint64_t total = (uint64_t)size * n;
	if (!f || !total)
		return 0;
	if (f->std >= 0 || !f->readable) {
		if (f->std == 0)
			f->eof = 1;
		else
			f->err = 1;
		return 0;
	}
	if (total > 0x7fffffff) {
		f->err = 1;
		return 0;
	}
	uint32_t k = file_read(f, buf, (uint32_t)total);
	if (k < total)
		f->eof = 1;
	return k / size;
}

/* __srget: the refill of the inline getc (simpsons3_iphone_en's
 * midp::FileInputStreamIPhone::read), which decremented the image's _r (+4)
 * below 0 first. One byte a call: _r stays 0, so the next getc comes here too
 * and fread / fseek / ftell never see bytes read ahead. */
int hle___srget(void *fp)
{
	ios_file *f = file_of(fp);
	if (!f)
		return IOS_EOF;
	memset(f->image + 4, 0, 4);
	uint8_t c;
	if (f->std >= 0 || !f->readable || file_read(f, &c, 1) != 1) {
		f->eof = 1;
		return IOS_EOF;
	}
	return c;
}

size_t hle_fwrite(void *buf, size_t size, size_t n, void *fp)
{
	uint64_t total = (uint64_t)size * n;
	if (!total || total > 0x7fffffff)
		return 0;
	return stream_write(fp, buf, (uint32_t)total) ? n : 0;
}

int hle_fseek(void *fp, int off, int whence)
{
	ios_file *f = file_of(fp);
	if (!f || f->std >= 0)
		return -1;   /* ESPIPE */
	int64_t base;
	if (whence == 0)
		base = 0;
	else if (whence == 1)
		base = f->pos;
	else if (whence == 2)
		base = file_size(f);
	else
		return -1;   /* EINVAL */
	if (base < 0)
		return -1;
	int64_t np = base + off;
	if (np < 0)
		return -1;
	f->pos = np;
	f->eof = 0;
	return 0;
}

int hle_ftell(void *fp)
{
	ios_file *f = file_of(fp);
	return !f || f->std >= 0 ? -1 : (int)f->pos;
}

int hle_feof(void *fp)
{
	ios_file *f = file_of(fp);
	return f && f->eof;
}

int hle_ferror(void *fp)
{
	ios_file *f = file_of(fp);
	return f && f->err;
}

int hle_fputc(int c, void *fp)
{
	uint8_t b = (uint8_t)c;
	return stream_write(fp, &b, 1) ? b : IOS_EOF;
}

int hle_fputs(void *s, void *fp)
{
	if (!s)
		return IOS_EOF;
	return stream_write(fp, s, (uint32_t)strlen(s)) ? 0 : IOS_EOF;
}

int hle_fprintf(void *fp, void *fmt, const uint32_t *va)
{
	if (!fmt)
		return -1;
	int len = 0;
	char *s = fmt_c(fmt, va, &len);
	if (!s)
		return -1;   /* EILSEQ */
	int ok = stream_write(fp, s, (uint32_t)len);
	free(s);
	return ok ? len : -1;
}

/* vfprintf: the va_list is a pointer to iOS argument words */
int hle_vfprintf(void *fp, void *fmt, const uint32_t *va) { return hle_fprintf(fp, fmt, va); }

/* lines go to the log as they end; a file is unbuffered for writes */
int hle_fflush(void *fp) { (void)fp; return 0; }
int hle_setvbuf(void *fp, void *buf, int mode, size_t size) { (void)fp; (void)buf; (void)mode; (void)size; return 0; }

int files_stat_fill(const char *ios_path, void *buf);

/* fstat of a stream's descriptor (fileno): simpsons3_iphone_en's
 * midp::FileInputStreamIPhone takes the file size from fstat(fileno(f));
 * 0, or -1 when no open stream has that descriptor */
int files_fstat_stream(int fd, void *buf)
{
	for (ios_file *f = open_files; f; f = f->next) {
		int16_t ffd;
		memcpy(&ffd, f->image + 14, 2);
		if (ffd == fd && f->ios_path)
			return files_stat_fill(f->ios_path, buf);
	}
	return -1;
}

int hle_fileno(void *fp)
{
	ios_file *f = file_of(fp);
	if (!f)
		return -1;
	int16_t fd;
	memcpy(&fd, f->image + 14, 2);
	return fd;
}

/* fgets on a file (stdin has no input) */
void *hle_fgets(void *buf, int n, void *fp)
{
	ios_file *f = file_of(fp);
	if (!buf || n <= 0 || !f || f->std >= 0)
		return NULL;
	char *b = buf;
	int i = 0;
	while (i < n - 1) {
		char c;
		if (hle_fread(&c, 1, 1, fp) != 1)
			break;
		b[i++] = c;
		if (c == '\n')
			break;
	}
	if (!i)
		return NULL;
	b[i] = 0;
	return buf;
}

/* ---- stat / utime -------------------------------------------------------------------- */

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/*
 * stat(path, buf): struct stat with 64-bit inodes, 108 bytes
 *   st_dev 0, st_mode 4 (u16), st_nlink 6 (u16), st_ino 8 (u64), st_uid 16,
 *   st_gid 20, st_rdev 24, st_atimespec 28, st_mtimespec 36, st_ctimespec 44,
 *   st_birthtimespec 52 (32-bit tv_sec, tv_nsec), st_size 60 (s64),
 *   st_blocks 68 (s64), st_blksize 76, st_flags 80, st_gen 84, st_lspare 88,
 *   st_qspare 92..108
 */
int hle_stat(void *path, void *buf)
{
	vfs_stat_t st;
	if (!path || !buf || vfs_stat(path, &st) < 0)
		return -1;   /* ENOENT */
	uint8_t *b = buf;
	memset(b, 0, STAT_SIZE);
	int dir = st.type == VFS_DIR;
	uint32_t ino = 0x811c9dc5u;   /* FNV-1a of the path as given */
	for (const uint8_t *s = path; *s; s++)
		ino = (ino ^ *s) * 0x01000193u;
	put32(b, 0x1000002);
	put16(b + 4, dir ? 040755 : 0100644);
	put16(b + 6, dir ? 2 : 1);
	put32(b + 8, ino);
	put32(b + 16, 501);   /* mobile:mobile */
	put32(b + 20, 501);
	for (int off = 28; off <= 52; off += 8)
		put32(b + off, (uint32_t)st.mtime);   /* tv_nsec stays 0: the VFS keeps whole seconds */
	put64(b + 60, st.size);
	put64(b + 68, (st.size + 4095) / 4096 * 8);   /* 512-byte blocks of whole 4 KB blocks */
	put32(b + 76, 4096);
	return 0;
}

/* struct stat for an iOS path (libc_extra.c's fstat) */
int files_stat_fill(const char *ios_path, void *buf) { return hle_stat((void *)ios_path, buf); }

/* file timestamps are not tracked */
int hle_utime(void *path, void *times)
{
	(void)path;
	(void)times;
	return 0;
}

/* ---- Additional stdio functions ---- */

int hle_getc(void *fp)
{
	uint8_t c;
	return hle_fread(&c, 1, 1, fp) == 1 ? c : IOS_EOF;
}

/* only the character just read can go back (the stream position steps back) */
int hle_ungetc(int c, void *fp)
{
	ios_file *f = file_of(fp);
	if (!f || f->std >= 0 || c == IOS_EOF || f->pos <= 0)
		return IOS_EOF;
	f->pos--;
	f->eof = 0;
	return c & 0xff;
}

void hle_clearerr(void *fp)
{
	ios_file *f = file_of(fp);
	if (f)
		f->eof = f->err = 0;
}

void hle_rewind(void *fp)
{
	hle_fseek(fp, 0, 0);
	hle_clearerr(fp);
}

/* freopen(path, mode, stream): only a std stream sent to a file; it stays the log */
void *hle_freopen(void *path, void *mode, void *fp)
{
	tlog("files: freopen(%s, %s) of a stream: it stays where it was", path ? (char *)path : "NULL",
	     mode ? (char *)mode : "NULL");
	return fp;
}

int hle_fscanf(void *fp, void *fmt, const uint32_t *va)
{
	(void)va;
	tlog("files: fscanf(%p, \"%s\") is not available", fp, fmt ? (char *)fmt : "");
	return IOS_EOF;
}

void *hle_tmpfile(void) { return NULL; }
int hle_putchar(int c)
{
	uint8_t b = (uint8_t)c;
	return stream_write(&std_files[1], &b, 1) ? b : IOS_EOF;
}
