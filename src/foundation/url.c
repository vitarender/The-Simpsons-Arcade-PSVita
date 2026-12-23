/*
 * NSURL, NSURLRequest, NSHTTPURLResponse, and NSURLConnection HLE.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "foundation/runloop.h"
#include "fs/vfs.h"
#include "objc.h"

/* ---- strings ------------------------------------------------------------------------ */

typedef struct { char *p; size_t n, cap; } sbuf;

static void sb_add(sbuf *b, const char *s, size_t n)
{
	if (b->n + n + 1 > b->cap) {
		b->cap = (b->n + n + 1) * 2;
		b->p = realloc(b->p, b->cap);
	}
	if (n)
		memcpy(b->p + b->n, s, n);
	b->n += n;
	b->p[b->n] = 0;
}

static void sb_puts(sbuf *b, const char *s) { sb_add(b, s, strlen(s)); }

/* the buffer's string (malloc'ed; "" for an empty buffer) */
static char *sb_take(sbuf *b)
{
	if (!b->p)
		return strdup("");
	return b->p;
}

static char *sub(const char *s, size_t n)
{
	char *r = malloc(n + 1);
	memcpy(r, s, n);
	r[n] = 0;
	return r;
}

static char *cat3(const char *a, const char *b, const char *c)
{
	size_t na = strlen(a), nb = strlen(b), nc = strlen(c);
	char *r = malloc(na + nb + nc + 1);
	memcpy(r, a, na);
	memcpy(r + na, b, nb);
	memcpy(r + na + nb, c, nc + 1);
	return r;
}

static int ends_with_slash(const char *s) { size_t n = strlen(s); return n && s[n - 1] == '/'; }

static void str_lower(char *s)
{
	for (; *s; s++)
		if (*s >= 'A' && *s <= 'Z')
			*s += 32;
}

/* ---- URL strings -------------------------------------------------------------------- */

static const char LEGAL_CHARS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789;/?:@&=+$,-_.!~*'()";
static const char HEX[] = "0123456789ABCDEF";

static int legal(unsigned c) { return c > 0 && c < 128 && strchr(LEGAL_CHARS, (int)c) != NULL; }

static int hexval(unsigned c)
{
	if (c >= '0' && c <= '9')
		return (int)c - '0';
	if (c >= 'a' && c <= 'f')
		return (int)c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return (int)c - 'A' + 10;
	return -1;
}

/* _CFStringIsLegalURLString (UTF-16 units) */
static int is_legal_url(const uint16_t *s, uint32_t n)
{
	int hash = 0;
	for (uint32_t i = 0; i < n; i++) {
		unsigned c = s[i];
		if (c == '%') {
			if (i + 2 >= n || hexval(s[i + 1]) < 0 || hexval(s[i + 2]) < 0)
				return 0;
			i += 2;
			continue;
		}
		if (c == '[' || c == ']')   /* IPv6 hosts */
			continue;
		if (c == '#') {
			if (hash)
				return 0;
			hash = 1;
			continue;
		}
		if (!legal(c))
			return 0;
	}
	return 1;
}

static int is_legal_cstr(const char *s)
{
	uint32_t n;
	uint16_t *u = utf8_to_u16(s, strlen(s), &n);
	int ok = is_legal_url(u, n);
	free(u);
	return ok;
}

/* percent-escape every byte that is not a legal URL character, plus `extra` */
static char *escape_with(const char *s, const char *extra)
{
	sbuf b = { 0 };
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (legal(*p) && !strchr(extra, *p)) {
			char c = (char)*p;
			sb_add(&b, &c, 1);
		} else {
			char e[3] = { '%', HEX[*p >> 4], HEX[*p & 15] };
			sb_add(&b, e, 3);
		}
	}
	return sb_take(&b);
}

static int utf8_valid(const uint8_t *s, size_t n)
{
	for (size_t i = 0; i < n;) {
		uint8_t c = s[i];
		size_t need = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 9;
		if (need == 9 || i + need >= n)
			return 0;
		for (size_t k = 1; k <= need; k++)
			if ((s[i + k] & 0xc0) != 0x80)
				return 0;
		i += need + 1;
	}
	return 1;
}

/* %XX -> UTF-8 (malloc'ed); NULL when the bytes are not UTF-8 (CFURLCreateStringByReplacingPercentEscapes) */
static char *unescape_url(const char *s)
{
	size_t n = strlen(s);
	char *out = malloc(n + 1);
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '%' && i + 2 < n && hexval((unsigned char)s[i + 1]) >= 0 && hexval((unsigned char)s[i + 2]) >= 0) {
			out[k++] = (char)(hexval((unsigned char)s[i + 1]) * 16 + hexval((unsigned char)s[i + 2]));
			i += 2;
		} else {
			out[k++] = s[i];
		}
	}
	out[k] = 0;
	if (!utf8_valid((const uint8_t *)out, k)) {
		free(out);
		return NULL;
	}
	return out;
}

/* RFC 3986 appendix B, plus CFURL's notion of a non-decomposable URL
 * ("mailto:x", "about:blank": a scheme not followed by '/'). NULL fields are
 * absent components ("" is an empty one). */
typedef struct {
	char *scheme, *authority, *path, *query, *fragment, *user, *password, *host, *port, *spec;
	int decomposable;
} url_parts;

static void parts_free(url_parts *u)
{
	if (!u)
		return;
	free(u->scheme);
	free(u->authority);
	free(u->path);
	free(u->query);
	free(u->fragment);
	free(u->user);
	free(u->password);
	free(u->host);
	free(u->port);
	free(u->spec);
	free(u);
}

