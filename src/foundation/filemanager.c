/*
 * NSFileManager HLE over the virtual file system.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "objc.h"

enum {
	ERR_NO_SUCH_FILE = 4, ERR_READ_UNKNOWN = 256, ERR_READ_NO_SUCH_FILE = 260, ERR_WRITE_UNKNOWN = 512,
	ERR_WRITE_NO_PERMISSION = 513, ERR_WRITE_FILE_EXISTS = 516,
};
enum { E_PERM = 1, E_NOENT = 2, E_ACCES = 13, E_EXIST = 17, E_NOTDIR = 20 };

#define C(s) nsstr_const(s)

/* NSString *const NSFileModificationDate (X line) */
char fm_modification_date[4] __attribute__((aligned(4)));

/* the file system attribute keys (X lines) */
uint32_t hle_NSFileSystemSize, hle_NSFileSystemFreeSize;

void fm_init(void)
{
	hle_NSFileSystemSize = nsstr_const("NSFileSystemSize");
	hle_NSFileSystemFreeSize = nsstr_const("NSFileSystemFreeSize");
	uint32_t s = C("NSFileModificationDate");
	memcpy(fm_modification_date, &s, 4);
}

/* ---- helpers --------------------------------------------------------------------------- */

static void put_word(void *p, uint32_t v)
{
	if (p)
		memcpy(p, &v, 4);
}

static id ns_dict(const id *keys, const id *vals, int n)
{
	return MSG(CLS("NSDictionary"), S("dictionaryWithObjects:forKeys:count:"), (uint32_t)(uintptr_t)vals,
	           (uint32_t)(uintptr_t)keys, (uint32_t)n);
}

static id ns_array(const id *items, int n)
{
	return MSG(CLS("NSArray"), S("arrayWithObjects:count:"), (uint32_t)(uintptr_t)items, (uint32_t)n);
}

/* an NSArray of NSStrings of the names, freeing the list */
static id names_array(char **names, int count)
{
	id *items = malloc((size_t)(count + 1) * sizeof(id));
	for (int k = 0; k < count; k++)
		items[k] = nsstr(names[k]);
	id a = ns_array(items, count);
	free(items);
	vfs_free_list(names, count);
	return a;
}

/* the normalized path of an NSString (malloc'ed), or NULL */
static char *norm(id path)
{
	const char *s = nsstr_utf8(path);
	return s ? vfs_normalize(s) : NULL;
}

/* inside the home (HOME itself too), not in the bundle */
static int in_home(const char *p)
{
	size_t h = strlen(IOS_HOME), b = strlen(IOS_BUNDLE);
	if (strncmp(p, IOS_HOME, h) != 0 || (p[h] && p[h] != '/'))
		return 0;
	return !(strncmp(p, IOS_BUNDLE, b) == 0 && (!p[b] || p[b] == '/'));
}

static int writable(const char *p) { return p && in_home(p) && strcmp(p, IOS_HOME) != 0; }

/* type of a path (VFS_NONE when absent or NULL) */
static int type_of(const char *p)
{
	vfs_stat_t st;
	return p && vfs_stat(p, &st) == 0 ? st.type : VFS_NONE;
}

static int exists(const char *p) { return type_of(p) != VFS_NONE; }

static char *parent_of(const char *p)
{
	const char *s = strrchr(p, '/');
	return s && s != p ? strndup(p, (size_t)(s - p)) : strdup("/");
}

/* dir + "/" + name, malloc'ed */
static char *path_join(const char *dir, const char *name)
{
	size_t dl = strlen(dir), nl = strlen(name);
	char *p = malloc(dl + nl + 2);
	snprintf(p, dl + nl + 2, "%s/%s", strcmp(dir, "/") ? dir : "", name);
	return p;
}

