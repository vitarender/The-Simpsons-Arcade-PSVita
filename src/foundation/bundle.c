/*
 * NSBundle / CFBundle HLE over the virtual file system.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "log.h"
#include "objc.h"

#define C(s) nsstr_const(s)

/* a .strings table: its dictionary (retained), or 0 when no file has it */
typedef struct strtab {
	struct strtab *next;
	char *name;
	id dict;
} strtab;

typedef struct {
	char *path;            /* normalized iOS path */
	int info_loaded;
	id info;               /* NSDictionary, retained */
	char **lproj;          /* .lproj folder names, preferred first */
	int nlproj, lproj_done;
	strtab *strings;
} bundle_st;

static id *bundles;        /* every bundle made, the main one first */
static int nbundles, cap_bundles;

static id bundle_new(const char *path)
{
	id b = objc_alloc(CLS("NSBundle"));
	objc_make_immortal(b);
	bundle_st *st = calloc(1, sizeof(*st));
	st->path = strdup(path);
	objc_set_state(b, st, NULL);   /* bundles live forever */
	if (nbundles == cap_bundles) {
		cap_bundles = cap_bundles ? cap_bundles * 2 : 8;
		bundles = realloc(bundles, (size_t)cap_bundles * sizeof(id));
	}
	bundles[nbundles++] = b;
	return b;
}

static id main_bundle(void)
{
	if (!nbundles)
		bundle_new(IOS_BUNDLE);
	return bundles[0];
}

/* state of a bundle (an NSBundle nobody made through us is the main one) */
static bundle_st *B(id self)
{
	bundle_st *st = objc_state(self);
	return st ? st : objc_state(main_bundle());
}

/* the bundle of a folder, or 0 when the path is not a folder */
static id bundle_at(const char *path)
{
	main_bundle();
	char *p = vfs_normalize(path);
	id found = 0;
	for (int k = 0; k < nbundles && !found; k++)
		if (strcmp(((bundle_st *)objc_state(bundles[k]))->path, p) == 0)
			found = bundles[k];
	vfs_stat_t st;
	if (!found && vfs_stat(p, &st) == 0 && st.type == VFS_DIR)
		found = bundle_new(p);
	free(p);
	return found;
}

/* "dir/name" (or "name" when dir is empty), malloc'ed */
static char *join(const char *dir, const char *name)
{
	size_t n = strlen(dir) + strlen(name) + 2;
	char *s = malloc(n);
	snprintf(s, n, "%s%s%s", dir, dir[0] ? "/" : "", name);
	return s;
}

static id path_str(bundle_st *st, const char *rel)
{
	if (!rel)
		return nsstr(st->path);
	char *p = join(st->path, rel);
	id s = nsstr(p);
	free(p);
	return s;
}

static id file_url(const char *path)
{
	return path ? MSG(CLS("NSURL"), S("fileURLWithPath:"), nsstr(path)) : 0;
}

/* ---- Info.plist ------------------------------------------------------------------------- */

static id info_dict(bundle_st *st)
{
	if (st->info_loaded)
		return st->info;
	st->info_loaded = 1;
	char *p = join(st->path, "Info.plist");
	uint32_t n;
	uint8_t *bytes = vfs_read_all(p, &n);
	if (bytes) {
		id data = MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)bytes, n);
		id v = MSG(CLS("NSPropertyListSerialization"), S("propertyListWithData:options:format:error:"), data, 0, 0, 0);
		if (v && objc_is_kind(v, CLS("NSDictionary")))
			st->info = objc_retain(v);
		else
			tlog("NSBundle: %s unreadable", p);
		free(bytes);
	}
	free(p);
	if (!st->info)
		st->info = objc_retain(MSG(CLS("NSDictionary"), S("dictionary")));
	return st->info;
}

/* an NSString value of Info.plist, or 0 */
static id info_string(bundle_st *st, const char *key)
{
	id v = MSG(info_dict(st), S("objectForKey:"), C(key));
	return nsstr_is(v) ? v : 0;
}

/* ---- resources ---------------------------------------------------------------------------- */