static int scheme_ok(const char *s, size_t n)
{
	if (!n || !((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')))
		return 0;
	for (size_t i = 1; i < n; i++) {
		char c = s[i];
		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '.' || c == '-'))
			return 0;
	}
	return 1;
}

static url_parts *parse_url(const char *s)
{
	url_parts *u = calloc(1, sizeof(*u));
	const char *rest = s, *colon = strchr(s, ':');
	if (colon && colon > s && scheme_ok(s, (size_t)(colon - s))) {
		u->scheme = sub(s, (size_t)(colon - s));
		rest = colon + 1;
	}
	u->spec = strdup(rest);
	u->decomposable = 1;
	if (u->scheme && rest[0] != '/') {
		u->decomposable = 0;
		return u;
	}
	const char *p = rest;
	if (p[0] == '/' && p[1] == '/') {
		p += 2;
		size_t a = strcspn(p, "/?#");
		u->authority = sub(p, a);
		p += a;
	}
	size_t pl = strcspn(p, "?#");
	u->path = sub(p, pl);
	p += pl;
	if (*p == '?') {
		p++;
		size_t q = strcspn(p, "#");
		u->query = sub(p, q);
		p += q;
	}
	if (*p == '#')
		u->fragment = strdup(p + 1);
	if (u->authority) {
		const char *hp = u->authority, *at = strrchr(hp, '@');
		if (at) {
			const char *c = memchr(hp, ':', (size_t)(at - hp));
			u->user = sub(hp, (size_t)((c ? c : at) - hp));
			u->password = c ? sub(c + 1, (size_t)(at - c - 1)) : NULL;
			hp = at + 1;
		}
		if (hp[0] == '[') {
			const char *e = strchr(hp, ']');
			u->host = e ? sub(hp + 1, (size_t)(e - hp - 1)) : strdup(hp + 1);
			if (e && e[1] == ':')
				u->port = strdup(e + 2);
		} else {
			const char *c = strrchr(hp, ':');
			u->host = c ? sub(hp, (size_t)(c - hp)) : strdup(hp);
			if (c)
				u->port = strdup(c + 1);
		}
	}
	return u;
}

/* RFC 3986 section 5.2.4 (malloc'ed) */
static char *remove_dot_segments(const char *path)
{
	if (!strchr(path, '.'))
		return strdup(path);
	size_t n = strlen(path), nseg = 1;
	for (size_t i = 0; i < n; i++)
		nseg += path[i] == '/';
	const char **seg = malloc(2 * nseg * sizeof(*seg));
	const char **out = seg + nseg;
	size_t *len = malloc(2 * nseg * sizeof(*len));
	size_t *olen = len + nseg;
	size_t k = 0, no = 0;
	for (const char *p = path;;) {
		const char *e = strchr(p, '/');
		seg[k] = p;
		len[k++] = e ? (size_t)(e - p) : strlen(p);
		if (!e)
			break;
		p = e + 1;
	}
	for (size_t i = 0; i < k; i++) {
		int last = i == k - 1;
		if (len[i] == 1 && seg[i][0] == '.') {
			if (last) {
				out[no] = "";
				olen[no++] = 0;
			}
			continue;
		}
		if (len[i] == 2 && seg[i][0] == '.' && seg[i][1] == '.') {
			if (no > 1 || (no == 1 && olen[0] != 0))
				no--;
			if (last) {
				out[no] = "";
				olen[no++] = 0;
			}
			continue;
		}
		out[no] = seg[i];
		olen[no++] = len[i];
	}
	sbuf b = { 0 };
	for (size_t i = 0; i < no; i++) {
		if (i)
			sb_add(&b, "/", 1);
		sb_add(&b, out[i], olen[i]);
	}
	free(seg);
	free(len);
	return sb_take(&b);
}

static char *compose(const char *scheme, const char *authority, const char *path, const char *query, const char *fragment)
{
	sbuf b = { 0 };
	if (scheme) {
		sb_puts(&b, scheme);
		sb_puts(&b, ":");
	}
	if (authority) {
		sb_puts(&b, "//");
		sb_puts(&b, authority);
	}
	if (path)
		sb_puts(&b, path);
	if (query) {
		sb_puts(&b, "?");
		sb_puts(&b, query);
	}
	if (fragment) {
		sb_puts(&b, "#");
		sb_puts(&b, fragment);
	}
	return sb_take(&b);
}

/* RFC 3986 section 5.2.2 (malloc'ed) */
static char *resolve_url(const char *base, const char *rel)
{
	url_parts *R = parse_url(rel), *B = NULL;
	char *out, *path = NULL;
	if (R->scheme) {
		if (R->decomposable) {
			path = remove_dot_segments(R->path);
			out = compose(R->scheme, R->authority, path, R->query, R->fragment);
		} else {
			out = strdup(rel);
		}
		goto done;
	}
	B = parse_url(base);
	if (!B->decomposable) {
		out = strdup(rel);
		goto done;
	}
	const char *authority = B->authority, *query;
	if (R->authority) {
		authority = R->authority;
		path = remove_dot_segments(R->path);
		query = R->query;
	} else if (!R->path[0]) {
		path = strdup(B->path);
		query = R->query ? R->query : B->query;
	} else {
		if (R->path[0] == '/') {
			path = remove_dot_segments(R->path);
		} else {
			char *merged;
			if (B->authority && !B->path[0]) {
				merged = cat3("/", R->path, "");
			} else {
				const char *slash = strrchr(B->path, '/');
				char *dir = sub(B->path, slash ? (size_t)(slash - B->path) + 1 : 0);
				merged = cat3(dir, R->path, "");
				free(dir);
			}
			path = remove_dot_segments(merged);
			free(merged);
		}
		query = R->query;
	}
	out = compose(B->scheme, authority, path, query, R->fragment);
done:
	free(path);
	parts_free(R);
	parts_free(B);
	return out;
}

/* CFURLCopyFileSystemPath (POSIX): decoded, trailing '/' removed except for "/" (malloc'ed or NULL) */
static char *fs_path(const char *p)
{
	if (!p)
		return NULL;
	char *d = unescape_url(p);
	if (!d)
		return NULL;
	size_t n = strlen(d);
	if (n > 1 && d[n - 1] == '/')
		d[n - 1] = 0;
	return d;
}

/* malloc'ed */
static char *last_component(const char *p)
{
	if (!p[0] || !strcmp(p, "/"))
		return strdup(p);
	size_t n = strlen(p);
	if (p[n - 1] == '/')
		n--;
	size_t i = n;
	while (i > 0 && p[i - 1] != '/')
		i--;
	return sub(p + i, n - i);
}

/* the extension of a file name ("" when none; points into name) */
static const char *extension_of(const char *name)
{
	const char *dot = strrchr(name, '.');
	size_t n = strlen(name);
	return dot && dot > name && (size_t)(dot - name) < n - 1 ? dot + 1 : "";
}

static const struct { const char *ext, *mime; } MIME[] = {
	{ "png", "image/png" }, { "jpg", "image/jpeg" }, { "jpeg", "image/jpeg" }, { "gif", "image/gif" },
	{ "bmp", "image/bmp" }, { "tif", "image/tiff" }, { "tiff", "image/tiff" }, { "mp3", "audio/mpeg" },
	{ "m4a", "audio/x-m4a" }, { "aac", "audio/aac" }, { "wav", "audio/wav" }, { "caf", "audio/x-caf" },
	{ "mp4", "video/mp4" }, { "mov", "video/quicktime" }, { "txt", "text/plain" }, { "html", "text/html" },
	{ "htm", "text/html" }, { "css", "text/css" }, { "js", "application/x-javascript" }, { "xml", "text/xml" },
	{ "json", "application/json" }, { "pdf", "application/pdf" }, { "zip", "application/zip" },
};

static const char *mime_type_of(const char *path)
{
	char *name = last_component(path);
	const char *ext = extension_of(name), *r = "application/octet-stream";
	for (size_t i = 0; i < sizeof(MIME) / sizeof(MIME[0]); i++)
		if (!strcasecmp(MIME[i].ext, ext))
			r = MIME[i].mime;
	free(name);
	return r;
}

/* ---- NSURL: {s, base, abs, parts, path} ---------------------------------------------- */

typedef struct {
	char *s;            /* the string as given */
	id base;            /* retained */
	char *abs;          /* the absolute string, made when first needed */
	url_parts *p;       /* its parts, made when first needed */
	char *path;         /* its file system path, made when first needed */
	int path_done;
} url_state;

static void url_free(void *p)
{
	url_state *st = p;
	free(st->s);
	free(st->abs);
	parts_free(st->p);
	free(st->path);
	free(st);
}

/* the state of an NSURL, or NULL for anything else */
static url_state *URLST(id u)
{
	if (!u || !objc_is_kind(u, CLS("NSURL")))
		return NULL;
	url_state *st = objc_state(u);
	if (!st) {   /* an NSURL nobody initialized: the empty relative URL */
		st = calloc(1, sizeof(*st));
		st->s = strdup("");
		objc_set_state(u, st, url_free);
	}
	return st;
}

static const char *abs_string(url_state *st)
{
	if (!st->abs) {
		url_state *b = URLST(st->base);
		st->abs = b ? resolve_url(abs_string(b), st->s) : strdup(st->s);
	}
	return st->abs;
}

static url_parts *parts(url_state *st)
{
	if (!st->p)
		st->p = parse_url(abs_string(st));
	return st->p;
}

/* the decoded path, NULL for a URL without one */
static const char *path_of(url_state *st)
{
	if (!st->path_done) {
		url_parts *p = parts(st);
		st->path = p->decomposable ? fs_path(p->path) : NULL;
		st->path_done = 1;
	}
	return st->path;
}

static int is_file(url_state *st)
{
	const char *s = parts(st)->scheme;
	return s && !strcasecmp(s, "file");
}

static void set_url_state(id self, char *s, id base)
{
	url_state *old = objc_state(self);
	if (old)
		objc_release(old->base);
	url_state *st = calloc(1, sizeof(*st));
	st->s = s;
	st->base = objc_retain(base);
	objc_set_state(self, st, url_free);
}

static void nil_string(const char *what)
{
	char key[96];
	snprintf(key, sizeof(key), "url-nil:%s", what);
	objc_warn_once(key, "NSURL: %s with a nil string returns nil (iOS raises NSInvalidArgumentException)", what);
}

/* +1 self, or 0 (self released) when the string is not a legal URL */
static id init_string(id self, id str, id base)
{
	uint32_t n;
	const uint16_t *c = nsstr_chars(str, &n);
	if (!c || !n || !is_legal_url(c, n)) {
		objc_release(self);
		return 0;
	}
	set_url_state(self, strdup(nsstr_utf8(str)), base);
	return self;
}

/* is_dir < 0: ask the VFS */
static id init_file(id self, const char *path, int is_dir)
{
	char *p = path[0] == '/' ? strdup(path) : cat3("/", path, "");
	if (is_dir < 0) {
		vfs_stat_t vs;
		is_dir = vfs_stat(p, &vs) == 0 && vs.type == VFS_DIR;
	}
	char *esc = escape_with(p, ";?");
	char *s = cat3("file://", esc, is_dir && !ends_with_slash(esc) ? "/" : "");
	free(esc);
	free(p);
	set_url_state(self, s, 0);
	return self;
}

/* an autoreleased NSURL of a URL string we made, or nil */
static id url_from_cstr(const char *s)
{
	if (!s[0] || !is_legal_cstr(s))
		return 0;
	id u = objc_alloc(CLS("NSURL"));
	set_url_state(u, strdup(s), 0);
	return objc_autorelease(u);
}

/* an autoreleased absolute URL like st's with another (escaped) path; consumes path */
static id with_path(url_state *st, char *path)
{
	url_parts *p = parts(st);
	char *s = compose(p->scheme, p->authority, path, p->query, p->fragment);
	id u = url_from_cstr(s);
	free(s);
	free(path);
	return u;
}

id url_m_with_string(id cls, SEL _cmd, id s)
{
	(void)_cmd;
	if (!s) {
		nil_string("+[NSURL URLWithString:]");
		return 0;
	}
	id u = init_string(objc_alloc(cls), s, 0);
	return u ? objc_autorelease(u) : 0;
}

id url_m_with_string_relative(id cls, SEL _cmd, id s, id base)
{
	(void)_cmd;
	if (!s) {
		nil_string("+[NSURL URLWithString:relativeToURL:]");
		return 0;
	}
	id u = init_string(objc_alloc(cls), s, base);
	return u ? objc_autorelease(u) : 0;
}

id url_m_init_string(id self, SEL _cmd, id s)
{
	(void)_cmd;
	if (!s) {
		nil_string("-[NSURL initWithString:]");
		objc_release(self);
		return 0;
	}
	return init_string(self, s, 0);
}

id url_m_init_string_relative(id self, SEL _cmd, id s, id base)
{
	(void)_cmd;
	if (!s) {
		nil_string("-[NSURL initWithString:relativeToURL:]");
		objc_release(self);
		return 0;
	}
	return init_string(self, s, base);
}

/* nil and "" paths make nil */
static const char *path_arg(id p, const char *what)
{
	const char *s = p ? nsstr_utf8(p) : NULL;
	if (!s || !s[0]) {
		nil_string(what);
		return NULL;
	}
	return s;
}

id url_m_file_url(id cls, SEL _cmd, id p)
{
	(void)_cmd;
	const char *s = path_arg(p, "+[NSURL fileURLWithPath:]");
	return s ? objc_autorelease(init_file(objc_alloc(cls), s, -1)) : 0;
}

id url_m_file_url_dir(id cls, SEL _cmd, id p, signed char dir)
{
	(void)_cmd;
	const char *s = path_arg(p, "+[NSURL fileURLWithPath:isDirectory:]");
	return s ? objc_autorelease(init_file(objc_alloc(cls), s, dir != 0)) : 0;
}

id url_m_init_file(id self, SEL _cmd, id p)
{
	(void)_cmd;
	const char *s = path_arg(p, "-[NSURL initFileURLWithPath:]");
	if (!s) {
		objc_release(self);
		return 0;
	}
	return init_file(self, s, -1);
}

id url_m_init_file_dir(id self, SEL _cmd, id p, signed char dir)
{
	(void)_cmd;
	const char *s = path_arg(p, "-[NSURL initFileURLWithPath:isDirectory:]");
	if (!s) {
		objc_release(self);
		return 0;
	}
	return init_file(self, s, dir != 0);
}

id url_m_file_url_components(id cls, SEL _cmd, id comps)
{
	(void)_cmd;
	uint32_t n = comps ? MSG(comps, S("count")) : 0;
	sbuf b = { 0 };
	int any = 0;
	for (uint32_t i = 0; i < n; i++) {
		const char *c = nsstr_utf8(MSG(comps, S("objectAtIndex:"), i));
		if (!c)
			continue;
		if (any)
			sb_puts(&b, "/");
		sb_puts(&b, c);
		any = 1;
	}
	if (!any) {
		free(b.p);
		return 0;
	}
	char *joined = sb_take(&b), *norm = vfs_normalize(joined);
	id u = objc_autorelease(init_file(objc_alloc(cls), norm ? norm : joined, -1));
	free(norm);
	free(joined);
	return u;
}

id url_m_absolute_string(id self, SEL _cmd) { (void)_cmd; return nsstr(abs_string(URLST(self))); }
id url_m_relative_string(id self, SEL _cmd) { (void)_cmd; return nsstr(URLST(self)->s); }
id url_m_base_url(id self, SEL _cmd) { (void)_cmd; return URLST(self)->base; }

id url_m_absolute_url(id self, SEL _cmd)
{
	(void)_cmd;
	url_state *st = URLST(self);
	return st->base ? url_from_cstr(abs_string(st)) : self;
}

id url_m_scheme(id self, SEL _cmd)
{
	(void)_cmd;
	const char *s = parts(URLST(self))->scheme;
	return s ? nsstr(s) : 0;
}

id url_m_resource_specifier(id self, SEL _cmd) { (void)_cmd; return nsstr(parts(URLST(self))->spec); }

/* a component, percent-decoded (nil when absent or not UTF-8) */
static id decoded(const char *v, int empty_is_nil)
{
	if (!v || (empty_is_nil && !v[0]))
		return 0;
	char *d = unescape_url(v);
	id r = d ? nsstr(d) : 0;
	free(d);
	return r;
}

id url_m_host(id self, SEL _cmd) { (void)_cmd; return decoded(parts(URLST(self))->host, 1); }
id url_m_user(id self, SEL _cmd) { (void)_cmd; return decoded(parts(URLST(self))->user, 0); }
id url_m_password(id self, SEL _cmd) { (void)_cmd; return decoded(parts(URLST(self))->password, 0); }

id url_m_port(id self, SEL _cmd)
{
	(void)_cmd;
	const char *p = parts(URLST(self))->port;
	if (!p || !p[0] || p[strspn(p, "0123456789")])
		return 0;
	return MSG(CLS("NSNumber"), S("numberWithInt:"), (uint32_t)atoi(p));
}

id url_m_path(id self, SEL _cmd)
{
	(void)_cmd;
	const char *p = path_of(URLST(self));
	return p ? nsstr(p) : 0;
}

id url_m_relative_path(id self, SEL _cmd)
{
	url_state *st = URLST(self);
	if (!st->base)
		return url_m_path(self, _cmd);
	url_parts *r = parse_url(st->s);
	char *p = r->decomposable ? fs_path(r->path) : NULL;
	id out = p ? nsstr(p) : 0;
	free(p);
	parts_free(r);
	return out;
}

id url_m_parameter_string(id self, SEL _cmd)
{
	(void)_cmd;
	const char *p = parts(URLST(self))->path;
	const char *semi = p ? strrchr(p, ';') : NULL;
	return semi && !strchr(semi, '/') ? nsstr(semi + 1) : 0;
}

id url_m_query(id self, SEL _cmd)
{
	(void)_cmd;
	const char *q = parts(URLST(self))->query;
	return q ? nsstr(q) : 0;
}

id url_m_fragment(id self, SEL _cmd)
{
	(void)_cmd;
	const char *f = parts(URLST(self))->fragment;
	return f ? nsstr(f) : 0;
}

id url_m_last_path_component(id self, SEL _cmd)
{
	(void)_cmd;
	const char *p = path_of(URLST(self));
	if (!p)
		return 0;
	char *c = last_component(p);
	id r = nsstr(c);
	free(c);
	return r;
}

id url_m_path_extension(id self, SEL _cmd)
{
	(void)_cmd;
	const char *p = path_of(URLST(self));
	if (!p)
		return 0;
	char *c = last_component(p);
	id r = nsstr(extension_of(c));
	free(c);
	return r;
}

id url_m_path_components(id self, SEL _cmd)
{
	(void)_cmd;
	const char *p = path_of(URLST(self));
	if (!p)
		return 0;
	id list = MSG(CLS("NSMutableArray"), S("array"));
	if (p[0] == '/')
		MSG(list, S("addObject:"), nsstr("/"));
	for (const char *s = p; *s;) {
		size_t n = strcspn(s, "/");
		if (n) {
			char *c = sub(s, n);
			MSG(list, S("addObject:"), nsstr(c));
			free(c);
		}
		s += n;
		if (*s == '/')
			s++;
	}
	return MSG(CLS("NSArray"), S("arrayWithArray:"), list);
}

signed char url_m_is_file_url(id self, SEL _cmd) { (void)_cmd; return (signed char)is_file(URLST(self)); }
signed char url_m_no(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }

id url_m_standardized(id self, SEL _cmd)
{
	(void)_cmd;
	url_state *st = URLST(self);
	url_parts *p = parts(st);
	return p->decomposable ? with_path(st, remove_dot_segments(p->path)) : self;
}

/* dir < 0: a file URL of a directory gets the trailing '/' */
static id append_component(id self, id c, int dir)
{
	url_state *st = URLST(self);
	url_parts *p = parts(st);
	const char *comp = c ? nsstr_utf8(c) : NULL;
	if (!p->decomposable || !comp)
		return 0;
	char *esc = escape_with(comp, ";?/");
	char *path = cat3(p->path, ends_with_slash(p->path) ? "" : "/", esc);
	free(esc);
	if (dir < 0) {
		dir = 0;
		if (is_file(st)) {
			char *fp = fs_path(path);
			vfs_stat_t vs;
			dir = vfs_stat(fp ? fp : "/", &vs) == 0 && vs.type == VFS_DIR;
			free(fp);
		}
	}
	if (dir) {
		char *d = cat3(path, "/", "");
		free(path);
		path = d;
	}
	return with_path(st, path);
}

id url_m_append_component(id self, SEL _cmd, id c) { (void)_cmd; return append_component(self, c, -1); }
id url_m_append_component_dir(id self, SEL _cmd, id c, signed char dir) { (void)_cmd; return append_component(self, c, dir != 0); }

id url_m_delete_last_component(id self, SEL _cmd)
{
	(void)_cmd;
	url_state *st = URLST(self);
	url_parts *p = parts(st);
	if (!p->decomposable)
		return 0;
	size_t n = strlen(p->path);
	if (n && p->path[n - 1] == '/')
		n--;
	size_t i = n;
	while (i > 0 && p->path[i - 1] != '/')
		i--;
	return with_path(st, sub(p->path, i));   /* up to and with the last '/', or "" */
}

id url_m_append_extension(id self, SEL _cmd, id e)
{
	(void)_cmd;
	url_state *st = URLST(self);
	url_parts *p = parts(st);
	const char *ext = e ? nsstr_utf8(e) : NULL;
	if (!p->decomposable || !ext)
		return 0;
	size_t n = strlen(p->path);
	int slash = n > 1 && p->path[n - 1] == '/';
	char *s = sub(p->path, slash ? n - 1 : n), *esc = escape_with(ext, ";?/");
	char *name = cat3(s, ".", esc), *path = cat3(name, slash ? "/" : "", "");
	free(s);
	free(esc);
	free(name);
	return with_path(st, path);
}

id url_m_delete_extension(id self, SEL _cmd)
{
	(void)_cmd;
	url_state *st = URLST(self);
	url_parts *p = parts(st);
	if (!p->decomposable)
		return 0;
	size_t n = strlen(p->path);
	int slash = n > 1 && p->path[n - 1] == '/';
	char *s = sub(p->path, slash ? n - 1 : n);
	const char *name = strrchr(s, '/');
	const char *ext = extension_of(name ? name + 1 : s);
	size_t keep = *ext ? strlen(s) - strlen(ext) - 1 : strlen(s);
	char *body = sub(s, keep), *path = cat3(body, slash ? "/" : "", "");
	free(s);
	free(body);
	return with_path(st, path);
}

/* a NUL-terminated UTF-8 path that lives until the pool drains (inside an NSData) */
void *url_m_file_system_representation(id self, SEL _cmd)
{
	(void)_cmd;
	const char *p = path_of(URLST(self));
	if (!p)
		return NULL;
	id d = MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)p, (uint32_t)strlen(p) + 1);
	return (void *)(uintptr_t)MSG(d, S("bytes"));
}