static const char *posix_text(int e)
{
	switch (e) {
	case E_PERM: return "Operation not permitted";
	case E_NOENT: return "No such file or directory";
	case E_ACCES: return "Permission denied";
	case E_EXIST: return "File exists";
	case E_NOTDIR: return "Not a directory";
	default: return "";
	}
}

static id ns_error(const char *domain, int code, id info)
{
	return MSG(CLS("NSError"), S("errorWithDomain:code:userInfo:"), C(domain), (uint32_t)code, info);
}

/* extra userInfo entries (copy and move: source, variant, destination) */
typedef struct {
	id keys[3], vals[3];
	int n;
} extras;

static void copy_move_extras(extras *x, const char *src, const char *dst, const char *variant)
{
	id v = C(variant);
	x->keys[0] = C("NSSourceFilePathErrorKey");
	x->vals[0] = nsstr(src);
	x->keys[1] = C("NSUserStringVariant");
	x->vals[1] = ns_array(&v, 1);
	x->keys[2] = C("NSDestinationFilePath");
	x->vals[2] = nsstr(dst);
	x->n = 3;
}

/* NSCocoaErrorDomain error with NSFilePath, the extras and an NSPOSIXErrorDomain NSUnderlyingError */
static id file_error(int code, const char *path, int err_no, const extras *x)
{
	id keys[6], vals[6];
	int n = 0;
	if (path) {
		keys[n] = C("NSFilePath");
		vals[n++] = nsstr(path);
	}
	for (int k = 0; x && k < x->n; k++) {
		keys[n] = x->keys[k];
		vals[n++] = x->vals[k];
	}
	if (err_no) {
		char msg[96];
		snprintf(msg, sizeof(msg), "The operation couldn\xe2\x80\x99t be completed. %s", posix_text(err_no));
		id lk = C("NSLocalizedDescription"), lv = nsstr(msg);
		keys[n] = C("NSUnderlyingError");
		vals[n++] = ns_error("NSPOSIXErrorDomain", err_no, ns_dict(&lk, &lv, 1));
	}
	return ns_error("NSCocoaErrorDomain", code, n ? ns_dict(keys, vals, n) : 0);
}

/* the failure of a method with an NSError ** argument: NO, and the error when asked for */
static signed char fail(void *err_out, int code, const char *path, int err_no, const extras *x)
{
	if (err_out)
		put_word(err_out, file_error(code, path, err_no, x));
	return 0;
}

/* ---- the manager -------------------------------------------------------------------------- */

static id manager;

id fm_m_default(id self, SEL _cmd)
{
	(void)_cmd;
	if (!manager) {
		manager = objc_alloc(self);
		objc_make_immortal(manager);
	}
	return manager;
}

signed char fm_m_exists(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	signed char r = exists(p);
	free(p);
	return r;
}

signed char fm_m_exists_dir(id self, SEL _cmd, id path, void *is_dir)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	int t = type_of(p);
	free(p);
	if (t != VFS_NONE && is_dir)
		*(signed char *)is_dir = t == VFS_DIR;
	return t != VFS_NONE;
}

signed char fm_m_readable(id self, SEL _cmd, id path) { return fm_m_exists(self, _cmd, path); }

signed char fm_m_writable(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	signed char r = exists(p) && in_home(p);
	free(p);
	return r;
}

signed char fm_m_deletable(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	signed char r = exists(p) && writable(p);
	free(p);
	return r;
}

signed char fm_m_executable(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	int t = type_of(p);
	signed char r = t == VFS_DIR || (t == VFS_FILE && strcmp(p, IOS_EXECUTABLE) == 0);
	free(p);
	return r;
}

id fm_m_contents_dir(id self, SEL _cmd, id path, void *err)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	if (!p) {
		fail(err, ERR_READ_NO_SUCH_FILE, NULL, E_NOENT, NULL);
		return 0;
	}
	int count;
	char **names = vfs_list(p, &count);
	id r = 0;
	if (names)
		r = names_array(names, count);
	else if (exists(p))
		fail(err, ERR_READ_UNKNOWN, p, E_NOTDIR, NULL);
	else
		fail(err, ERR_READ_NO_SUCH_FILE, p, E_NOENT, NULL);
	free(p);
	return r;
}