static int ends_with(const char *s, const char *suffix)
{
	size_t n = strlen(s), m = strlen(suffix);
	return n >= m && strcmp(s + n - m, suffix) == 0;
}

/* .lproj folders: English, en, Base first, then the rest by name */
static void lproj_dirs(bundle_st *st)
{
	static const char *const preferred[] = { "English.lproj", "en.lproj", "Base.lproj" };
	if (st->lproj_done)
		return;
	st->lproj_done = 1;
	int count = 0;
	char **names = vfs_list(st->path, &count);
	st->lproj = malloc((size_t)(count + 1) * sizeof(char *));
	for (int p = 0; p < 3; p++)
		for (int k = 0; names && k < count; k++)
			if (strcmp(names[k], preferred[p]) == 0)
				st->lproj[st->nlproj++] = strdup(names[k]);
	for (int k = 0; names && k < count; k++) {
		if (!ends_with(names[k], ".lproj"))
			continue;
		int pref = 0;
		for (int p = 0; p < 3; p++)
			pref |= strcmp(names[k], preferred[p]) == 0;
		if (!pref)
			st->lproj[st->nlproj++] = strdup(names[k]);   /* vfs_list is sorted */
	}
	vfs_free_list(names, count);
}

/* the folders searched for a resource (malloc'ed paths, normalized) */
static char **search_dirs(bundle_st *st, const char *sub, const char *loc, int *count)
{
	lproj_dirs(st);
	char tail[512], dir[1024];
	snprintf(tail, sizeof(tail), "%s%s", sub && sub[0] ? "/" : "", sub && sub[0] ? sub : "");
	char **out = malloc((size_t)(st->nlproj + 2) * sizeof(char *));
	int n = 0;
	snprintf(dir, sizeof(dir), "%s%s", st->path, tail);
	out[n++] = vfs_normalize(dir);
	if (loc) {
		snprintf(dir, sizeof(dir), "%s/%s.lproj%s", st->path, loc, tail);
		out[n++] = vfs_normalize(dir);
	} else {
		for (int k = 0; k < st->nlproj; k++) {
			snprintf(dir, sizeof(dir), "%s/%s%s", st->path, st->lproj[k], tail);
			out[n++] = vfs_normalize(dir);
		}
	}
	*count = n;
	return out;
}

static void free_strs(char **s, int n)
{
	for (int k = 0; k < n; k++)
		free(s[k]);
	free(s);
}

static const char *ext_of(const char *name)
{
	const char *dot = strrchr(name, '.');
	return dot && dot != name ? dot + 1 : "";
}

/* the normalized path of a resource (malloc'ed), or NULL */
static char *find_resource(bundle_st *st, const char *name, const char *type, const char *sub, const char *loc)
{
	int nd;
	char **dirs = search_dirs(st, sub, loc, &nd), *found = NULL;
	if (!name) {
		for (int d = 0; type && type[0] && d < nd && !found; d++) {
			int count = 0;
			char **names = vfs_list(dirs[d], &count);
			for (int k = 0; names && k < count && !found; k++) {
				if (strcmp(ext_of(names[k]), type) == 0) {
					char *p = join(dirs[d], names[k]);
					found = vfs_normalize(p);
					free(p);
				}
			}
			vfs_free_list(names, count);
		}
	} else {
		size_t fl = strlen(name) + (type ? strlen(type) : 0) + 2;
		char *file = malloc(fl);
		snprintf(file, fl, "%s%s%s", name, type && type[0] ? "." : "", type && type[0] ? type : "");
		for (int d = 0; d < nd && !found; d++) {
			char *p = join(dirs[d], file), *q = vfs_normalize(p);
			vfs_stat_t vs;
			if (vfs_stat(q, &vs) == 0)
				found = q;
			else
				free(q);
			free(p);
		}
		free(file);
	}
	free_strs(dirs, nd);
	return found;
}

static id path_or_nil(char *p)
{
	id s = p ? nsstr(p) : 0;
	free(p);
	return s;
}