signed char url_m_get_file_system_representation(id self, SEL _cmd, void *buf, unsigned int max)
{
	(void)_cmd;
	const char *p = path_of(URLST(self));
	if (!p || !buf || strlen(p) + 1 > max)
		return 0;
	memcpy(buf, p, strlen(p) + 1);
	return 1;
}

signed char url_m_check_reachable(id self, SEL _cmd, void *err)
{
	(void)_cmd;
	url_state *st = URLST(self);
	const char *p = is_file(st) ? path_of(st) : NULL;
	vfs_stat_t vs;
	if (p && vfs_stat(p, &vs) == 0)
		return 1;
	if (err) {
		id info = MSG(CLS("NSMutableDictionary"), S("dictionary"));
		MSG(info, S("setObject:forKey:"), self, nsstr_const("NSURL"));
		if (p)
			MSG(info, S("setObject:forKey:"), nsstr(p), nsstr_const("NSFilePath"));
		id e = MSG(CLS("NSError"), S("errorWithDomain:code:userInfo:"), nsstr_const("NSCocoaErrorDomain"),
		           (uint32_t)(p ? 260 : 262), info);
		memcpy(err, &e, 4);
	}
	return 0;
}

signed char url_m_is_equal(id self, SEL _cmd, id o)
{
	(void)_cmd;
	if (o == self)
		return 1;
	url_state *a = URLST(self), *b = URLST(o);
	if (!b || strcmp(a->s, b->s))
		return 0;
	if (a->base == b->base)
		return 1;
	url_state *ba = URLST(a->base), *bb = URLST(b->base);
	return ba && bb && !strcmp(abs_string(ba), abs_string(bb));
}

