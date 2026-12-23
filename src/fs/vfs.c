/*
 * Virtual file system mapping iOS bundle and sandbox paths onto Vita storage.
 */
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "sys/hle_lock.h"
#include "vfs.h"

/* default st_mtime for bundle files: 2011-10-01 00:00:00 UTC */
#define BUNDLE_MTIME 1317427200
#define HOST_MAX 512

static const char *const home_dirs[] = { "Documents", "Library", "Library/Caches", "Library/Preferences", "tmp" };
static const char *const home_parents[] = { "/", "/var", "/var/mobile", "/var/mobile/Applications" };
#define NPARENTS ((int)(sizeof(home_parents) / sizeof(home_parents[0])))

static char bundle_root[HOST_MAX];   /* Vita folder of the bundle, no trailing '/' */
static char home_root[HOST_MAX];     /* Vita folder of the home */
static int inited;

/* ---- paths ------------------------------------------------------------------- */

char *vfs_normalize(const char *path)
{
	if (!path)
		path = "";
	size_t n = strlen(path), k = 0;
	char *out = malloc(n + 2);
	const char *p = path;
	while (*p) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		const char *s = p;
		while (*p && *p != '/')
			p++;
		size_t len = (size_t)(p - s);
		if (len == 1 && s[0] == '.')
			continue;
		if (len == 2 && s[0] == '.' && s[1] == '.') {   /* drop the last component ("/.." is "/") */
			while (k > 0 && out[k - 1] != '/')
				k--;
			if (k > 0)
				k--;
			continue;
		}
		out[k++] = '/';
		memcpy(out + k, s, len);
		k += len;
	}
	if (!k)
		out[k++] = '/';
	out[k] = 0;
	return out;
}

enum { ST_SYS, ST_BUNDLE, ST_HOME };

/* Store of a path; *norm gets the normalized path (malloc'ed), *rel the part
 * after the store's root ("" for the root itself; the whole path for ST_SYS). */
static int route(const char *path, char **norm, const char **rel)
{
	char *p = vfs_normalize(path);
	size_t h = strlen(IOS_HOME), b = strlen(BUNDLE_NAME);
	*norm = p;
	*rel = p;
	if (strncmp(p, IOS_HOME, h) != 0 || (p[h] != 0 && p[h] != '/'))
		return ST_SYS;
	if (!p[h]) {
		*rel = p + h;
		return ST_HOME;
	}
	const char *r = p + h + 1;
	if (strncmp(r, BUNDLE_NAME, b) == 0 && (r[b] == 0 || r[b] == '/')) {
		*rel = r[b] ? r + b + 1 : r + b;
		return ST_BUNDLE;
	}
	*rel = r;
	return ST_HOME;
}

/* root + "/" + rel into out; 0 when it does not fit */
static int join(char *out, size_t n, const char *root, const char *rel)
{
	int k = rel[0] ? snprintf(out, n, "%s/%s", root, rel) : snprintf(out, n, "%s", root);
	return k > 0 && (size_t)k < n;
}

/* parent of a store-relative path ("" for a top-level name), into out */
static void rel_parent(const char *rel, char *out, size_t n)
{
	const char *s = strrchr(rel, '/');
	size_t len = s ? (size_t)(s - rel) : 0;
	if (len >= n)
		len = n - 1;
	memcpy(out, rel, len);
	out[len] = 0;
}

/* ---- times --------------------------------------------------------------------- */

/* days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant's days_from_civil) */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
	y -= m <= 2;
	int era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

/* sceIoGetstat's times are UTC */
static int64_t sce_time(const SceDateTime *t)
{
	if (t->month < 1 || t->month > 12)
		return BUNDLE_MTIME;
	return days_from_civil(t->year, t->month, t->day) * 86400 + t->hour * 3600 + t->minute * 60 + t->second;
}

/* ---- host listings ----------------------------------------------------------------- */

typedef struct {
	char *name;
	uint8_t dir;
	uint32_t size;
} hentry;

static int hentry_cmp(const void *a, const void *b)
{
	return strcmp(((const hentry *)a)->name, ((const hentry *)b)->name);
}