static id url_or_nil(char *p)
{
	id u = file_url(p);
	free(p);
	return u;
}

/* ---- .strings ------------------------------------------------------------------------------- */

/* JavaScript's \s */
static int js_space(uint16_t c)
{
	return (c >= 9 && c <= 13) || c == 32 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 ||
	       c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000 || c == 0xfeff;
}

static int bare(uint16_t c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '$' ||
	       c == '+' || c == '/' || c == ':' || c == '.' || c == '-';
}

typedef struct {
	const uint16_t *s;
	uint32_t n, i;
} stext;

static void st_ws(stext *t)
{
	for (;;) {
		while (t->i < t->n && js_space(t->s[t->i]))
			t->i++;
		if (t->i + 1 < t->n && t->s[t->i] == '/' && t->s[t->i + 1] == '/') {
			while (t->i < t->n && t->s[t->i] != '\n')
				t->i++;
			continue;
		}
		if (t->i + 1 < t->n && t->s[t->i] == '/' && t->s[t->i + 1] == '*') {
			uint32_t k = t->i + 2;
			while (k + 1 < t->n && !(t->s[k] == '*' && t->s[k + 1] == '/'))
				k++;
			t->i = k + 1 < t->n ? k + 2 : t->n;
			continue;
		}
		return;
	}
}

static int hexv(uint16_t c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* a quoted or bare token (+1 NSString), or 0 */
static id st_token(stext *t)
{
	st_ws(t);
	if (t->i >= t->n || t->s[t->i] != '"') {
		uint32_t s = t->i;
		while (t->i < t->n && bare(t->s[t->i]))
			t->i++;
		return t->i > s ? nsstr_new_u16(t->s + s, t->i - s, 0) : 0;
	}
	uint16_t *out = malloc(((size_t)(t->n - t->i) + 1) * sizeof(uint16_t));
	uint32_t k = 0;
	for (t->i++; t->i < t->n && t->s[t->i] != '"'; t->i++) {
		uint16_t c = t->s[t->i];
		if (c != '\\') {
			out[k++] = c;
			continue;
		}
		if (++t->i >= t->n)
			break;
		c = t->s[t->i];
		if (c == 'n') {
			out[k++] = '\n';
		} else if (c == 't') {
			out[k++] = '\t';
		} else if (c == 'r') {
			out[k++] = '\r';
		} else if (c == 'U' || c == 'u') {   /* parseInt of the next four characters, 0 when none */
			uint32_t v = 0;
			for (uint32_t j = 1; j <= 4 && t->i + j < t->n && hexv(t->s[t->i + j]) >= 0; j++)
				v = v * 16 + (uint32_t)hexv(t->s[t->i + j]);
			out[k++] = (uint16_t)v;
			t->i += 4;
		} else {
			out[k++] = c;
		}
	}
	t->i++;
	id s = nsstr_new_u16(out, k, 0);
	free(out);
	return s;
}

/* "key" = "value"; pairs of an old-style .strings file (comments and escapes), lenient */
static id parse_strings_text(const uint16_t *s, uint32_t n)
{
	stext t = { .s = s, .n = n };
	id dict = MSG(CLS("NSMutableDictionary"), S("dictionary"));
	while (t.i < t.n) {
		id k = st_token(&t);
		if (!k)
			break;
		st_ws(&t);
		id v = objc_retain(k);
		if (t.i < t.n && t.s[t.i] == '=') {
			t.i++;
			objc_release(v);
			v = st_token(&t);
			if (!v) {
				objc_release(k);
				break;
			}
			st_ws(&t);
		}
		if (t.i < t.n && t.s[t.i] == ';')
			t.i++;
		MSG(dict, S("setObject:forKey:"), v, k);
		objc_release(k);
		objc_release(v);
	}
	return dict;
}

/* .strings bytes as UTF-16: a UTF-16 BOM (LE or BE), else UTF-8 */
static uint16_t *decode_strings(const uint8_t *b, uint32_t n, uint32_t *len)
{
	if (n >= 2 && ((b[0] == 0xff && b[1] == 0xfe) || (b[0] == 0xfe && b[1] == 0xff))) {
		uint32_t units = (n - 2) / 2;
		uint16_t *u = malloc((units + 1) * sizeof(uint16_t));
		for (uint32_t k = 0; k < units; k++) {
			const uint8_t *p = b + 2 + 2 * k;
			u[k] = b[0] == 0xff ? (uint16_t)(p[1] << 8 | p[0]) : (uint16_t)(p[0] << 8 | p[1]);
		}
		u[units] = 0;
		*len = units;
		return u;
	}
	return utf8_to_u16((const char *)b, n, len);
}

static id strings_table(bundle_st *st, const char *table)
{
	for (strtab *t = st->strings; t; t = t->next)
		if (strcmp(t->name, table) == 0)
			return t->dict;
	strtab *t = calloc(1, sizeof(*t));
	t->name = strdup(table);
	int nd;
	char **dirs = search_dirs(st, NULL, NULL, &nd);
	size_t fl = strlen(table) + 9;
	char *file = malloc(fl);
	snprintf(file, fl, "%s.strings", table);
	for (int d = 0; d < nd && !t->dict; d++) {
		char *p = join(dirs[d], file);
		uint32_t n;
		uint8_t *bytes = vfs_read_all(p, &n);
		free(p);
		if (!bytes)
			continue;
		id data = MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)bytes, n);
		id dict = MSG(CLS("NSPropertyListSerialization"), S("propertyListWithData:options:format:error:"), data, 0, 0, 0);
		if (!dict || !objc_is_kind(dict, CLS("NSDictionary"))) {
			uint32_t len;
			uint16_t *u = decode_strings(bytes, n, &len);
			dict = parse_strings_text(u, len);
			free(u);
		}
		t->dict = objc_retain(dict);
		free(bytes);
	}
	free(file);
	free_strs(dirs, nd);
	t->next = st->strings;
	st->strings = t;
	return t->dict;
}