unsigned int url_m_hash(id self, SEL _cmd)
{
	(void)_cmd;
	uint32_t n;
	const char *s = URLST(self)->s;
	uint16_t *u = utf8_to_u16(s, strlen(s), &n);
	uint32_t h = nsstr_hash(u, n);
	free(u);
	return h;
}

id url_m_copy(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_retain(self); }

id url_m_description(id self, SEL _cmd)
{
	(void)_cmd;
	url_state *st = URLST(self), *b = URLST(st->base);
	if (!b)
		return nsstr(st->s);
	char *s = cat3(st->s, " -- ", abs_string(b));
	id r = nsstr(s);
	free(s);
	return r;
}

void url_m_dealloc(id self, SEL _cmd)
{
	url_state *st = objc_state(self);
	if (st)
		objc_release(st->base);
	SUPER("NSURL", self, _cmd);
}

/* ---- header lists (case-insensitive names, insertion order) ---------------------------- */

typedef struct { char *name, *value; } header;
typedef struct { header *h; int n, cap; } header_list;

static void headers_clear(header_list *l)
{
	for (int i = 0; i < l->n; i++) {
		free(l->h[i].name);
		free(l->h[i].value);
	}
	free(l->h);
	l->h = NULL;
	l->n = l->cap = 0;
}