/* Entries of a Vita folder sorted by name (without . and ..), or -1 when it
 * cannot be opened. */
static int host_list(const char *host, hentry **out)
{
	*out = NULL;
	SceUID d = sceIoDopen(host);
	if (d < 0)
		return -1;
	int n = 0, cap = 0;
	hentry *e = NULL;
	SceIoDirent ent;
	for (;;) {
		memset(&ent, 0, sizeof(ent));
		if (sceIoDread(d, &ent) <= 0)
			break;
		if (!ent.d_name[0] || strcmp(ent.d_name, ".") == 0 || strcmp(ent.d_name, "..") == 0)
			continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 32;
			e = realloc(e, cap * sizeof(*e));
		}
		e[n].name = strdup(ent.d_name);
		e[n].dir = SCE_S_ISDIR(ent.d_stat.st_mode) ? 1 : 0;
		e[n].size = (uint32_t)ent.d_stat.st_size;
		n++;
	}
	sceIoDclose(d);
	if (n > 1)
		qsort(e, n, sizeof(*e), hentry_cmp);
	*out = e;
	return n;
}

static void free_entries(hentry *e, int n)
{
	for (int i = 0; i < n; i++)
		free(e[i].name);
	free(e);
}

/* ---- bundle: listings read once, exact names --------------------------------------------- */

typedef struct bdir {
	struct bdir *next;   /* hash chain */
	char *rel;           /* "" for the bundle folder */
	int count;           /* -1: not readable as a folder */
	hentry *e;           /* sorted by strcmp */
} bdir;

#define BDIR_BUCKETS 256
static bdir *bdirs[BDIR_BUCKETS];

static uint32_t fnv(const char *s, size_t n)
{
	uint32_t h = 0x811c9dc5u;
	for (size_t i = 0; i < n; i++)
		h = (h ^ (uint8_t)s[i]) * 0x01000193u;
	return h;
}

/* listing of a bundle folder (rel of rel_len bytes), cached */
static bdir *bundle_listing(const char *rel, size_t rel_len)
{
	uint32_t slot = fnv(rel, rel_len) & (BDIR_BUCKETS - 1);
	for (bdir *d = bdirs[slot]; d; d = d->next)
		if (strlen(d->rel) == rel_len && memcmp(d->rel, rel, rel_len) == 0)
			return d;
	bdir *d = calloc(1, sizeof(*d));
	d->rel = malloc(rel_len + 1);
	memcpy(d->rel, rel, rel_len);
	d->rel[rel_len] = 0;
	char host[HOST_MAX];
	d->count = join(host, sizeof(host), bundle_root, d->rel) ? host_list(host, &d->e) : -1;
	d->next = bdirs[slot];
	bdirs[slot] = d;
	return d;
}

static const hentry *bdir_find(const bdir *d, const char *name)
{
	if (d->count <= 0)
		return NULL;
	hentry key = { .name = (char *)name };
	return bsearch(&key, d->e, d->count, sizeof(hentry), hentry_cmp);
}

/* entry of a non-empty bundle path, every component with its exact case; NULL when absent */
static const hentry *bundle_find(const char *rel)
{
	char name[256];
	const bdir *d = bundle_listing("", 0);
	const char *p = rel;
	for (;;) {
		const char *slash = strchr(p, '/');
		size_t len = slash ? (size_t)(slash - p) : strlen(p);
		if (len >= sizeof(name))
			return NULL;
		memcpy(name, p, len);
		name[len] = 0;
		const hentry *e = bdir_find(d, name);
		if (!e || !slash)
			return e;
		if (!e->dir)
			return NULL;
		d = bundle_listing(rel, (size_t)(slash - rel));
		p = slash + 1;
	}
}

/* 1 for the bundle folder or a folder in it, 2 for a file, 0 when absent */
static int bundle_kind(const char *rel, const hentry **out)
{
	if (out)
		*out = NULL;
	if (!rel[0])
		return bundle_listing("", 0)->count >= 0 ? 1 : 0;
	const hentry *e = bundle_find(rel);
	if (out)
		*out = e;
	return e ? (e->dir ? 1 : 2) : 0;
}