/* ---- methods ----------------------------------------------------------------------------------- */

id bundle_m_main(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return main_bundle();
}

id bundle_m_with_path(id self, SEL _cmd, id path)
{
	(void)self;
	(void)_cmd;
	const char *s = nsstr_utf8(path);
	return s ? bundle_at(s) : 0;
}

id bundle_m_with_url(id self, SEL _cmd, id url)
{
	(void)self;
	(void)_cmd;
	const char *s = url ? nsstr_utf8(MSG(url, S("path"))) : NULL;
	return s ? bundle_at(s) : 0;
}

/* bundles are unique per path: the new object goes away */
id bundle_m_init_path(id self, SEL _cmd, id path)
{
	(void)_cmd;
	const char *s = nsstr_utf8(path);
	id b = s ? bundle_at(s) : 0;
	objc_release(self);
	return objc_retain(b);
}

id bundle_m_for_class(id self, SEL _cmd, Class cls)
{
	(void)self;
	(void)_cmd;
	(void)cls;
	return main_bundle();
}

id bundle_m_with_identifier(id self, SEL _cmd, id ident)
{
	(void)self;
	(void)_cmd;
	const char *want = nsstr_utf8(ident);
	main_bundle();
	for (int k = 0; want && k < nbundles; k++) {
		const char *have = nsstr_utf8(info_string(B(bundles[k]), "CFBundleIdentifier"));
		if (have && strcmp(have, want) == 0)
			return bundles[k];
	}
	return 0;
}

id bundle_m_all(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	id m = main_bundle();
	return MSG(CLS("NSArray"), S("arrayWithObjects:count:"), (uint32_t)(uintptr_t)&m, 1u);
}

id bundle_m_frameworks(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return MSG(CLS("NSArray"), S("array"));
}

id bundle_m_class_path_for(id self, SEL _cmd, id name, id type, id dir)
{
	(void)self;
	(void)_cmd;
	const char *d = nsstr_utf8(dir);
	id b = d ? bundle_at(d) : 0;
	return b ? path_or_nil(find_resource(B(b), nsstr_utf8(name), nsstr_utf8(type), NULL, NULL)) : 0;
}