static int headers_find(const header_list *l, const char *name)
{
	for (int i = 0; i < l->n; i++)
		if (!strcasecmp(l->h[i].name, name))
			return i;
	return -1;
}

static void headers_add(header_list *l, const char *name, const char *value)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 8;
		l->h = realloc(l->h, (size_t)l->cap * sizeof(header));
	}
	l->h[l->n].name = strdup(name);
	l->h[l->n].value = strdup(value);
	l->n++;
}

static void headers_copy(header_list *to, const header_list *from)
{
	memset(to, 0, sizeof(*to));
	for (int i = 0; i < from->n; i++)
		headers_add(to, from->h[i].name, from->h[i].value);
}

/* an autoreleased NSDictionary of the headers */
static id headers_dict(const header_list *l)
{
	id d = MSG(CLS("NSMutableDictionary"), S("dictionary"));
	for (int i = 0; i < l->n; i++)
		MSG(d, S("setObject:forKey:"), nsstr(l->h[i].value), nsstr(l->h[i].name));
	return MSG(CLS("NSDictionary"), S("dictionaryWithDictionary:"), d);
}

/* ---- NSURLRequest: {url, policy, timeout, method, headers, body, cookies, mainDoc} ---- */

typedef struct {
	id url, body, main_doc;
	uint32_t policy, service;
	double timeout;
	char *method;
	header_list headers;
	int cookies, cellular, pipelining;
} req_state;

static void req_free(void *p)
{
	req_state *st = p;
	free(st->method);
	headers_clear(&st->headers);
	free(st);
}

static req_state *fresh_req(void)
{
	req_state *st = calloc(1, sizeof(*st));
	st->timeout = 60;
	st->method = strdup("GET");
	st->cookies = st->cellular = 1;
	return st;
}

static req_state *RQ(id r)
{
	req_state *st = objc_state(r);
	if (!st) {
		st = fresh_req();
		objc_set_state(r, st, req_free);
	}
	return st;
}

static id init_request(id self, id url, int has_policy, uint32_t policy, double timeout)
{
	req_state *old = objc_state(self);
	if (old) {
		objc_release(old->url);
		objc_release(old->body);
		objc_release(old->main_doc);
	}
	req_state *st = fresh_req();
	st->url = objc_retain(url);
	if (has_policy) {
		st->policy = policy;
		st->timeout = timeout;
	}
	objc_set_state(self, st, req_free);
	return self;
}

/* +1 copy of a request as an instance of cls */
static id clone_request(id src, Class cls)
{
	req_state *s = RQ(src), *st = calloc(1, sizeof(*st));
	*st = *s;
	st->method = strdup(s->method);
	headers_copy(&st->headers, &s->headers);
	objc_retain(st->url);
	objc_retain(st->body);
	objc_retain(st->main_doc);
	id o = objc_alloc(cls);
	objc_set_state(o, st, req_free);
	return o;
}

static void set_obj(id *slot, id v)
{
	id old = *slot;
	*slot = objc_retain(v);
	objc_release(old);
}

/* the URL of any request (a subclass without our state answers -URL) */
static id request_url(id req)
{
	req_state *st = req && objc_is_kind(req, CLS("NSURLRequest")) ? objc_state(req) : NULL;
	return st ? st->url : MSG(req, S("URL"));
}

id url_m_req_with_url(id cls, SEL _cmd, id url) { (void)_cmd; return objc_autorelease(init_request(objc_alloc(cls), url, 0, 0, 0)); }

id url_m_req_with_url_policy(id cls, SEL _cmd, id url, unsigned int policy, double timeout)
{
	(void)_cmd;
	return objc_autorelease(init_request(objc_alloc(cls), url, 1, policy, timeout));
}

id url_m_req_init(id self, SEL _cmd) { (void)_cmd; return init_request(self, 0, 0, 0, 0); }
id url_m_req_init_url(id self, SEL _cmd, id url) { (void)_cmd; return init_request(self, url, 0, 0, 0); }

id url_m_req_init_url_policy(id self, SEL _cmd, id url, unsigned int policy, double timeout)
{
	(void)_cmd;
	return init_request(self, url, 1, policy, timeout);
}