id fm_m_directory_contents(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	int count = 0;
	char **names = p ? vfs_list(p, &count) : NULL;
	free(p);
	return names ? names_array(names, count) : 0;
}

/* every path under a folder, relative to it, parents before children */
static void walk(const char *dir, const char *rel, id out)
{
	int count;
	char **names = vfs_list(dir, &count);
	for (int k = 0; names && k < count; k++) {
		char *r = rel ? path_join(rel, names[k]) : strdup(names[k]), *full = path_join(dir, names[k]);
		MSG(out, S("addObject:"), nsstr(r));
		if (type_of(full) == VFS_DIR)
			walk(full, r, out);
		free(r);
		free(full);
	}
	vfs_free_list(names, count);
}

static id subpaths(const char *p)
{
	id out = MSG(CLS("NSMutableArray"), S("array"));
	walk(p, NULL, out);
	return MSG(CLS("NSArray"), S("arrayWithArray:"), out);
}

id fm_m_subpaths_error(id self, SEL _cmd, id path, void *err)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	int t = type_of(p);
	id r = 0;
	if (t == VFS_DIR)
		r = subpaths(p);
	else
		fail(err, t ? ERR_READ_UNKNOWN : ERR_READ_NO_SUCH_FILE, p, t ? E_NOTDIR : E_NOENT, NULL);
	free(p);
	return r;
}

id fm_m_subpaths(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	id r = type_of(p) == VFS_DIR ? subpaths(p) : 0;
	free(p);
	return r;
}

signed char fm_m_create_dir(id self, SEL _cmd, id path, signed char inter, id attrs, void *err)
{
	(void)self;
	(void)_cmd;
	(void)attrs;
	char *p = norm(path), *parent = NULL;
	signed char r;
	int t, pt;
	if (!p) {
		r = fail(err, ERR_NO_SUCH_FILE, NULL, E_NOENT, NULL);
	} else if ((t = type_of(p)) != VFS_NONE) {
		r = t == VFS_DIR && inter ? 1 : fail(err, ERR_WRITE_FILE_EXISTS, p, E_EXIST, NULL);
	} else if (!writable(p)) {
		r = fail(err, ERR_WRITE_NO_PERMISSION, p, E_PERM, NULL);
	} else if ((pt = type_of(parent = parent_of(p))) == VFS_NONE && !inter) {
		r = fail(err, ERR_NO_SUCH_FILE, p, E_NOENT, NULL);
	} else if (pt != VFS_NONE && pt != VFS_DIR) {
		r = fail(err, ERR_WRITE_UNKNOWN, p, E_NOTDIR, NULL);
	} else {
		r = vfs_mkdir(p, inter != 0) == 0 ? 1 : fail(err, ERR_WRITE_UNKNOWN, p, E_NOENT, NULL);
	}
	free(p);
	free(parent);
	return r;
}

signed char fm_m_create_dir_old(id self, SEL _cmd, id path, id attrs)
{
	(void)self;
	(void)_cmd;
	(void)attrs;
	char *p = norm(path);
	signed char r = writable(p) && !exists(p) && vfs_mkdir(p, 0) == 0;
	free(p);
	return r;
}

signed char fm_m_create_file(id self, SEL _cmd, id path, id data, id attrs)
{
	(void)self;
	(void)_cmd;
	(void)attrs;
	char *p = norm(path);
	signed char r = 0;
	if (writable(p) && type_of(p) != VFS_DIR) {
		uint32_t n = data ? MSG(data, S("length")) : 0;
		const void *bytes = n ? (const void *)(uintptr_t)MSG(data, S("bytes")) : "";
		r = vfs_write_all(p, bytes, n, 1) == 0;
	}
	free(p);
	return r;
}