/* ---- home -------------------------------------------------------------------------- */

/* type of a home path (VFS_NONE / VFS_FILE / VFS_DIR) and its stat */
static int home_type(const char *rel, SceIoStat *out)
{
	char host[HOST_MAX];
	SceIoStat s;
	if (!join(host, sizeof(host), home_root, rel) || sceIoGetstat(host, &s) < 0)
		return VFS_NONE;
	if (out)
		*out = s;
	return SCE_S_ISDIR(s.st_mode) ? VFS_DIR : VFS_FILE;
}

/* names in a home folder (excludes the virtual bundle directory) */
static int home_children(const char *rel, hentry **e)
{
	char host[HOST_MAX];
	*e = NULL;
	if (!join(host, sizeof(host), home_root, rel))
		return -1;
	int n = host_list(host, e);
	if (n > 0 && !rel[0]) {
		int k = 0;
		for (int i = 0; i < n; i++) {
			if (strcmp((*e)[i].name, BUNDLE_NAME) == 0)
				free((*e)[i].name);
			else
				(*e)[k++] = (*e)[i];
		}
		n = k;
	}
	return n;
}

/* mkdir -p of a Vita path (device prefix kept) */
static void host_mkdirs(const char *host)
{
	char buf[HOST_MAX];
	snprintf(buf, sizeof(buf), "%s", host);
	char *colon = strchr(buf, ':');
	for (char *p = colon ? colon + 1 : buf; *p; p++) {
		if (*p == '/' && p > buf && p[-1] != ':') {
			*p = 0;
			sceIoMkdir(buf, 0777);
			*p = '/';
		}
	}
	sceIoMkdir(buf, 0777);
}

/* ---- setup ------------------------------------------------------------------------- */

static void copy_root(char *dst, const char *src)
{
	snprintf(dst, HOST_MAX, "%s", src ? src : "");
	size_t n = strlen(dst);
	while (n > 1 && dst[n - 1] == '/' && dst[n - 2] != ':')
		dst[--n] = 0;
}

void vfs_init(const char *bundle_dir, const char *home_dir)
{
	copy_root(bundle_root, bundle_dir);
	copy_root(home_root, home_dir);
	host_mkdirs(home_root);
	char host[HOST_MAX];
	for (unsigned i = 0; i < sizeof(home_dirs) / sizeof(home_dirs[0]); i++)
		if (join(host, sizeof(host), home_root, home_dirs[i]))
			sceIoMkdir(host, 0777);
	inited = 1;
	const bdir *root = bundle_listing("", 0);
	tlog("vfs: bundle %s (%d entries), home %s", bundle_root, root->count, home_root);
}

static int ready(void)
{
	if (!inited)
		tlog("vfs: used before vfs_init");
	return inited;
}

/* ---- queries ------------------------------------------------------------------------- */

/* ---- overrides: bundle files served from another Vita file ------------------------ */

#define MAX_OVERRIDES 16
static struct {
	char rel[128];
	char host[HOST_MAX];
} overrides[MAX_OVERRIDES];
static int noverrides;

void vfs_override(const char *rel, const char *host)
{
	for (int i = 0; i < noverrides; i++)
		if (!strcmp(overrides[i].rel, rel)) {
			snprintf(overrides[i].host, sizeof(overrides[i].host), "%s", host);
			return;
		}
	if (noverrides == MAX_OVERRIDES || strlen(rel) >= sizeof(overrides[0].rel))
		return;
	snprintf(overrides[noverrides].rel, sizeof(overrides[0].rel), "%s", rel);
	snprintf(overrides[noverrides].host, sizeof(overrides[0].host), "%s", host);
	noverrides++;
}

static const char *override_of(const char *rel)
{
	for (int i = 0; i < noverrides; i++)
		if (!strcmp(overrides[i].rel, rel))
			return overrides[i].host;
	return NULL;
}