id url_m_req_url(id self, SEL _cmd) { (void)_cmd; return RQ(self)->url; }
unsigned int url_m_req_cache_policy(id self, SEL _cmd) { (void)_cmd; return RQ(self)->policy; }
double url_m_req_timeout(id self, SEL _cmd) { (void)_cmd; return RQ(self)->timeout; }
id url_m_req_main_doc(id self, SEL _cmd) { (void)_cmd; return RQ(self)->main_doc; }
unsigned int url_m_req_service(id self, SEL _cmd) { (void)_cmd; return RQ(self)->service; }
signed char url_m_req_cellular(id self, SEL _cmd) { (void)_cmd; return (signed char)RQ(self)->cellular; }
id url_m_req_method(id self, SEL _cmd) { (void)_cmd; return nsstr(RQ(self)->method); }
id url_m_req_body(id self, SEL _cmd) { (void)_cmd; return RQ(self)->body; }
id url_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
signed char url_m_req_cookies(id self, SEL _cmd) { (void)_cmd; return (signed char)RQ(self)->cookies; }
signed char url_m_req_pipelining(id self, SEL _cmd) { (void)_cmd; return (signed char)RQ(self)->pipelining; }

id url_m_req_all_headers(id self, SEL _cmd)
{
	(void)_cmd;
	req_state *st = RQ(self);
	return st->headers.n ? headers_dict(&st->headers) : 0;
}

id url_m_req_header(id self, SEL _cmd, id field)
{
	(void)_cmd;
	const char *f = field ? nsstr_utf8(field) : NULL;
	req_state *st = RQ(self);
	int i = f ? headers_find(&st->headers, f) : -1;
	return i >= 0 ? nsstr(st->headers.h[i].value) : 0;
}

id url_m_req_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return objc_is_kind(self, CLS("NSMutableURLRequest")) ? clone_request(self, CLS("NSURLRequest")) : objc_retain(self);
}

id url_m_req_mutable_copy(id self, SEL _cmd, void *zone)
{
	(void)_cmd;
	(void)zone;
	return clone_request(self, CLS("NSMutableURLRequest"));
}

id url_m_req_description(id self, SEL _cmd)
{
	(void)_cmd;
	url_state *u = URLST(RQ(self)->url);
	char *s = cat3(object_class_name(self), " ", u ? abs_string(u) : "(null)");
	char *t = cat3("<", s, ">");
	id r = nsstr(t);
	free(s);
	free(t);
	return r;
}

void url_m_req_dealloc(id self, SEL _cmd)
{
	req_state *st = objc_state(self);
	if (st) {
		objc_release(st->url);
		objc_release(st->body);
		objc_release(st->main_doc);
	}
	SUPER("NSURLRequest", self, _cmd);
}

/* ---- NSMutableURLRequest ------------------------------------------------------------- */

void url_m_req_set_url(id self, SEL _cmd, id url) { (void)_cmd; set_obj(&RQ(self)->url, url); }
void url_m_req_set_cache_policy(id self, SEL _cmd, unsigned int p) { (void)_cmd; RQ(self)->policy = p; }
void url_m_req_set_timeout(id self, SEL _cmd, double t) { (void)_cmd; RQ(self)->timeout = t; }
void url_m_req_set_main_doc(id self, SEL _cmd, id url) { (void)_cmd; set_obj(&RQ(self)->main_doc, url); }
void url_m_req_set_service(id self, SEL _cmd, unsigned int v) { (void)_cmd; RQ(self)->service = v; }
void url_m_req_set_cellular(id self, SEL _cmd, signed char v) { (void)_cmd; RQ(self)->cellular = v != 0; }
void url_m_req_set_cookies(id self, SEL _cmd, signed char v) { (void)_cmd; RQ(self)->cookies = v != 0; }
void url_m_req_set_pipelining(id self, SEL _cmd, signed char v) { (void)_cmd; RQ(self)->pipelining = v != 0; }
void url_m_ignore_obj(id self, SEL _cmd, id o) { (void)self; (void)_cmd; (void)o; }

void url_m_req_set_method(id self, SEL _cmd, id m)
{
	(void)_cmd;
	req_state *st = RQ(self);
	const char *s = m ? nsstr_utf8(m) : NULL;
	free(st->method);
	st->method = strdup(s && s[0] ? s : "GET");
}

void url_m_req_set_body(id self, SEL _cmd, id body)
{
	(void)_cmd;
	req_state *st = RQ(self);
	id old = st->body;
	st->body = body ? MSG(body, S("copy")) : 0;
	objc_release(old);
}

void url_m_req_set_header(id self, SEL _cmd, id value, id field)
{
	(void)_cmd;
	const char *f = field ? nsstr_utf8(field) : NULL;
	if (!f)
		return;
	const char *v = value ? nsstr_utf8(value) : NULL;
	header_list *l = &RQ(self)->headers;
	int i = headers_find(l, f);
	if (!v) {
		if (i >= 0) {
			free(l->h[i].name);
			free(l->h[i].value);
			memmove(l->h + i, l->h + i + 1, (size_t)(l->n - i - 1) * sizeof(header));
			l->n--;
		}
		return;
	}
	if (i < 0) {
		headers_add(l, f, v);
		return;
	}
	free(l->h[i].name);   /* the new spelling of the name, in the old place */
	free(l->h[i].value);
	l->h[i].name = strdup(f);
	l->h[i].value = strdup(v);
}

void url_m_req_add_header(id self, SEL _cmd, id value, id field)
{
	(void)_cmd;
	const char *f = field ? nsstr_utf8(field) : NULL, *v = value ? nsstr_utf8(value) : NULL;
	if (!f || !v)
		return;
	header_list *l = &RQ(self)->headers;
	int i = headers_find(l, f);
	if (i < 0) {
		headers_add(l, f, v);
		return;
	}
	char *joined = cat3(l->h[i].value, ",", v);
	free(l->h[i].value);
	l->h[i].value = joined;
}

void url_m_req_set_all_headers(id self, SEL _cmd, id dict)
{
	(void)_cmd;
	header_list *l = &RQ(self)->headers;
	headers_clear(l);
	if (!dict)
		return;
	id keys = MSG(dict, S("allKeys"));
	uint32_t n = MSG(keys, S("count"));
	for (uint32_t i = 0; i < n; i++) {
		id k = MSG(keys, S("objectAtIndex:"), i);
		const char *f = nsstr_utf8(k), *s = nsstr_utf8(MSG(dict, S("objectForKey:"), k));
		if (!f || !s)
			continue;
		int at = headers_find(l, f);
		if (at >= 0) {
			free(l->h[at].value);
			l->h[at].value = strdup(s);
		} else {
			headers_add(l, f, s);
		}
	}
}

/* ---- NSURLResponse / NSHTTPURLResponse -------------------------------------------------- */

typedef struct {
	id url;
	char *mime, *encoding;      /* NULL = nil */
	int64_t length;
	int status;
	header_list headers;
} resp_state;

static void resp_free(void *p)
{
	resp_state *st = p;
	free(st->mime);
	free(st->encoding);
	headers_clear(&st->headers);
	free(st);
}

static resp_state *RS(id r)
{
	resp_state *st = objc_state(r);
	if (!st) {
		st = calloc(1, sizeof(*st));
		st->length = -1;
		objc_set_state(r, st, resp_free);
	}
	return st;
}

static id init_response(id self, id url, const char *mime, int64_t length, const char *encoding)
{
	resp_state *old = objc_state(self);
	if (old)
		objc_release(old->url);
	resp_state *st = calloc(1, sizeof(*st));
	st->url = objc_retain(url);
	st->mime = mime ? strdup(mime) : NULL;
	st->length = length;
	st->encoding = encoding ? strdup(encoding) : NULL;
	objc_set_state(self, st, resp_free);
	return self;
}