id bundle_m_path(id self, SEL _cmd)
{
	(void)_cmd;
	return path_str(B(self), NULL);
}

id bundle_m_executable_path(id self, SEL _cmd)
{
	(void)_cmd;
	bundle_st *st = B(self);
	const char *e = nsstr_utf8(info_string(st, "CFBundleExecutable"));
	return e ? path_str(st, e) : 0;
}

id bundle_m_frameworks_path(id self, SEL _cmd) { (void)_cmd; return path_str(B(self), "Frameworks"); }
id bundle_m_shared_frameworks_path(id self, SEL _cmd) { (void)_cmd; return path_str(B(self), "SharedFrameworks"); }
id bundle_m_shared_support_path(id self, SEL _cmd) { (void)_cmd; return path_str(B(self), "SharedSupport"); }
id bundle_m_plugins_path(id self, SEL _cmd) { (void)_cmd; return path_str(B(self), "PlugIns"); }

id bundle_m_url(id self, SEL _cmd)
{
	(void)_cmd;
	return file_url(B(self)->path);
}

id bundle_m_executable_url(id self, SEL _cmd)
{
	(void)_cmd;
	bundle_st *st = B(self);
	const char *e = nsstr_utf8(info_string(st, "CFBundleExecutable"));
	return e ? url_or_nil(join(st->path, e)) : 0;
}

id bundle_m_identifier(id self, SEL _cmd)
{
	(void)_cmd;
	return info_string(B(self), "CFBundleIdentifier");
}

id bundle_m_info(id self, SEL _cmd)
{
	(void)_cmd;
	return info_dict(B(self));
}

id bundle_m_info_object(id self, SEL _cmd, id key)
{
	(void)_cmd;
	return key ? MSG(info_dict(B(self)), S("objectForKey:"), key) : 0;
}

id bundle_m_path_for(id self, SEL _cmd, id name, id type)
{
	(void)_cmd;
	return path_or_nil(find_resource(B(self), nsstr_utf8(name), nsstr_utf8(type), NULL, NULL));
}

id bundle_m_path_for_dir(id self, SEL _cmd, id name, id type, id dir)
{
	(void)_cmd;
	return path_or_nil(find_resource(B(self), nsstr_utf8(name), nsstr_utf8(type), nsstr_utf8(dir), NULL));
}

id bundle_m_path_for_loc(id self, SEL _cmd, id name, id type, id dir, id loc)
{
	(void)_cmd;
	return path_or_nil(find_resource(B(self), nsstr_utf8(name), nsstr_utf8(type), nsstr_utf8(dir), nsstr_utf8(loc)));
}

/* every file of a type (all files when the type is nil or empty), one per name */
id bundle_m_paths_for(id self, SEL _cmd, id type, id dir)
{
	(void)_cmd;
	bundle_st *st = B(self);
	const char *t = nsstr_utf8(type);
	int nd, nseen = 0, cap = 64;
	char **dirs = search_dirs(st, nsstr_utf8(dir), NULL, &nd), **seen = malloc((size_t)cap * sizeof(char *));
	id out = MSG(CLS("NSMutableArray"), S("array"));
	for (int d = 0; d < nd; d++) {
		int count = 0;
		char **names = vfs_list(dirs[d], &count);
		for (int k = 0; names && k < count; k++) {
			if (t && t[0] && strcmp(ext_of(names[k]), t) != 0)
				continue;
			int dup = 0;
			for (int j = 0; j < nseen && !dup; j++)
				dup = strcmp(seen[j], names[k]) == 0;
			if (dup)
				continue;
			if (nseen == cap)
				seen = realloc(seen, (size_t)(cap *= 2) * sizeof(char *));
			seen[nseen++] = strdup(names[k]);
			char *p = join(dirs[d], names[k]), *q = vfs_normalize(p);
			MSG(out, S("addObject:"), nsstr(q));
			free(p);
			free(q);
		}
		vfs_free_list(names, count);
	}
	free_strs(seen, nseen);
	free_strs(dirs, nd);
	return MSG(CLS("NSArray"), S("arrayWithArray:"), out);
}