id fm_m_contents_at(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	uint32_t n = 0;
	uint8_t *bytes = p ? vfs_read_all(p, &n) : NULL;
	free(p);
	if (!bytes)
		return 0;
	id d = MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)bytes, n);
	free(bytes);
	return d;
}

signed char fm_m_contents_equal(id self, SEL _cmd, id a, id b)
{
	(void)self;
	(void)_cmd;
	char *x = norm(a), *y = norm(b);
	uint32_t nx = 0, ny = 0;
	uint8_t *bx = x ? vfs_read_all(x, &nx) : NULL, *by = y ? vfs_read_all(y, &ny) : NULL;
	signed char r = bx && by && nx == ny && memcmp(bx, by, nx) == 0;
	free(x);
	free(y);
	free(bx);
	free(by);
	return r;
}

/* copy a file or a folder tree into the home */
static int copy_tree(const char *src, const char *dst)
{
	int t = type_of(src);
	if (t == VFS_NONE)
		return 0;
	if (t == VFS_DIR) {
		if (vfs_mkdir(dst, 0) < 0)
			return 0;
		int count, ok = 1;
		char **names = vfs_list(src, &count);
		for (int k = 0; names && k < count && ok; k++) {
			char *s = path_join(src, names[k]), *d = path_join(dst, names[k]);
			ok = copy_tree(s, d);
			free(s);
			free(d);
		}
		vfs_free_list(names, count);
		return ok;
	}
	uint32_t n = 0;
	uint8_t *bytes = vfs_read_all(src, &n);
	int ok = bytes && vfs_write_all(dst, bytes, n, 0) == 0;
	free(bytes);
	return ok;
}

signed char fm_m_copy(id self, SEL _cmd, id from, id to, void *err)
{
	(void)self;
	(void)_cmd;
	char *src = norm(from), *dst = norm(to), *parent = NULL;
	extras x = { .n = 0 };
	signed char r;
	if (!src || !dst) {
		r = fail(err, ERR_NO_SUCH_FILE, src ? src : dst, E_NOENT, NULL);
	} else {
		copy_move_extras(&x, src, dst, "Copy");
		if (!exists(src)) {
			r = fail(err, ERR_READ_NO_SUCH_FILE, src, E_NOENT, &x);
		} else if (exists(dst)) {
			r = fail(err, ERR_WRITE_FILE_EXISTS, dst, E_EXIST, &x);
		} else if (!writable(dst)) {
			r = fail(err, ERR_WRITE_NO_PERMISSION, dst, E_PERM, &x);
		} else if (type_of(parent = parent_of(dst)) != VFS_DIR) {
			r = fail(err, ERR_NO_SUCH_FILE, dst, E_NOENT, &x);
		} else if (copy_tree(src, dst)) {
			r = 1;
		} else {
			vfs_remove(dst);
			r = fail(err, ERR_WRITE_UNKNOWN, dst, E_PERM, &x);
		}
	}
	free(src);
	free(dst);
	free(parent);
	return r;
}

signed char fm_m_move(id self, SEL _cmd, id from, id to, void *err)
{
	(void)self;
	(void)_cmd;
	char *src = norm(from), *dst = norm(to), *parent = NULL;
	extras x = { .n = 0 };
	signed char r;
	if (!src || !dst) {
		r = fail(err, ERR_NO_SUCH_FILE, src ? src : dst, E_NOENT, NULL);
	} else {
		copy_move_extras(&x, src, dst, "Move");
		if (!exists(src))
			r = fail(err, ERR_NO_SUCH_FILE, src, E_NOENT, &x);
		else if (exists(dst))
			r = fail(err, ERR_WRITE_FILE_EXISTS, dst, E_EXIST, &x);
		else if (!writable(src) || !writable(dst))
			r = fail(err, ERR_WRITE_NO_PERMISSION, writable(src) ? dst : src, E_PERM, &x);
		else if (type_of(parent = parent_of(dst)) != VFS_DIR)
			r = fail(err, ERR_NO_SUCH_FILE, dst, E_NOENT, &x);
		else
			r = vfs_rename(src, dst) == 0 ? 1 : fail(err, ERR_WRITE_UNKNOWN, src, E_PERM, &x);
	}
	free(src);
	free(dst);
	free(parent);
	return r;
}

