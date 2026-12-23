/*
 * First start from the owner's .ipa (ipa.h). An .ipa is a zip whose
 * Payload/simpsons3_iphone_en.app folder is the bundle: 494 entries, 66 MiB
 * unpacked (the 1.1.43 .ipa is 51 MiB, stored or deflated, no zip64, no
 * encryption);
 * all of it but the code signature is unpacked (in_bundle). The port reads
 * the bundle as plain files, so it is unpacked once into DATA_DIR with zlib's
 * raw inflate, every file checked against its CRC-32.
 *
 * Each file is written under a temporary name and renamed when complete.
 * The executable goes last, so an interrupted run never leaves a folder that
 * looks complete (main.c tests for the executable); files already there with
 * the right size are kept, so the next start goes on where it stopped.
 * Nothing is written without enough free space on ux0:.
 */
#include <psp2/io/devctl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zlib.h>

#include "fs/vfs.h"
#include "ipa.h"
#include "log.h"

#define PREFIX "Payload/" BUNDLE_NAME "/"
#define CHUNK (256 * 1024)
#define SPARE (8ull * 1024 * 1024)   /* free space left over after the files */

typedef struct {
	char *name;            /* inside the zip */
	uint32_t method, crc, csize, size, local;
} entry;

static uint32_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static int read_at(SceUID fd, uint32_t off, void *buf, uint32_t n)
{
	if (sceIoLseek(fd, off, SCE_SEEK_SET) < 0)
		return -1;
	uint8_t *p = buf;
	while (n) {
		int r = sceIoRead(fd, p, n);
		if (r <= 0)
			return -1;
		p += r;
		n -= r;
	}
	return 0;
}

static int write_all(SceUID fd, const void *buf, uint32_t n)
{
	const uint8_t *p = buf;
	while (n) {
		int r = sceIoWrite(fd, p, n);
		if (r <= 0)
			return -1;
		p += r;
		n -= r;
	}
	return 0;
}

static int64_t file_size(const char *path)
{
	SceIoStat st;
	return sceIoGetstat(path, &st) < 0 || SCE_S_ISDIR(st.st_mode) ? -1 : (int64_t)st.st_size;
}

/* every folder of `path` up to its last '/' */
static void make_dirs(const char *path)
{
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (char *p = strchr(tmp + 5, '/'); p; p = strchr(p + 1, '/')) {
		*p = 0;
		sceIoMkdir(tmp, 0777);
		*p = '/';
	}
}

/* ---- the zip's central directory ---------------------------------------------- */

static entry *entries;
static int nentries;

static void free_directory(void)
{
	for (int i = 0; i < nentries; i++)
		free(entries[i].name);
	free(entries);
	entries = NULL;
	nentries = 0;
}

static int read_directory(SceUID fd, uint32_t size)
{
	uint32_t tail = size < 65557 ? size : 65557;
	uint8_t *t = malloc(tail);
	if (!t || read_at(fd, size - tail, t, tail) < 0) {
		free(t);
		return -1;
	}
	int eocd = -1;
	for (int i = (int)tail - 22; i >= 0; i--)
		if (rd32(t + i) == 0x06054b50) {
			eocd = i;
			break;
		}
	uint32_t count = eocd < 0 ? 0 : rd16(t + eocd + 10), cd_size = eocd < 0 ? 0 : rd32(t + eocd + 12),
		 cd_off = eocd < 0 ? 0 : rd32(t + eocd + 16);
	free(t);
	if (!count || cd_off + cd_size > size)
		return -1;
	uint8_t *cd = malloc(cd_size);
	entries = calloc(count, sizeof(*entries));
	if (!cd || !entries || read_at(fd, cd_off, cd, cd_size) < 0) {
		free(cd);
		return -1;
	}
	uint32_t p = 0;
	int rc = 0;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *h = cd + p;
		if (p + 46 > cd_size || rd32(h) != 0x02014b50) {
			rc = -1;
			break;
		}
		uint32_t nlen = rd16(h + 28), xlen = rd16(h + 30), clen = rd16(h + 32);
		if (p + 46 + nlen > cd_size) {
			rc = -1;
			break;
		}
		entry *e = &entries[nentries];
		e->name = malloc(nlen + 1);
		if (!e->name) {
			rc = -1;
			break;
		}
		memcpy(e->name, h + 46, nlen);
		e->name[nlen] = 0;
		e->method = rd16(h + 10);
		e->crc = rd32(h + 16);
		e->csize = rd32(h + 20);
		e->size = rd32(h + 24);
		e->local = rd32(h + 42);
		nentries++;
		p += 46 + nlen + xlen + clen;
	}
	free(cd);
	return rc;
}