static id file_response(id url, const char *path, uint32_t length)
{
	return objc_autorelease(init_response(objc_alloc(CLS("NSURLResponse")), url, mime_type_of(path), length, NULL));
}

static id cstr_or_nil(const char *s) { return s ? nsstr(s) : 0; }

id url_m_resp_init(id self, SEL _cmd, id url, id mime, int length, id encoding)
{
	(void)_cmd;
	return init_response(self, url, mime ? nsstr_utf8(mime) : NULL, length, encoding ? nsstr_utf8(encoding) : NULL);
}

id url_m_resp_url(id self, SEL _cmd) { (void)_cmd; return RS(self)->url; }
id url_m_resp_mime(id self, SEL _cmd) { (void)_cmd; return cstr_or_nil(RS(self)->mime); }
int64_t url_m_resp_length(id self, SEL _cmd) { (void)_cmd; return RS(self)->length; }
id url_m_resp_encoding(id self, SEL _cmd) { (void)_cmd; return cstr_or_nil(RS(self)->encoding); }

id url_m_resp_suggested_filename(id self, SEL _cmd)
{
	(void)_cmd;
	url_state *u = URLST(RS(self)->url);
	const char *p = u ? path_of(u) : NULL;
	char *name = p ? last_component(p) : strdup("");
	id r = nsstr(name[0] && strcmp(name, "/") ? name : "Unknown");
	free(name);
	return r;
}

id url_m_resp_copy(id self, SEL _cmd, void *zone) { (void)_cmd; (void)zone; return objc_retain(self); }

void url_m_resp_dealloc(id self, SEL _cmd)
{
	resp_state *st = objc_state(self);
	if (st)
		objc_release(st->url);
	SUPER("NSURLResponse", self, _cmd);
}

static char *trimmed(const char *s, size_t n)
{
	while (n && (*s == ' ' || *s == '\t')) {
		s++;
		n--;
	}
	while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
		n--;
	return sub(s, n);
}

/* "text/xml; charset=utf-8": the MIME type and the charset parameter */
static void parse_content_type(resp_state *st, const char *s)
{
	size_t m = strcspn(s, ";");
	free(st->mime);
	st->mime = trimmed(s, m);
	for (const char *q = s + m; *q == ';';) {
		q++;
		size_t len = strcspn(q, ";");
		char *param = trimmed(q, len);
		if (!strncasecmp(param, "charset", 7)) {
			const char *v = param + 7;
			while (*v == ' ' || *v == '\t')
				v++;
			if (*v == '=') {
				v++;
				while (*v == ' ' || *v == '\t')
					v++;
				if (*v == '"')
					v++;
				size_t vl = strcspn(v, "\";");
				if (vl) {
					free(st->encoding);
					st->encoding = sub(v, vl);
				}
			}
		}
		free(param);
		q += len;
	}
}

id url_m_http_resp_init(id self, SEL _cmd, id url, int status, id version, id fields)
{
	(void)_cmd;
	(void)version;
	init_response(self, url, NULL, -1, NULL);
	resp_state *st = RS(self);
	st->status = status;
	if (!fields)
		return self;
	id keys = MSG(fields, S("allKeys"));
	uint32_t n = MSG(keys, S("count"));
	for (uint32_t i = 0; i < n; i++) {
		id k = MSG(keys, S("objectAtIndex:"), i);
		const char *f = nsstr_utf8(k), *s = nsstr_utf8(MSG(fields, S("objectForKey:"), k));
		if (!f || !s)
			continue;
		headers_add(&st->headers, f, s);
		if (!strcasecmp(f, "content-type"))
			parse_content_type(st, s);
		if (!strcasecmp(f, "content-length")) {
			char *t = trimmed(s, strlen(s));
			if (t[0] && !t[strspn(t, "0123456789")])
				st->length = strtoll(t, NULL, 10);
			free(t);
		}
	}
	return self;
}

int url_m_http_status(id self, SEL _cmd) { (void)_cmd; return RS(self)->status; }
id url_m_http_all_headers(id self, SEL _cmd) { (void)_cmd; return headers_dict(&RS(self)->headers); }

id url_m_http_status_text(id cls, SEL _cmd, int code)
{
	(void)cls;
	(void)_cmd;
	static const struct { int code; const char *text; } TEXT[] = {
		{ 200, "no error" }, { 201, "created" }, { 204, "no content" }, { 301, "moved permanently" },
		{ 302, "found" }, { 304, "not modified" }, { 400, "bad request" }, { 401, "unauthorized" },
		{ 403, "forbidden" }, { 404, "not found" }, { 500, "internal server error" }, { 503, "service unavailable" },
	};
	for (size_t i = 0; i < sizeof(TEXT) / sizeof(TEXT[0]); i++)
		if (TEXT[i].code == code)
			return nsstr(TEXT[i].text);
	return nsstr(code >= 500 ? "server error" : code >= 400 ? "client error" : code >= 300 ? "redirected"
	             : code >= 200 ? "success" : "informational");
}

/* ---- NSURLConnection ------------------------------------------------------------------- */

enum { ERR_BAD_URL = -1000, ERR_UNSUPPORTED = -1002, ERR_OFFLINE = -1009, ERR_NO_FILE = -1100, ERR_IS_DIR = -1101 };

static const char *url_error_text(int code)
{
	switch (code) {
	case ERR_BAD_URL: return "bad URL";
	case ERR_UNSUPPORTED: return "unsupported URL";
	case ERR_OFFLINE: return "The Internet connection appears to be offline.";
	case ERR_NO_FILE: return "The requested URL was not found on this server.";
	default: return "file is directory";
	}
}

/* autoreleased NSError in NSURLErrorDomain */
static id url_error(int code, id url)
{
	id info = MSG(CLS("NSMutableDictionary"), S("dictionary"));
	MSG(info, S("setObject:forKey:"), nsstr(url_error_text(code)), nsstr_const("NSLocalizedDescription"));
	url_state *st = URLST(url);
	if (st) {
		MSG(info, S("setObject:forKey:"), nsstr(abs_string(st)), nsstr_const("NSErrorFailingURLStringKey"));
		MSG(info, S("setObject:forKey:"), url, nsstr_const("NSErrorFailingURLKey"));
	}
	return MSG(CLS("NSError"), S("errorWithDomain:code:userInfo:"), nsstr_const("NSURLErrorDomain"), (uint32_t)code,
	           MSG(CLS("NSDictionary"), S("dictionaryWithDictionary:"), info));
}

static int network_scheme(const char *s) { return !strcmp(s, "http") || !strcmp(s, "https") || !strcmp(s, "ftp"); }

/* what loading url gives: 1 and a normalized path (malloc'ed) for file URLs, else 0 and an error code */
static int load_target(id url, char **path, int *code)
{
	url_state *st = URLST(url);
	*path = NULL;
	if (!st) {
		*code = ERR_BAD_URL;
		return 0;
	}
	if (is_file(st)) {
		const char *p = path_of(st);
		*path = p ? vfs_normalize(p) : NULL;
		if (!*path)
			*code = ERR_BAD_URL;
		return *path != NULL;
	}
	char *scheme = strdup(parts(st)->scheme ? parts(st)->scheme : "");
	str_lower(scheme);
	*code = network_scheme(scheme) ? ERR_OFFLINE : ERR_UNSUPPORTED;
	free(scheme);
	return 0;
}