signed char fm_m_remove(id self, SEL _cmd, id path, void *err)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	signed char r;
	if (!exists(p)) {
		extras x = { .n = 0 };
		if (p) {
			id v = C("Remove");
			x.keys[0] = C("NSUserStringVariant");
			x.vals[0] = ns_array(&v, 1);
			x.n = 1;
		}
		r = fail(err, ERR_NO_SUCH_FILE, p, E_NOENT, &x);
	} else if (!writable(p)) {
		r = fail(err, ERR_WRITE_NO_PERMISSION, p, E_PERM, NULL);
	} else {
		r = vfs_remove(p) == 0 ? 1 : fail(err, ERR_WRITE_UNKNOWN, p, E_PERM, NULL);
	}
	free(p);
	return r;
}

static id number_u64(uint64_t v)
{
	return MSG(CLS("NSNumber"), S("numberWithUnsignedLongLong:"), (uint32_t)v, (uint32_t)(v >> 32));
}

/* the attribute dictionary of an existing path */
static id attributes(const char *p, const vfs_stat_t *st)
{
	int dir = st->type == VFS_DIR;
	id date = MSG(CLS("NSDate"), S("dateWithTimeIntervalSinceReferenceDate:"), W_DOUBLE((double)st->mtime - 978307200.0));
	uint32_t ino = 0;
	for (const uint8_t *c = (const uint8_t *)p; *c; c++)
		ino = ino * 31 + *c;
	id keys[] = {
		C("NSFileType"), C("NSFileSize"), C("NSFileModificationDate"), C("NSFileCreationDate"),
		C("NSFilePosixPermissions"), C("NSFileReferenceCount"), C("NSFileOwnerAccountName"),
		C("NSFileGroupOwnerAccountName"), C("NSFileOwnerAccountID"), C("NSFileGroupOwnerAccountID"),
		C("NSFileSystemNumber"), C("NSFileSystemFileNumber"), C("NSFileExtensionHidden"), C("NSFileProtectionKey"),
	};
	id vals[] = {
		dir ? C("NSFileTypeDirectory") : C("NSFileTypeRegular"),
		number_u64(st->size),
		date,
		date,
		MSG(CLS("NSNumber"), S("numberWithUnsignedShort:"), dir ? 0755u : 0644u),
		number_u64(dir ? 2 : 1),
		C("mobile"),
		C("mobile"),
		MSG(CLS("NSNumber"), S("numberWithUnsignedLong:"), 501u),
		MSG(CLS("NSNumber"), S("numberWithUnsignedLong:"), 501u),
		MSG(CLS("NSNumber"), S("numberWithInt:"), 16777218u),
		MSG(CLS("NSNumber"), S("numberWithUnsignedLong:"), ino),
		MSG(CLS("NSNumber"), S("numberWithBool:"), 0u),
		C("NSFileProtectionCompleteUntilFirstUserAuthentication"),
	};
	return ns_dict(keys, vals, (int)(sizeof(keys) / sizeof(keys[0])));
}

id fm_m_attributes(id self, SEL _cmd, id path, void *err)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	vfs_stat_t st;
	id r = 0;
	if (p && vfs_stat(p, &st) == 0)
		r = attributes(p, &st);
	else
		fail(err, ERR_READ_NO_SUCH_FILE, p, E_NOENT, NULL);
	free(p);
	return r;
}