static const entry *find(const char *name)
{
	for (int i = 0; i < nentries; i++)
		if (strcmp(entries[i].name, name) == 0)
			return &entries[i];
	return NULL;
}

/* the part of an entry's name inside the bundle, or NULL (other files, folders) */
/* The bundle's files, less the code signature (_CodeSignature/, the
 * provisioning profile), which the game never reads. */
static const char *in_bundle(const entry *e)
{
	size_t plen = strlen(PREFIX), nlen = strlen(e->name);
	if (strncmp(e->name, PREFIX, plen) != 0 || nlen == plen || e->name[nlen - 1] == '/')
		return NULL;
	const char *name = e->name + plen;
	if (!strncmp(name, "_CodeSignature/", 15) || (nlen > 16 && strcasecmp(e->name + nlen - 16, ".mobileprovision") == 0))
		return NULL;
	return name;
}

/* ---- one file -------------------------------------------------------------------- */

static uint64_t done_bytes, total_bytes;
static ipa_progress_fn report;

static int extract(SceUID in, const entry *e, const char *out_path, char *err, size_t errlen)
{
	uint8_t lh[30];
	if (read_at(in, e->local, lh, sizeof(lh)) < 0 || rd32(lh) != 0x04034b50) {
		snprintf(err, errlen, "The .ipa is damaged (%s).", e->name);
		return -1;
	}
	uint32_t data = e->local + 30 + rd16(lh + 26) + rd16(lh + 28);
	if (e->method != 0 && e->method != 8) {
		snprintf(err, errlen, "The .ipa uses an unsupported compression (%s).", e->name);
		return -1;
	}
	char part[520];
	snprintf(part, sizeof(part), "%s.part", out_path);
	make_dirs(out_path);
	SceUID out = sceIoOpen(part, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (out < 0) {
		snprintf(err, errlen, "Cannot write %s (0x%08X).", part, (unsigned)out);
		return -1;
	}
	const char *shown = in_bundle(e);
	uint8_t *ibuf = malloc(CHUNK), *obuf = malloc(CHUNK);
	z_stream z;
	memset(&z, 0, sizeof(z));
	int ok = ibuf && obuf && sceIoLseek(in, data, SCE_SEEK_SET) >= 0;
	if (ok && e->method == 8)
		ok = inflateInit2(&z, -MAX_WBITS) == Z_OK;
	uint32_t left = e->csize, crc = crc32(0, NULL, 0), written = 0;
	int zend = 0;
	while (ok && left && !zend) {
		uint32_t n = left < CHUNK ? left : CHUNK;
		int r = sceIoRead(in, ibuf, n);
		if (r <= 0) {
			ok = 0;
			break;
		}
		left -= r;
		if (e->method == 0) {
			crc = crc32(crc, ibuf, r);
			written += r;
			done_bytes += r;
			ok = write_all(out, ibuf, r) == 0;
		} else {
			z.next_in = ibuf;
			z.avail_in = r;
			do {   /* until this input is used up (or the stream ends) */
				z.next_out = obuf;
				z.avail_out = CHUNK;
				int zr = inflate(&z, Z_NO_FLUSH);
				if (zr != Z_OK && zr != Z_STREAM_END && zr != Z_BUF_ERROR) {
					ok = 0;
					break;
				}
				uint32_t got = CHUNK - z.avail_out;
				if (got) {
					crc = crc32(crc, obuf, got);
					written += got;
					done_bytes += got;
					ok = write_all(out, obuf, got) == 0;
				}
				if (zr == Z_STREAM_END)
					zend = 1;
				else if (zr == Z_BUF_ERROR && !got)
					break;
			} while (ok && !zend && (z.avail_in || z.avail_out == 0));
		}
		report(shown, done_bytes, total_bytes);
	}
	if (e->method == 8)
		inflateEnd(&z);
	free(ibuf);
	free(obuf);
	sceIoClose(out);
	if (!ok || written != e->size || crc != e->crc) {
		sceIoRemove(part);
		snprintf(err, errlen, "Unpacking %s from the .ipa failed (the .ipa may be damaged, or ux0: is full).", e->name);
		return -1;
	}
	sceIoRemove(out_path);
	if (sceIoRename(part, out_path) < 0) {
		snprintf(err, errlen, "Cannot rename %s.", part);
		return -1;
	}
	return 0;
}

/* ---- finding the .ipa ----------------------------------------------------------- */

static int find_ipa(const char *dir, char *out, size_t n)
{
	SceUID d = sceIoDopen(dir);
	if (d < 0)
		return 0;
	SceIoDirent de;
	int found = 0;
	while (!found && sceIoDread(d, &de) > 0) {
		size_t len = strlen(de.d_name);
		if (len > 4 && strcasecmp(de.d_name + len - 4, ".ipa") == 0 && !SCE_S_ISDIR(de.d_stat.st_mode)) {
			snprintf(out, n, "%s/%s", dir, de.d_name);
			found = 1;
		}
	}
	sceIoDclose(d);
	return found;
}

int ipa_unpack(const char *dest, ipa_progress_fn progress, char *err, size_t errlen)
{
	static const char *const dirs[] = { DATA_DIR, "ur0:data/thesimpsonsarcade" };
	char path[512];
	SceUID in = -1;
	uint32_t size = 0;
	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]) && in < 0; i++) {
		if (!find_ipa(dirs[i], path, sizeof(path)))
			continue;
		SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
		if (fd < 0)
			continue;
		size = (uint32_t)sceIoLseek(fd, 0, SCE_SEEK_END);
		if (read_directory(fd, size) == 0 && find(PREFIX APP_EXECUTABLE)) {
			in = fd;
			break;
		}
		tlog("ipa: %s does not hold " PREFIX APP_EXECUTABLE, path);
		free_directory();
		sceIoClose(fd);
	}
	if (in < 0)
		return 0;
	tlog("ipa: unpacking %s (%u bytes, %d entries) into %s", path, (unsigned)size, nentries, dest);

	/* what is missing (files already complete are kept; the executable is always written) */
	uint64_t missing = 0;
	char out[512];
	for (int i = 0; i < nentries; i++) {
		const char *name = in_bundle(&entries[i]);
		if (!name)
			continue;
		snprintf(out, sizeof(out), "%s/%s", dest, name);
		if (file_size(out) != (int64_t)entries[i].size || strcmp(name, APP_EXECUTABLE) == 0)
			missing += entries[i].size;
	}
	SceIoDevInfo info;
	memset(&info, 0, sizeof(info));
	if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &info, sizeof(info)) >= 0 && (uint64_t)info.free_size < missing + SPARE) {
		snprintf(err, errlen, "Unpacking the game from the .ipa needs %u MB free on ux0:, but only %u MB are free.",
		         (unsigned)((missing + SPARE) >> 20), (unsigned)(info.free_size >> 20));
		free_directory();
		sceIoClose(in);
		return -1;
	}

	report = progress;
	done_bytes = 0;
	total_bytes = missing;
	sceIoMkdir(dest, 0777);
	int rc = 1;
	/* two passes: everything but the executable, then the executable */
	for (int pass = 0; pass < 2 && rc == 1; pass++) {
		for (int i = 0; i < nentries && rc == 1; i++) {
			const char *name = in_bundle(&entries[i]);
			if (!name)
				continue;
			int is_exe = strcmp(name, APP_EXECUTABLE) == 0;
			if (is_exe != pass)
				continue;
			snprintf(out, sizeof(out), "%s/%s", dest, name);
			if (!is_exe && file_size(out) == (int64_t)entries[i].size)
				continue;
			if (extract(in, &entries[i], out, err, errlen) < 0)
				rc = -1;
		}
	}
	report(NULL, total_bytes, total_bytes);
	free_directory();
	sceIoClose(in);
	if (rc == 1)
		tlog("ipa: done (%u MB written)", (unsigned)(missing >> 20));
	return rc;
}