id bundle_m_url_for(id self, SEL _cmd, id name, id ext)
{
	(void)_cmd;
	return url_or_nil(find_resource(B(self), nsstr_utf8(name), nsstr_utf8(ext), NULL, NULL));
}

id bundle_m_url_for_dir(id self, SEL _cmd, id name, id ext, id dir)
{
	(void)_cmd;
	return url_or_nil(find_resource(B(self), nsstr_utf8(name), nsstr_utf8(ext), nsstr_utf8(dir), NULL));
}

id bundle_m_localized_string(id self, SEL _cmd, id key, id value, id table)
{
	(void)_cmd;
	const char *t = nsstr_utf8(table);
	id dict = strings_table(B(self), t ? t : "Localizable");
	if (key && dict) {
		id v = MSG(dict, S("objectForKey:"), key);
		if (nsstr_is(v))
			return v;
	}
	if (!key)
		return value ? value : C("");
	return !value || !MSG(value, S("length")) ? key : value;
}

/* the .lproj names without the extension */
static id localization_names(bundle_st *st, int max)
{
	lproj_dirs(st);
	id out = MSG(CLS("NSMutableArray"), S("array"));
	for (int k = 0; k < st->nlproj && k < max; k++) {
		char name[256];
		snprintf(name, sizeof(name), "%.*s", (int)(strlen(st->lproj[k]) - 6), st->lproj[k]);
		MSG(out, S("addObject:"), C(name));
	}
	return MSG(CLS("NSArray"), S("arrayWithArray:"), out);
}

id bundle_m_localizations(id self, SEL _cmd)
{
	(void)_cmd;
	return localization_names(B(self), 1 << 30);
}

id bundle_m_preferred_localizations(id self, SEL _cmd)
{
	(void)_cmd;
	return localization_names(B(self), 1);
}

id bundle_m_development_localization(id self, SEL _cmd)
{
	(void)_cmd;
	return info_string(B(self), "CFBundleDevelopmentRegion");
}

signed char bundle_m_yes(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 1;
}

signed char bundle_m_no(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 0;
}

signed char bundle_m_yes_p(id self, SEL _cmd, void *err)
{
	(void)self;
	(void)_cmd;
	(void)err;
	return 1;
}

Class bundle_m_principal_class(id self, SEL _cmd)
{
	(void)_cmd;
	const char *n = nsstr_utf8(info_string(B(self), "NSPrincipalClass"));
	return n ? objc_class(n) : 0;
}

Class bundle_m_class_named(id self, SEL _cmd, id name)
{
	(void)self;
	(void)_cmd;
	const char *n = nsstr_utf8(name);
	return n ? objc_class(n) : 0;
}

id bundle_m_load_nib(id self, SEL _cmd, id name, id owner, id options)
{
	(void)self;
	(void)_cmd;
	(void)owner;
	(void)options;
	const char *n = nsstr_utf8(name);
	char key[160];
	snprintf(key, sizeof(key), "nib:%s", n ? n : "(nil)");
	objc_warn_once(key, "NSBundle: loadNibNamed:%s owner:options: not supported (SDK only); returns nil", n ? n : "(nil)");
	return 0;
}

id bundle_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	char buf[600];
	snprintf(buf, sizeof(buf), "NSBundle <%s> (loaded)", B(self)->path);
	return nsstr(buf);
}

/* ---- CFBundle (toll-free bridged with NSBundle) ---- */

uint32_t hle_kCFBundleVersionKey;

void cfbundle_init(void) { hle_kCFBundleVersionKey = nsstr_const("CFBundleVersion"); }

id hle_CFBundleGetMainBundle(void) { return MSG(CLS("NSBundle"), S("mainBundle")); }

/* +1, as every CF Copy function */
id hle_CFBundleCopyResourceURL(id bundle, id name, id type, id subdir)
{
	id url = bundle ? MSG(bundle, S("URLForResource:withExtension:subdirectory:"), name, type, subdir) : 0;
	return objc_retain(url);
}