id fm_m_file_attributes(id self, SEL _cmd, id path, signed char traverse)
{
	(void)self;
	(void)_cmd;
	(void)traverse;
	char *p = norm(path);
	vfs_stat_t st;
	id r = p && vfs_stat(p, &st) == 0 ? attributes(p, &st) : 0;
	free(p);
	return r;
}

id fm_m_fs_attributes(id self, SEL _cmd, id path, void *err)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	id r = 0;
	if (!exists(p)) {
		fail(err, ERR_READ_NO_SUCH_FILE, p, E_NOENT, NULL);
	} else {   /* a 16 GB device with 8 GB free */
		id keys[] = { C("NSFileSystemSize"), C("NSFileSystemFreeSize"), C("NSFileSystemNodes"), C("NSFileSystemFreeNodes"),
		              C("NSFileSystemNumber") };
		id vals[] = { number_u64(16ull << 30), number_u64(8ull << 30), number_u64(4194304), number_u64(2097152),
		              MSG(CLS("NSNumber"), S("numberWithInt:"), 16777218u) };
		r = ns_dict(keys, vals, 5);
	}
	free(p);
	return r;
}

signed char fm_m_set_attributes(id self, SEL _cmd, id attrs, id path, void *err)
{
	(void)self;
	(void)_cmd;
	(void)attrs;
	char *p = norm(path);
	signed char r = exists(p) ? 1 : fail(err, ERR_NO_SUCH_FILE, p, E_NOENT, NULL);
	free(p);
	return r;
}

id fm_m_cwd(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return C("/");
}

signed char fm_m_chdir(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	const char *s = nsstr_utf8(path);
	objc_warn_once("fm-chdir", "NSFileManager: changeCurrentDirectoryPath:%s not supported (the cwd stays /)", s ? s : "(nil)");
	return 0;
}

id fm_m_display_name(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	char *p = norm(path);
	if (!p)
		return 0;
	id r = nsstr(strcmp(p, "/") == 0 ? "/" : strrchr(p, '/') + 1);
	free(p);
	return r;
}

/* a C string that lives until the pool drains, like on iOS */
void *fm_m_fs_representation(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	const char *s = nsstr_utf8(path);
	if (!s)
		return NULL;
	id d = MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)s, (uint32_t)strlen(s) + 1);
	return (void *)(uintptr_t)MSG(d, S("bytes"));
}

id fm_m_delegate(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 0;
}

void fm_m_set_delegate(id self, SEL _cmd, id d)
{
	(void)self;
	(void)_cmd;
	(void)d;
}

/* ---- NSPathUtilities ------------------------------------------------------------------------ */

id hle_NSHomeDirectory(void) { return C(IOS_HOME); }
id hle_NSTemporaryDirectory(void) { return C(IOS_HOME "/tmp/"); }

/* NSSearchPathDirectory -> subpaths per domain (user: under HOME or "~") */
typedef struct {
	unsigned dir;
	const char *paths[4];
} search_dir;