int vfs_host_path(const char *ios_path, char *out, size_t n)
{
	if (!ready())
		return 0;
	char *norm;
	const char *rel;
	int store = route(ios_path, &norm, &rel), ok = 0;
	const char *o = store == ST_BUNDLE ? override_of(rel) : NULL;
	if (o)
		ok = snprintf(out, n, "%s", o) < (int)n;
	else if (store == ST_BUNDLE)
		ok = bundle_kind(rel, NULL) && join(out, n, bundle_root, rel);
	else if (store == ST_HOME)
		ok = join(out, n, home_root, rel);
	free(norm);
	return ok;
}

int vfs_stat(const char *ios_path, vfs_stat_t *st)
{
	memset(st, 0, sizeof(*st));
	if (!ready())
		return -1;
	char *norm;
	const char *rel;
	int store = route(ios_path, &norm, &rel), ok = 0;
	if (store == ST_BUNDLE) {
		const hentry *e;
		int kind = bundle_kind(rel, &e);
		if (kind == 1) {   /* a folder: 34 bytes per entry, . and .. included (HFS+) */
			const bdir *d = bundle_listing(rel, strlen(rel));
			st->type = VFS_DIR;
			st->size = 34u * (uint32_t)((d->count > 0 ? d->count : 0) + 2);
		} else if (kind == 2) {
			st->type = VFS_FILE;
			st->size = e->size;
			const char *o = override_of(rel);
			SceIoStat os;
			if (o && sceIoGetstat(o, &os) >= 0)
				st->size = (uint64_t)os.st_size;
			else if (!e->size) {   /* a listing without sizes: ask the file */
				char host[HOST_MAX];
				SceIoStat s;
				if (join(host, sizeof(host), bundle_root, rel) && sceIoGetstat(host, &s) >= 0)
					st->size = (uint64_t)s.st_size;
			}
		}
		st->mtime = BUNDLE_MTIME;
		ok = kind != 0;
	} else if (store == ST_HOME) {
		SceIoStat s;
		int t = home_type(rel, &s);
		if (t == VFS_DIR) {
			hentry *e;
			int n = home_children(rel, &e);
			free_entries(e, n > 0 ? n : 0);
			st->size = 34u * (uint32_t)((n > 0 ? n : 0) + 2);
		} else if (t == VFS_FILE) {
			st->size = (uint64_t)s.st_size;
		}
		if (t != VFS_NONE)
			st->mtime = sce_time(&s.st_mtime);
		st->type = t;
		st->writable = 1;
		ok = t != VFS_NONE;
	} else {
		for (int i = 0; i < NPARENTS; i++) {
			if (strcmp(rel, home_parents[i]) == 0) {
				st->type = VFS_DIR;
				st->size = 102;
				st->mtime = BUNDLE_MTIME;
				ok = 1;
			}
		}
	}
	free(norm);
	if (!ok)
		memset(st, 0, sizeof(*st));
	return ok ? 0 : -1;
}

/* ---- whole files ---------------------------------------------------------------------- */

static uint8_t *read_host(const char *host, uint32_t *size)
{
	SceUID fd = sceIoOpen(host, SCE_O_RDONLY, 0);
	if (fd < 0)
		return NULL;
	SceOff end = sceIoLseek(fd, 0, SCE_SEEK_END);
	if (end < 0 || end > 0x7fffffff || sceIoLseek(fd, 0, SCE_SEEK_SET) < 0) {
		sceIoClose(fd);
		return NULL;
	}
	uint32_t n = (uint32_t)end, got = 0;
	uint8_t *buf = malloc(n + 1);
	while (buf && got < n) {
		SceSSize r = sceIoRead(fd, buf + got, n - got);
		if (r <= 0)
			break;
		got += (uint32_t)r;
	}
	sceIoClose(fd);
	if (!buf || got != n) {
		free(buf);
		return NULL;
	}
	buf[n] = 0;
	if (size)
		*size = n;
	return buf;
}

uint8_t *vfs_read_all(const char *ios_path, uint32_t *size)
{
	vfs_stat_t st;
	char host[HOST_MAX];
	if (size)
		*size = 0;
	if (vfs_stat(ios_path, &st) < 0 || st.type != VFS_FILE || !vfs_host_path(ios_path, host, sizeof(host)))
		return NULL;
	return read_host(host, size);
}