/* the bytes of a file target (malloc'ed) or NULL with the failure code */
static uint8_t *load_file(const char *path, uint32_t *n, int *code)
{
	vfs_stat_t vs;
	if (vfs_stat(path, &vs) != 0) {
		*code = ERR_NO_FILE;
		return NULL;
	}
	uint8_t *bytes = vs.type == VFS_FILE ? vfs_read_all(path, n) : NULL;
	if (!bytes)
		*code = ERR_IS_DIR;
	return bytes;
}

typedef struct {
	id request, delegate;
	int started, cancelled, ended, held, in_callback, finished;
} conn_state;

static void end_load(id conn, conn_state *st)
{
	if (st->ended)
		return;
	st->ended = 1;
	id d = st->delegate;
	st->delegate = 0;
	objc_release(d);
	if (st->held) {   /* the loading system's reference (may dealloc conn) */
		st->held = 0;
		objc_release(conn);
	}
}

static void callout(conn_state *st, SEL sel, id conn, id arg, int nargs)
{
	id d = st->delegate;
	if (!d || !objc_responds(d, sel))
		return;
	st->in_callback = 1;
	if (nargs == 1)
		MSG(d, sel, conn);
	else
		MSG(d, sel, conn, arg);
	st->in_callback = 0;
}

/* the run loop post: response, data and finish, or the failure */
static void deliver(void *arg)
{
	id conn = (id)(uintptr_t)arg;
	conn_state *st = objc_state(conn);
	if (st->cancelled) {
		end_load(conn, st);
		return;
	}
	id url = request_url(st->request);
	char *path;
	int code = 0;
	uint8_t *bytes = NULL;
	uint32_t n = 0;
	if (load_target(url, &path, &code))
		bytes = load_file(path, &n, &code);
	if (!bytes) {
		callout(st, S("connection:didFailWithError:"), conn, url_error(code, url), 2);
		free(path);
		end_load(conn, st);
		return;
	}
	callout(st, S("connection:didReceiveResponse:"), conn, file_response(url, path, n), 2);
	free(path);
	if (!st->cancelled && n) {
		id data = MSG(CLS("NSData"), S("dataWithBytesNoCopy:length:freeWhenDone:"), (uint32_t)(uintptr_t)bytes, n, 1);
		bytes = NULL;
		callout(st, S("connection:didReceiveData:"), conn, data, 2);
	}
	free(bytes);
	if (!st->cancelled) {
		st->finished = 1;
		callout(st, S("connectionDidFinishLoading:"), conn, 0, 1);
	}
	end_load(conn, st);
}

static void start(id conn)
{
	conn_state *st = objc_state(conn);
	if (!st || st->started || st->cancelled)
		return;
	st->started = st->held = 1;
	objc_retain(conn);
	rl_post(deliver, (void *)(uintptr_t)conn);
}

static id init_connection(id self, id req, id delegate, int start_now)
{
	if (!req) {
		objc_release(self);
		return 0;
	}
	conn_state *st = calloc(1, sizeof(*st));
	st->request = MSG(req, S("copy"));
	st->delegate = objc_retain(delegate);
	objc_set_state(self, st, free);
	if (start_now)
		start(self);
	return self;
}

id url_m_conn_with_request(id cls, SEL _cmd, id req, id delegate)
{
	(void)_cmd;
	id c = init_connection(objc_alloc(cls), req, delegate, 1);
	return c ? objc_autorelease(c) : 0;
}

id url_m_conn_init(id self, SEL _cmd, id req, id delegate) { (void)_cmd; return init_connection(self, req, delegate, 1); }

id url_m_conn_init_start(id self, SEL _cmd, id req, id delegate, signed char now)
{
	(void)_cmd;
	return init_connection(self, req, delegate, now != 0);
}

signed char url_m_conn_can_handle(id cls, SEL _cmd, id req)
{
	(void)cls;
	(void)_cmd;
	url_state *st = req ? URLST(request_url(req)) : NULL;
	if (!st)
		return 0;
	char *s = strdup(parts(st)->scheme ? parts(st)->scheme : "");
	str_lower(s);
	int ok = !strcmp(s, "file") || network_scheme(s) || !strcmp(s, "data");
	free(s);
	return (signed char)ok;
}

static void set_out(void *p, id v)
{
	if (p)
		memcpy(p, &v, 4);
}

id url_m_conn_send_sync(id cls, SEL _cmd, id req, void *resp_out, void *err_out)
{
	(void)cls;
	(void)_cmd;
	id url = req ? request_url(req) : 0;
	char *path;
	int code = 0;
	uint8_t *bytes = NULL;
	uint32_t n = 0;
	if (load_target(url, &path, &code))
		bytes = load_file(path, &n, &code);
	if (bytes) {
		set_out(resp_out, file_response(url, path, n));
		free(path);
		return MSG(CLS("NSData"), S("dataWithBytesNoCopy:length:freeWhenDone:"), (uint32_t)(uintptr_t)bytes, n, 1);
	}
	free(path);
	set_out(resp_out, 0);
	set_out(err_out, url_error(code, url));
	return 0;
}

void url_m_conn_start(id self, SEL _cmd) { (void)_cmd; start(self); }

void url_m_conn_cancel(id self, SEL _cmd)
{
	(void)_cmd;
	conn_state *st = objc_state(self);
	if (!st || st->cancelled || st->ended || st->finished)
		return;
	st->cancelled = 1;
	if (!st->in_callback) {   /* iOS releases the delegate at once */
		id d = st->delegate;
		st->delegate = 0;
		objc_release(d);
	}
	if (!st->started)
		end_load(self, st);
}

void url_m_ignore_obj2(id self, SEL _cmd, id a, id b) { (void)self; (void)_cmd; (void)a; (void)b; }

id url_m_conn_request(id self, SEL _cmd)
{
	(void)_cmd;
	conn_state *st = objc_state(self);
	return st ? st->request : 0;
}

void url_m_conn_dealloc(id self, SEL _cmd)
{
	conn_state *st = objc_state(self);
	if (st) {
		objc_release(st->request);
		if (!st->ended) {
			objc_release(st->delegate);
			st->delegate = 0;
		}
	}
	SUPER("NSURLConnection", self, _cmd);
}

/* ---- constants (X lines in url.def) --------------------------------------------------- */

uint32_t hle_NSURLAuthenticationMethodDefault, hle_NSURLAuthenticationMethodServerTrust;
uint32_t hle_NSURLErrorFailingURLStringErrorKey, hle_NSURLProtectionSpaceHTTPProxy;

void url_init(void)
{
	hle_NSURLAuthenticationMethodDefault = nsstr_const("NSURLAuthenticationMethodDefault");
	hle_NSURLAuthenticationMethodServerTrust = nsstr_const("NSURLAuthenticationMethodServerTrust");
	hle_NSURLErrorFailingURLStringErrorKey = nsstr_const("NSErrorFailingURLStringKey");
	hle_NSURLProtectionSpaceHTTPProxy = nsstr_const("http");
}