static const search_dir USER[] = {
	{ 1, { "Applications" } }, { 2, { "Applications/Demos" } }, { 3, { "Developer/Applications" } },
	{ 4, { "Applications/Utilities" } }, { 5, { "Library" } }, { 6, { "Developer" } },
	{ 8, { "Library/Documentation" } }, { 9, { "Documents" } }, { 11, { "Library/Autosave Information" } },
	{ 12, { "Desktop" } }, { 13, { "Library/Caches" } }, { 14, { "Library/Application Support" } },
	{ 15, { "Downloads" } }, { 16, { "Library/Input Methods" } }, { 17, { "Movies" } }, { 18, { "Music" } },
	{ 19, { "Pictures" } }, { 21, { "Public" } }, { 22, { "Library/PreferencePanes" } },
	{ 100, { "Applications", "Applications/Utilities", "Developer/Applications", "Applications/Demos" } },
	{ 101, { "Library", "Developer" } },
};
static const search_dir LOCAL[] = {
	{ 1, { "Applications" } }, { 2, { "Applications/Demos" } }, { 3, { "Developer/Applications" } },
	{ 4, { "Applications/Utilities" } }, { 5, { "Library" } }, { 6, { "Developer" } }, { 7, { "Users" } },
	{ 8, { "Library/Documentation" } }, { 13, { "Library/Caches" } }, { 14, { "Library/Application Support" } },
	{ 16, { "Library/Input Methods" } }, { 22, { "Library/PreferencePanes" } },
	{ 100, { "Applications", "Applications/Utilities", "Developer/Applications", "Applications/Demos" } },
	{ 101, { "Library", "Developer" } },
};
static const search_dir NETWORK[] = {
	{ 1, { "Applications" } }, { 2, { "Applications/Demos" } }, { 4, { "Applications/Utilities" } }, { 5, { "Library" } },
	{ 7, { "Users" } }, { 8, { "Library/Documentation" } },
	{ 100, { "Applications", "Applications/Utilities", "Applications/Demos" } }, { 101, { "Library" } },
};
static const search_dir SYSTEM[] = {
	{ 1, { "Applications" } }, { 2, { "Applications/Demos" } }, { 4, { "Applications/Utilities" } }, { 5, { "Library" } },
	{ 6, { "Developer" } }, { 8, { "Library/Documentation" } }, { 10, { "Library/CoreServices" } },
	{ 13, { "Library/Caches" } }, { 14, { "Library/Application Support" } }, { 16, { "Library/Input Methods" } },
	{ 20, { "Library/Printers/PPDs" } }, { 22, { "Library/PreferencePanes" } },
	{ 100, { "Applications", "Applications/Utilities", "Applications/Demos" } }, { 101, { "Library", "Developer" } },
};

static void add_paths(id out, const search_dir *table, size_t n, unsigned dir, const char *prefix)
{
	char buf[256];
	for (size_t k = 0; k < n; k++) {
		if (table[k].dir != dir)
			continue;
		for (int j = 0; j < 4 && table[k].paths[j]; j++) {
			snprintf(buf, sizeof(buf), "%s/%s", prefix, table[k].paths[j]);
			MSG(out, S("addObject:"), nsstr(buf));
		}
	}
}

/* the paths in the order user, local, network, system (a mutable array) */
static id search_paths(unsigned dir, unsigned mask, int expand)
{
	id out = MSG(CLS("NSMutableArray"), S("array"));
	if (mask & 1)
		add_paths(out, USER, sizeof(USER) / sizeof(USER[0]), dir, expand ? IOS_HOME : "~");
	if (mask & 2)
		add_paths(out, LOCAL, sizeof(LOCAL) / sizeof(LOCAL[0]), dir, "");
	if (mask & 4)
		add_paths(out, NETWORK, sizeof(NETWORK) / sizeof(NETWORK[0]), dir, "/Network");
	if (mask & 8)
		add_paths(out, SYSTEM, sizeof(SYSTEM) / sizeof(SYSTEM[0]), dir, "/System");
	return out;
}

id hle_NSSearchPathForDirectoriesInDomains(unsigned int dir, unsigned int mask, signed char expand)
{
	return MSG(CLS("NSArray"), S("arrayWithArray:"), search_paths(dir, mask, expand != 0));
}

id fm_m_urls(id self, SEL _cmd, unsigned int dir, unsigned int mask)
{
	(void)self;
	(void)_cmd;
	id paths = search_paths(dir, mask, 1), urls = MSG(CLS("NSMutableArray"), S("array"));
	uint32_t n = MSG(paths, S("count"));
	for (uint32_t k = 0; k < n; k++)
		MSG(urls, S("addObject:"), MSG(CLS("NSURL"), S("fileURLWithPath:isDirectory:"), MSG(paths, S("objectAtIndex:"), k), 1u));
	return MSG(CLS("NSArray"), S("arrayWithArray:"), urls);
}