uint8_t *vfs_read_all_blocking(const char *ios_path, uint32_t *size)
{
	vfs_stat_t st;
	char host[HOST_MAX];
	if (size)
		*size = 0;
	if (vfs_stat(ios_path, &st) < 0 || st.type != VFS_FILE || !vfs_host_path(ios_path, host, sizeof(host)))
		return NULL;
	uint8_t *bytes;
	HLE_BLOCKING(bytes = read_host(host, size));   /* only sceIo calls and malloc */
	return bytes;
}

static int write_host(const char *host, const void *data, uint32_t size)
{
	if (vfs_changed)
		vfs_changed(host);
	sceIoRemove(host);   /* Vita3K ignores SCE_O_TRUNC */
	SceUID fd = sceIoOpen(host, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
	if (fd < 0)
		return -1;
	uint32_t done = 0;
	while (done < size) {
		SceSSize w = sceIoWrite(fd, (const uint8_t *)data + done, size - done);
		if (w <= 0)
			break;
		done += (uint32_t)w;
	}
	sceIoClose(fd);
	return done == size ? 0 : -1;
}

int vfs_write_all(const char *ios_path, const void *data, uint32_t size, int atomic)
{
	if (!ready())
		return -1;
	char *norm;
	const char *rel;
	char host[HOST_MAX], parent[HOST_MAX], tmp[HOST_MAX + 8];
	int ret = -1;
	if (route(ios_path, &norm, &rel) != ST_HOME || !rel[0] || !join(host, sizeof(host), home_root, rel))
		goto out;
	rel_parent(rel, parent, sizeof(parent));
	if (home_type(parent, NULL) != VFS_DIR || home_type(rel, NULL) == VFS_DIR)
		goto out;
	if (!atomic) {
		ret = write_host(host, data, size);
		goto out;
	}
	snprintf(tmp, sizeof(tmp), "%s.vfs~", host);
	if (write_host(tmp, data, size) < 0) {
		sceIoRemove(tmp);
		goto out;
	}
	sceIoRemove(host);   /* sceIoRename does not replace an existing file */
	if (sceIoRename(tmp, host) < 0) {
		ret = write_host(host, data, size);
		sceIoRemove(tmp);
		goto out;
	}
	ret = 0;
out:
	free(norm);
	return ret;
}

/* ---- listings ------------------------------------------------------------------------ */

static char **names_of(const hentry *e, int n, const char *extra, int *count)
{
	char **out = malloc((size_t)(n + 2) * sizeof(char *));
	int k = 0;
	for (int i = 0; i < n; i++)
		out[k++] = strdup(e[i].name);
	if (extra) {   /* app bundle in HOME's listing, in its sorted place */
		int at = 0;
		while (at < k && strcmp(out[at], extra) < 0)
			at++;
		memmove(out + at + 1, out + at, (size_t)(k - at) * sizeof(char *));
		out[at] = strdup(extra);
		k++;
	}
	*count = k;
	return out;
}

char **vfs_list(const char *ios_path, int *count)
{
	*count = 0;
	if (!ready())
		return NULL;
	char *norm;
	const char *rel;
	char **out = NULL;
	int store = route(ios_path, &norm, &rel);
	if (store == ST_BUNDLE) {
		if (bundle_kind(rel, NULL) == 1) {
			const bdir *d = bundle_listing(rel, strlen(rel));
			out = names_of(d->e, d->count > 0 ? d->count : 0, NULL, count);
		}
	} else if (store == ST_HOME) {
		if (home_type(rel, NULL) == VFS_DIR) {
			hentry *e;
			int n = home_children(rel, &e);
			out = names_of(e, n > 0 ? n : 0, rel[0] ? NULL : BUNDLE_NAME, count);
			free_entries(e, n > 0 ? n : 0);
		}
	} else {
		for (int i = 0; i < NPARENTS; i++) {
			if (strcmp(rel, home_parents[i]) != 0)
				continue;
			const char *next = i + 1 < NPARENTS ? home_parents[i + 1] : IOS_HOME;
			out = malloc(sizeof(char *));
			out[0] = strdup(strrchr(next, '/') + 1);
			*count = 1;
		}
	}
	free(norm);
	return out;
}

void vfs_free_list(char **names, int count)
{
	if (!names)
		return;
	for (int i = 0; i < count; i++)
		free(names[i]);
	free(names);
}

/* ---- changes (home only) ------------------------------------------------------------------ */

static int mkdir_rel(const char *rel, int intermediate)
{
	int t = home_type(rel, NULL);
	if (t != VFS_NONE)
		return t == VFS_DIR && intermediate ? 0 : -1;
	char parent[HOST_MAX], host[HOST_MAX];
	rel_parent(rel, parent, sizeof(parent));
	int pt = home_type(parent, NULL);
	if (pt == VFS_NONE) {
		if (!intermediate || !parent[0] || mkdir_rel(parent, 1) < 0)
			return -1;
	} else if (pt != VFS_DIR) {
		return -1;
	}
	if (!join(host, sizeof(host), home_root, rel))
		return -1;
	return sceIoMkdir(host, 0777) >= 0 ? 0 : -1;
}

int vfs_mkdir(const char *ios_path, int intermediate)
{
	if (!ready())
		return -1;
	char *norm;
	const char *rel;
	int ret = -1;
	if (route(ios_path, &norm, &rel) == ST_HOME)
		ret = mkdir_rel(rel, intermediate);
	free(norm);
	return ret;
}

static int remove_host(const char *host)
{
	SceIoStat s;
	if (sceIoGetstat(host, &s) < 0)
		return -1;
	if (!SCE_S_ISDIR(s.st_mode)) {
		if (vfs_changed)
			vfs_changed(host);
		return sceIoRemove(host) >= 0 ? 0 : -1;
	}
	hentry *e;
	int n = host_list(host, &e), ok = n >= 0;
	char child[HOST_MAX];
	for (int i = 0; i < n; i++) {
		if (snprintf(child, sizeof(child), "%s/%s", host, e[i].name) >= (int)sizeof(child) || remove_host(child) < 0)
			ok = 0;
	}
	free_entries(e, n > 0 ? n : 0);
	return ok && sceIoRmdir(host) >= 0 ? 0 : -1;
}

int vfs_remove(const char *ios_path)
{
	if (!ready())
		return -1;
	char *norm;
	const char *rel;
	char host[HOST_MAX];
	int ret = -1;
	if (route(ios_path, &norm, &rel) == ST_HOME && rel[0] && join(host, sizeof(host), home_root, rel))
		ret = remove_host(host);
	free(norm);
	return ret;
}

/* an existing target file (or empty folder) is replaced; a folder cannot go inside itself */
int vfs_rename(const char *from, const char *to)
{
	if (!ready())
		return -1;
	char *na, *nb;
	const char *a, *b;
	char ha[HOST_MAX], hb[HOST_MAX], parent[HOST_MAX];
	int ret = -1;
	int sa = route(from, &na, &a), sb = route(to, &nb, &b);
	if (sa != ST_HOME || sb != ST_HOME || !a[0] || !b[0])
		goto out;
	int ta = home_type(a, NULL);
	if (ta == VFS_NONE)
		goto out;
	if (strcmp(a, b) == 0) {
		ret = 0;
		goto out;
	}
	size_t la = strlen(a);
	if (ta == VFS_DIR && strncmp(b, a, la) == 0 && b[la] == '/')
		goto out;
	rel_parent(b, parent, sizeof(parent));
	if (home_type(parent, NULL) != VFS_DIR || !join(ha, sizeof(ha), home_root, a) || !join(hb, sizeof(hb), home_root, b))
		goto out;
	int tb = home_type(b, NULL);
	if (tb != VFS_NONE) {
		if (tb != ta)
			goto out;
		if (tb == VFS_DIR) {
			hentry *e;
			int n = home_children(b, &e);
			free_entries(e, n > 0 ? n : 0);
			if (n != 0)
				goto out;
		}
		if (remove_host(hb) < 0)
			goto out;
	}
	if (vfs_changed) {
		vfs_changed(ha);
		vfs_changed(hb);
	}
	ret = sceIoRename(ha, hb) >= 0 ? 0 : -1;
out:
	free(na);
	free(nb);
	return ret;
}
