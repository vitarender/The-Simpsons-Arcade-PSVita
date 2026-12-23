/*
 * NSXMLParser and libxml2 subset HLE.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "fs/vfs.h"
#include "imports.h"
#include "log.h"
#include "objc.h"

/* libxml2's error codes (xmlParserErrors) */
enum {
	XML_ERR_DOCUMENT_START = 3, XML_ERR_DOCUMENT_EMPTY = 4, XML_ERR_DOCUMENT_END = 5, XML_ERR_INVALID_CHAR = 9,
	XML_ERR_UNDECLARED_ENTITY = 26, XML_ERR_LT_IN_ATTRIBUTE = 38, XML_ERR_ATTRIBUTE_NOT_STARTED = 39,
	XML_ERR_ATTRIBUTE_NOT_FINISHED = 40, XML_ERR_ATTRIBUTE_REDEFINED = 42, XML_ERR_LITERAL_NOT_STARTED = 43,
	XML_ERR_COMMENT_NOT_FINISHED = 45, XML_ERR_PI_NOT_FINISHED = 47, XML_ERR_CDATA_NOT_FINISHED = 63,
	XML_ERR_NAME_REQUIRED = 68, XML_ERR_GT_REQUIRED = 73, XML_ERR_TAG_NAME_MISMATCH = 76,
	XML_ERR_TAG_NOT_FINISHED = 77, XML_ERR_DELEGATE_ABORT = 512,
};

/* ==== the tokenizer (also used by plist.c, which declares it again: keep the two in step) ==== */

enum { XML_START = 1, XML_END, XML_TEXT, XML_CDATA, XML_COMMENT, XML_PI };
/* One event: START (name, attrs = name/value pairs, nattrs pairs), END (name),
 * TEXT (one run), CDATA, COMMENT (text/len), PI (name = target, text = data).
 * Strings are UTF-8; names and attributes are NUL-terminated. Return 0 to stop. */
typedef int (*xml_event_fn)(void *ctx, int kind, const char *name, const char *text, uint32_t len,
                            const char *const *attrs, int nattrs);
int xml_tokenize(const char *text, uint32_t n, xml_event_fn fn, void *ctx, int *line, int *col, char *msg,
                 uint32_t msg_size);
char *xml_text_utf8(const uint8_t *bytes, uint32_t n, uint32_t *out_len);

typedef struct {
	const char *s;
	uint32_t n, i;
	uint32_t line, line_start;
	int *out_line, *out_col;
	xml_event_fn fn;
	void *ctx;
	jmp_buf fail;
	int code;
	char *msg;
	uint32_t msg_size;
	char *buf;                  /* decoded text or attribute value */
	uint32_t blen, bcap;
	uint32_t *runs;             /* text: end offsets of the runs in buf */
	uint32_t nruns, rcap;
	char **stack;               /* open elements */
	uint32_t depth, scap;
	char **attrs;               /* the start tag being read: name, value, ... */
	uint32_t nattr, acap;
} xtok;

static void where(xtok *t)
{
	if (t->out_line)
		*t->out_line = (int)t->line;
	if (t->out_col)
		*t->out_col = (int)(t->i - t->line_start + 1);
}

static void xfail(xtok *t, int code, const char *fmt, ...) __attribute__((noreturn, format(printf, 3, 4)));
static void xfail(xtok *t, int code, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (t->msg && t->msg_size)
		vsnprintf(t->msg, t->msg_size, fmt, ap);
	va_end(ap);
	t->code = code;
	where(t);
	longjmp(t->fail, 1);
}

static void advance_to(xtok *t, uint32_t j)
{
	for (uint32_t k = t->i; k < j; k++) {
		if (t->s[k] == '\n') {
			t->line++;
			t->line_start = k + 1;
		}
	}
	t->i = j;
}

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

static void skip_ws(xtok *t)
{
	uint32_t j = t->i;
	while (j < t->n && is_ws(t->s[j]))
		j++;
	advance_to(t, j);
}

static int name_start(uint8_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == ':' || c >= 0xc3; }
static int name_char(uint8_t c) { return name_start(c) || (c >= '0' && c <= '9') || c == '.' || c == '-' || c >= 0x80; }

/* a name at the position, malloc'ed */
static char *read_name(xtok *t)
{
	if (t->i >= t->n || !name_start((uint8_t)t->s[t->i]))
		xfail(t, XML_ERR_NAME_REQUIRED, "name expected");
	uint32_t j = t->i + 1;
	while (j < t->n && name_char((uint8_t)t->s[j]))
		j++;
	char *name = strndup(t->s + t->i, j - t->i);
	advance_to(t, j);
	return name;
}

static void buf_put(xtok *t, const char *p, uint32_t n)
{
	if (t->blen + n + 1 > t->bcap) {
		uint32_t cap = t->bcap ? t->bcap : 256;
		while (cap < t->blen + n + 1)
			cap *= 2;
		t->buf = realloc(t->buf, cap);
		t->bcap = cap;
	}
	memcpy(t->buf + t->blen, p, n);
	t->blen += n;
	t->buf[t->blen] = 0;
}

static void push_run(xtok *t)
{
	if (t->nruns == t->rcap) {
		t->rcap = t->rcap ? t->rcap * 2 : 16;
		t->runs = realloc(t->runs, t->rcap * sizeof(uint32_t));
	}
	t->runs[t->nruns++] = t->blen;
}

static uint32_t utf8_put(char *out, uint32_t cp)
{
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xc0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3f));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char)(0xe0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
		out[2] = (char)(0x80 | (cp & 0x3f));
		return 3;
	}
	out[0] = (char)(0xf0 | (cp >> 18));
	out[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
	out[3] = (char)(0x80 | (cp & 0x3f));
	return 4;
}

/* replacement of the entity reference ent (without '&' and ';') into rep */
static uint32_t entity(xtok *t, const char *ent, uint32_t n, char *rep)
{
	static const struct { const char *name; char c; } predefined[] = {
		{ "lt", '<' }, { "gt", '>' }, { "amp", '&' }, { "apos", '\'' }, { "quot", '"' },
	};
	if (n && ent[0] == '#') {
		int hex = n > 1 && (ent[1] == 'x' || ent[1] == 'X');
		uint32_t k = hex ? 2 : 1, cp = 0;
		int ok = k < n;
		for (; k < n && ok; k++) {
			int c = (uint8_t)ent[k];
			int v = c >= '0' && c <= '9' ? c - '0'
			      : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10
			      : hex && c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
			if (v < 0)
				ok = 0;
			else if (cp <= 0x10ffff)
				cp = cp * (hex ? 16 : 10) + (uint32_t)v;
		}
		if (!ok || cp > 0x10ffff || cp == 0)
			xfail(t, XML_ERR_INVALID_CHAR, "invalid character reference &%.*s;", (int)n, ent);
		return utf8_put(rep, cp);
	}
	for (unsigned i = 0; i < sizeof(predefined) / sizeof(predefined[0]); i++) {
		if (strlen(predefined[i].name) == n && memcmp(predefined[i].name, ent, n) == 0) {
			rep[0] = predefined[i].c;
			return 1;
		}
	}
	xfail(t, XML_ERR_UNDECLARED_ENTITY, "Entity '%.*s' not defined", (int)n, ent);
}

/* Decodes s[a, b) into buf: line ends normalized (text: \r\n and \r become \n;
 * attributes: \r\n, \r, \t and \n become a space), entity references
 * resolved. Text is split into runs around each reference; an attribute is
 * one string. */
static void decode_runs(xtok *t, uint32_t a, uint32_t b, int attr)
{
	t->blen = 0;
	t->nruns = 0;
	buf_put(t, "", 0);
	uint32_t run_start = 0;
	for (uint32_t k = a; k < b;) {
		char c = t->s[k];
		if (c == '\r') {
			buf_put(t, attr ? " " : "\n", 1);
			k += k + 1 < b && t->s[k + 1] == '\n' ? 2 : 1;
			continue;
		}
		if (attr && (c == '\t' || c == '\n')) {
			buf_put(t, " ", 1);
			k++;
			continue;
		}
		if (c != '&') {
			buf_put(t, &c, 1);
			k++;
			continue;
		}
		const char *semi = memchr(t->s + k, ';', b - k);
		if (!semi)
			xfail(t, XML_ERR_UNDECLARED_ENTITY, "EntityRef: expecting ';'");
		char rep[4];
		uint32_t rn = entity(t, t->s + k + 1, (uint32_t)(semi - (t->s + k + 1)), rep);
		if (!attr && t->blen > run_start)
			push_run(t);
		buf_put(t, rep, rn);
		if (!attr) {
			push_run(t);
			run_start = t->blen;
		}
		k = (uint32_t)(semi - t->s) + 1;
	}
	if (attr ? !t->nruns : t->blen > run_start)
		push_run(t);
}

static void push_name(xtok *t, char *name)
{
	if (t->depth == t->scap) {
		t->scap = t->scap ? t->scap * 2 : 16;
		t->stack = realloc(t->stack, t->scap * sizeof(char *));
	}
	t->stack[t->depth++] = name;
}

static void push_attr(xtok *t, char *s)
{
	if (t->nattr == t->acap) {
		t->acap = t->acap ? t->acap * 2 : 16;
		t->attrs = realloc(t->attrs, t->acap * sizeof(char *));
	}
	t->attrs[t->nattr++] = s;
}

static void free_attrs(xtok *t)
{
	for (uint32_t k = 0; k < t->nattr; k++)
		free(t->attrs[k]);
	t->nattr = 0;
}

static const char *find(const xtok *t, uint32_t from, const char *what)
{
	size_t wn = strlen(what);
	for (uint32_t k = from; k + wn <= t->n; k++)
		if (t->s[k] == what[0] && memcmp(t->s + k, what, wn) == 0)
			return t->s + k;
	return NULL;
}

static int starts(const xtok *t, const char *what)
{
	size_t wn = strlen(what);
	return t->i + wn <= t->n && memcmp(t->s + t->i, what, wn) == 0;
}

/* an event; 0 when the handler stops the parse */
static int emit(xtok *t, int kind, const char *name, const char *text, uint32_t len, const char *const *attrs, int nattrs)
{
	where(t);
	return t->fn(t->ctx, kind, name, text, len, attrs, nattrs);
}

/* the element a start tag opens (t->i just after '<'); 0 when stopped */
static int start_tag(xtok *t)
{
	char *name = read_name(t);
	push_name(t, name);   /* owned by the stack from here, also on errors */
	for (;;) {
		uint32_t before = t->i;
		skip_ws(t);
		if (t->i < t->n && (t->s[t->i] == '>' || (t->s[t->i] == '/' && t->i + 1 < t->n && t->s[t->i + 1] == '>')))
			break;
		if (t->i >= t->n)
			xfail(t, XML_ERR_TAG_NOT_FINISHED, "Couldn't find end of Start Tag %s", name);
		if (t->i == before)
			xfail(t, XML_ERR_ATTRIBUTE_NOT_STARTED, "attributes construct error");
		char *an = read_name(t);
		push_attr(t, an);
		skip_ws(t);
		if (t->i >= t->n || t->s[t->i] != '=')
			xfail(t, XML_ERR_ATTRIBUTE_NOT_STARTED, "Specification mandates value for attribute %s", an);
		advance_to(t, t->i + 1);
		skip_ws(t);
		char q = t->i < t->n ? t->s[t->i] : 0;
		if (q != '"' && q != '\'')
			xfail(t, XML_ERR_LITERAL_NOT_STARTED, "AttValue: \" or ' expected");
		const char *e = memchr(t->s + t->i + 1, q, t->n - t->i - 1);
		if (!e)
			xfail(t, XML_ERR_ATTRIBUTE_NOT_FINISHED, "AttValue: quote expected");
		uint32_t vs = t->i + 1, ve = (uint32_t)(e - t->s);
		if (memchr(t->s + vs, '<', ve - vs))
			xfail(t, XML_ERR_LT_IN_ATTRIBUTE, "Unescaped '<' not allowed in attributes values");
		advance_to(t, ve + 1);
		for (uint32_t k = 0; k + 2 < t->nattr; k += 2)
			if (strcmp(t->attrs[k], an) == 0)
				xfail(t, XML_ERR_ATTRIBUTE_REDEFINED, "Attribute %s redefined", an);
		decode_runs(t, vs, ve, 1);
		push_attr(t, strndup(t->buf, t->blen));
	}
	int empty = t->s[t->i] == '/';
	advance_to(t, t->i + (empty ? 2 : 1));
	int go = emit(t, XML_START, name, NULL, 0, (const char *const *)t->attrs, (int)(t->nattr / 2));
	free_attrs(t);
	if (!go)
		return 0;
	if (empty) {
		go = emit(t, XML_END, name, NULL, 0, NULL, 0);
		free(t->stack[--t->depth]);
	}
	return go;
}

/* a whole document: events in order; 0, or the libxml2 code of the first error
 * (msg gets its text; *line / *col follow the position, also during events) */
int xml_tokenize(const char *text, uint32_t n, xml_event_fn fn, void *ctx, int *line, int *col, char *msg,
                 uint32_t msg_size)
{
	xtok tk = { .s = text, .n = n, .line = 1, .out_line = line, .out_col = col, .fn = fn, .ctx = ctx,
	            .msg = msg, .msg_size = msg_size };
	xtok *t = &tk;
	if (msg && msg_size)
		msg[0] = 0;
	int saw_root = 0, root_closed = 0, ret = 0;
	if (setjmp(t->fail)) {
		ret = t->code;
		goto done;
	}
	if (n >= 3 && (uint8_t)text[0] == 0xef && (uint8_t)text[1] == 0xbb && (uint8_t)text[2] == 0xbf)
		t->i = 3;   /* U+FEFF */
	while (t->i < n) {
		const char *lt = memchr(text + t->i, '<', n - t->i);
		uint32_t end = lt ? (uint32_t)(lt - text) : n;
		if (end > t->i) {
			if (!t->depth) {
				for (uint32_t k = t->i; k < end; k++)
					if (!is_ws(text[k]))
						xfail(t, root_closed ? XML_ERR_DOCUMENT_END : XML_ERR_DOCUMENT_START, "%s",
						      root_closed ? "Extra content at the end of the document" : "Start tag expected, '<' not found");
				advance_to(t, end);
			} else {
				decode_runs(t, t->i, end, 0);
				advance_to(t, end);
				for (uint32_t r = 0, from = 0; r < t->nruns; from = t->runs[r++])
					if (!emit(t, XML_TEXT, NULL, t->buf + from, t->runs[r] - from, NULL, 0))
						goto done;
			}
		}
		if (!lt)
			break;
		advance_to(t, end);
		if (starts(t, "<!--")) {
			const char *e = find(t, t->i + 4, "-->");
			if (!e)
				xfail(t, XML_ERR_COMMENT_NOT_FINISHED, "Comment not terminated");
			uint32_t bs = t->i + 4, be = (uint32_t)(e - text);
			advance_to(t, be + 3);
			if (!emit(t, XML_COMMENT, NULL, text + bs, be - bs, NULL, 0))
				goto done;
			continue;
		}
		if (starts(t, "<![CDATA[")) {
			if (!t->depth)
				xfail(t, XML_ERR_DOCUMENT_START, "CDATA outside the root element");
			const char *e = find(t, t->i + 9, "]]>");
			if (!e)
				xfail(t, XML_ERR_CDATA_NOT_FINISHED, "CData section not finished");
			uint32_t bs = t->i + 9, be = (uint32_t)(e - text);
			advance_to(t, be + 3);
			if (!emit(t, XML_CDATA, NULL, text + bs, be - bs, NULL, 0))
				goto done;
			continue;
		}
		if (starts(t, "<!DOCTYPE")) {   /* skip the declaration and its internal subset */
			uint32_t j = t->i + 9;
			int depth = 0;
			for (; j < n; j++) {
				char c = text[j];
				if (c == '[') {
					depth++;
				} else if (c == ']') {
					depth--;
				} else if (c == '>' && depth <= 0) {
					break;
				} else if (c == '"' || c == '\'') {
					const char *q = memchr(text + j + 1, c, n - j - 1);
					if (!q) {
						j = n;
						break;
					}
					j = (uint32_t)(q - text);
				}
			}
			if (j >= n)
				xfail(t, XML_ERR_GT_REQUIRED, "DOCTYPE improperly terminated");
			advance_to(t, j + 1);
			continue;
		}
		if (starts(t, "<?")) {
			const char *e = find(t, t->i + 2, "?>");
			if (!e)
				xfail(t, XML_ERR_PI_NOT_FINISHED, "PI not terminated");
			uint32_t bs = t->i + 2, be = (uint32_t)(e - text), te = bs;
			advance_to(t, be + 2);
			while (te < be && !is_ws(text[te]) && text[te] != '\f' && text[te] != '\v')
				te++;
			uint32_t ds = te;
			while (ds < be && (is_ws(text[ds]) || text[ds] == '\f' || text[ds] == '\v'))
				ds++;
			if (te == bs)   /* no target before the whitespace: the whole body is the target */
				te = ds = be;
			if (te - bs == 3 && strncasecmp(text + bs, "xml", 3) == 0)
				continue;   /* the XML declaration is not a PI */
			char *target = strndup(text + bs, te - bs);
			int go = emit(t, XML_PI, target, text + ds, be - ds, NULL, 0);
			free(target);
			if (!go)
				goto done;
			continue;
		}
		if (t->i + 1 < n && text[t->i + 1] == '/') {   /* an end tag */
			advance_to(t, t->i + 2);
			char *name = read_name(t);
			skip_ws(t);
			if (t->i >= n || text[t->i] != '>') {
				free(name);
				xfail(t, XML_ERR_GT_REQUIRED, "expected '>'");
			}
			advance_to(t, t->i + 1);
			if (!t->depth || strcmp(t->stack[t->depth - 1], name) != 0) {
				char open[128], close[128];
				snprintf(open, sizeof(open), "%s", t->depth ? t->stack[t->depth - 1] : "(none)");
				snprintf(close, sizeof(close), "%s", name);
				free(name);
				xfail(t, XML_ERR_TAG_NAME_MISMATCH, "Opening and ending tag mismatch: %s and %s", open, close);
			}
			free(t->stack[--t->depth]);
			int go = emit(t, XML_END, name, NULL, 0, NULL, 0);
			free(name);
			if (!go)
				goto done;
			if (!t->depth)
				root_closed = 1;
			continue;
		}
		advance_to(t, t->i + 1);   /* a start tag */
		if (root_closed)
			xfail(t, XML_ERR_DOCUMENT_END, "Extra content at the end of the document");
		saw_root = 1;
		if (!start_tag(t))
			goto done;
		if (!t->depth)
			root_closed = 1;
	}
	if (t->depth)
		xfail(t, XML_ERR_TAG_NOT_FINISHED, "Premature end of data in tag %s", t->stack[t->depth - 1]);
	if (!saw_root)
		xfail(t, XML_ERR_DOCUMENT_EMPTY, "Document is empty");
done:
	free_attrs(t);
	free(t->attrs);
	while (t->depth)
		free(t->stack[--t->depth]);
	free(t->stack);
	free(t->buf);
	free(t->runs);
	return ret;
}

/* ---- document bytes -> UTF-8 text ---------------------------------------------------- */

/* strict UTF-8 (no overlong forms, no surrogates), as a fatal TextDecoder */
static int utf8_valid(const uint8_t *s, uint32_t n)
{
	for (uint32_t i = 0; i < n;) {
		uint8_t c = s[i];
		if (c < 0x80) {
			i++;
			continue;
		}
		uint32_t need, cp;
		if (c >= 0xc2 && c <= 0xdf) {
			need = 1;
			cp = c & 0x1f;
		} else if (c >= 0xe0 && c <= 0xef) {
			need = 2;
			cp = c & 0x0f;
		} else if (c >= 0xf0 && c <= 0xf4) {
			need = 3;
			cp = c & 0x07;
		} else {
			return 0;
		}
		for (uint32_t k = 1; k <= need; k++) {
			if (i + k >= n || (s[i + k] & 0xc0) != 0x80)
				return 0;
			cp = (cp << 6) | (s[i + k] & 0x3f);
		}
		if ((need == 2 && (cp < 0x800 || (cp >= 0xd800 && cp < 0xe000))) || (need == 3 && (cp < 0x10000 || cp > 0x10ffff)))
			return 0;
		i += need + 1;
	}
	return 1;
}

static char *u16_bytes_to_utf8(const uint8_t *b, uint32_t n, int big, uint32_t *out_len)
{
	uint32_t units = n / 2;
	uint16_t *u = malloc((units + 1) * sizeof(uint16_t));
	for (uint32_t k = 0; k < units; k++)
		u[k] = big ? (uint16_t)(b[2 * k] << 8 | b[2 * k + 1]) : (uint16_t)(b[2 * k + 1] << 8 | b[2 * k]);
	char *s = u16_to_utf8(u, units);
	free(u);
	if (out_len)
		*out_len = (uint32_t)strlen(s);
	return s;
}

static char *dup_bytes(const uint8_t *b, uint32_t n, uint32_t *out_len)
{
	char *s = malloc(n + 1);
	memcpy(s, b, n);
	s[n] = 0;
	if (out_len)
		*out_len = n;
	return s;
}

/* the encoding name of the XML declaration (lowercase) into out, or "" */
static void declared_encoding(const uint8_t *b, uint32_t n, char *out, size_t size)
{
	out[0] = 0;
	uint32_t lim = n < 200 ? n : 200, i = 0;
	while (i < lim && is_ws((char)b[i]))
		i++;
	if (i + 5 > lim || memcmp(b + i, "<?xml", 5) != 0)
		return;
	for (i += 5; i + 8 <= lim && b[i] != '>'; i++) {
		if (strncasecmp((const char *)b + i, "encoding", 8) != 0)
			continue;
		uint32_t k = i + 8;
		while (k < lim && is_ws((char)b[k]))
			k++;
		if (k >= lim || b[k] != '=')
			continue;
		k++;
		while (k < lim && is_ws((char)b[k]))
			k++;
		if (k >= lim || (b[k] != '"' && b[k] != '\''))
			continue;
		uint32_t s = ++k;
		while (k < lim && b[k] != '"' && b[k] != '\'')
			k++;
		if (k >= lim || k == s)
			return;
		size_t len = k - s < size - 1 ? k - s : size - 1;
		for (size_t j = 0; j < len; j++)
			out[j] = (char)(b[s + j] >= 'A' && b[s + j] <= 'Z' ? b[s + j] + 32 : b[s + j]);
		out[len] = 0;
		return;
	}
}

/*
 * Document bytes as UTF-8 text (malloc'ed, NUL-terminated), honoring a BOM
 * and the encoding of the XML declaration; NULL when the bytes are not valid
 * in that encoding. UTF-8, ASCII and Latin-1 are decoded here; the others
 * (Shift_JIS, EUC-JP, EUC-KR/CP949, Windows-1252, BOM-less UTF-16) by
 * -[NSString initWithBytes:length:encoding:].
 */
char *xml_text_utf8(const uint8_t *b, uint32_t n, uint32_t *out_len)
{
	static const struct { const char *name; uint32_t enc; } encodings[] = {
		{ "utf-8", 4 }, { "utf8", 4 }, { "us-ascii", 1 }, { "ascii", 1 }, { "iso-8859-1", 5 }, { "latin1", 5 },
		{ "shift_jis", 8 }, { "shift-jis", 8 }, { "sjis", 8 }, { "euc-jp", 3 }, { "utf-16", 10 },
		{ "euc-kr", 0x80000940 }, { "cp949", 0x80000422 }, { "ks_c_5601-1987", 0x80000422 }, { "windows-1252", 12 },
	};
	if (out_len)
		*out_len = 0;
	if (n >= 2 && ((b[0] == 0xfe && b[1] == 0xff) || (b[0] == 0xff && b[1] == 0xfe)))
		return u16_bytes_to_utf8(b + 2, n - 2, b[0] == 0xfe, out_len);
	if (n >= 3 && b[0] == 0xef && b[1] == 0xbb && b[2] == 0xbf)
		return utf8_valid(b + 3, n - 3) ? dup_bytes(b + 3, n - 3, out_len) : NULL;
	char name[32];
	declared_encoding(b, n, name, sizeof(name));
	uint32_t enc = 4;
	for (unsigned i = 0; i < sizeof(encodings) / sizeof(encodings[0]); i++)
		if (strcmp(name, encodings[i].name) == 0)
			enc = encodings[i].enc;
	if (enc == 4)
		return utf8_valid(b, n) ? dup_bytes(b, n, out_len) : NULL;
	if (enc == 1) {
		for (uint32_t k = 0; k < n; k++)
			if (b[k] >= 0x80)
				return NULL;
		return dup_bytes(b, n, out_len);
	}
	if (enc == 5) {
		char *s = malloc((size_t)n * 2 + 1), *q = s;
		for (uint32_t k = 0; k < n; k++)
			q += utf8_put(q, b[k]);
		*q = 0;
		if (out_len)
			*out_len = (uint32_t)(q - s);
		return s;
	}
	id str = MSG(MSG(CLS("NSString"), S("alloc")), S("initWithBytes:length:encoding:"), (uint32_t)(uintptr_t)b, n, enc);
	const char *u = nsstr_utf8(str);
	char *s = u ? strdup(u) : NULL;
	objc_release(str);
	if (s && out_len)
		*out_len = (uint32_t)strlen(s);
	return s;
}

/* ==== NSXMLParser ===================================================================== */

typedef struct {
	uint8_t *data;       /* the document (NULL: none) */
	uint32_t len;
	id delegate;         /* not retained (assign) */
	id error;            /* retained */
	uint8_t ns, prefixes, external, aborted;
	int line, col;
} xparser;

static void xparser_free(void *p)
{
	xparser *st = p;
	free(st->data);
	free(st);
}

static xparser *xp(id self)
{
	xparser *st = objc_state(self);
	if (!st) {
		st = calloc(1, sizeof(*st));
		objc_set_state(self, st, xparser_free);
	}
	return st;
}

static id str_n(const char *s, uint32_t n)
{
	uint32_t len;
	uint16_t *u = utf8_to_u16(s, n, &len);
	id o = objc_autorelease(nsstr_new_u16(u, len, 0));
	free(u);
	return o;
}

id xml_m_init_data(id self, SEL _cmd, id data)
{
	(void)_cmd;
	xparser *st = xp(self);
	free(st->data);
	st->data = NULL;
	st->len = 0;
	if (data) {
		uint32_t n = MSG(data, S("length"));
		const void *bytes = (const void *)(uintptr_t)MSG(data, S("bytes"));
		st->data = malloc(n ? n : 1);
		if (n && bytes)
			memcpy(st->data, bytes, n);
		st->len = n;
	}
	return self;
}

id xml_m_init_url(id self, SEL _cmd, id url)
{
	(void)_cmd;
	const char *path = url && (MSG(url, S("isFileURL")) & 0xff) ? nsstr_utf8(MSG(url, S("path"))) : NULL;
	uint32_t n = 0;
	uint8_t *bytes = path ? vfs_read_all(path, &n) : NULL;
	if (!bytes) {
		objc_release(self);
		return 0;
	}
	xparser *st = xp(self);
	free(st->data);
	st->data = bytes;
	st->len = n;
	return self;
}

id xml_m_init_stream(id self, SEL _cmd, id stream)
{
	(void)_cmd;
	(void)stream;
	objc_warn_once("xmlstream", "NSXMLParser: initWithStream: is not supported");
	objc_release(self);
	return 0;
}

void xml_m_dealloc(id self, SEL _cmd)
{
	xparser *st = objc_state(self);
	if (st) {
		objc_release(st->error);
		st->error = 0;
	}
	SUPER("NSObject", self, _cmd);
}

id xml_m_delegate(id self, SEL _cmd) { (void)_cmd; return xp(self)->delegate; }
void xml_m_set_delegate(id self, SEL _cmd, id d) { (void)_cmd; xp(self)->delegate = d; }
signed char xml_m_ns(id self, SEL _cmd) { (void)_cmd; return (signed char)xp(self)->ns; }
void xml_m_set_ns(id self, SEL _cmd, signed char v) { (void)_cmd; xp(self)->ns = v != 0; }
signed char xml_m_prefixes(id self, SEL _cmd) { (void)_cmd; return (signed char)xp(self)->prefixes; }
void xml_m_set_prefixes(id self, SEL _cmd, signed char v) { (void)_cmd; xp(self)->prefixes = v != 0; }
signed char xml_m_external(id self, SEL _cmd) { (void)_cmd; return (signed char)xp(self)->external; }
void xml_m_set_external(id self, SEL _cmd, signed char v) { (void)_cmd; xp(self)->external = v != 0; }
void xml_m_abort(id self, SEL _cmd) { (void)_cmd; xp(self)->aborted = 1; }
id xml_m_error(id self, SEL _cmd) { (void)_cmd; return xp(self)->error; }
int xml_m_line(id self, SEL _cmd) { (void)_cmd; return xp(self)->line; }
int xml_m_column(id self, SEL _cmd) { (void)_cmd; return xp(self)->col; }
id xml_m_nil(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }

/* ---- parse ---- */

/* namespace declarations of one open element */
typedef struct {
	char **pairs;   /* prefix, uri, ... */
	int n;
} nsmap;

typedef struct {
	id self, del;
	xparser *st;
	nsmap *maps;    /* one per open element (namespace processing) */
	int depth, cap;
} xparse;

static int can(xparse *p, SEL sel) { return p->del && objc_responds(p->del, sel); }

/* qualified name -> local name and namespace URI (malloc'ed copies) */
static void resolve(xparse *p, const char *qname, int is_attr, char **local, char **uri)
{
	const char *c = strchr(qname, ':');
	size_t plen = c ? (size_t)(c - qname) : 0;
	*local = strdup(c ? c + 1 : qname);
	*uri = NULL;
	if (is_attr && !plen) {
		*uri = strdup("");
		return;
	}
	for (int d = p->depth - 1; d >= 0 && !*uri; d--)
		for (int k = 0; k < p->maps[d].n && !*uri; k++)
			if (strlen(p->maps[d].pairs[2 * k]) == plen && strncmp(p->maps[d].pairs[2 * k], qname, plen) == 0)
				*uri = strdup(p->maps[d].pairs[2 * k + 1]);
	if (!*uri)
		*uri = strdup(plen == 3 && strncmp(qname, "xml", 3) == 0 ? "http://www.w3.org/XML/1998/namespace" : "");
}

/* element name, namespace URI and qualified name as the delegate gets them */
static void element_names(xparse *p, const char *name, id out[3])
{
	if (!p->st->ns) {
		out[0] = nsstr(name);
		out[1] = out[2] = 0;
		return;
	}
	char *local, *uri;
	resolve(p, name, 0, &local, &uri);
	out[0] = nsstr(local);
	out[1] = nsstr(uri);
	out[2] = nsstr(name);
	free(local);
	free(uri);
}

static void map_set(nsmap *m, const char *prefix, const char *uri)
{
	for (int k = 0; k < m->n; k++) {
		if (strcmp(m->pairs[2 * k], prefix) == 0) {
			free(m->pairs[2 * k + 1]);
			m->pairs[2 * k + 1] = strdup(uri);
			return;
		}
	}
	m->pairs = realloc(m->pairs, (size_t)(m->n + 1) * 2 * sizeof(char *));
	m->pairs[2 * m->n] = strdup(prefix);
	m->pairs[2 * m->n + 1] = strdup(uri);
	m->n++;
}

static void map_free(nsmap *m)
{
	for (int k = 0; k < 2 * m->n; k++)
		free(m->pairs[k]);
	free(m->pairs);
	m->pairs = NULL;
	m->n = 0;
}

static int on_start(xparse *p, const char *name, const char *const *attrs, int nattrs)
{
	xparser *st = p->st;
	id *keys = malloc((size_t)(nattrs + 1) * sizeof(id)), *vals = malloc((size_t)(nattrs + 1) * sizeof(id));
	int nkept = 0;
	if (st->ns) {
		if (p->depth == p->cap) {
			p->cap = p->cap ? p->cap * 2 : 16;
			p->maps = realloc(p->maps, (size_t)p->cap * sizeof(nsmap));
		}
		nsmap *m = &p->maps[p->depth++];
		memset(m, 0, sizeof(*m));
		for (int k = 0; k < nattrs; k++) {
			const char *an = attrs[2 * k], *av = attrs[2 * k + 1];
			if (strcmp(an, "xmlns") == 0)
				map_set(m, "", av);
			else if (strncmp(an, "xmlns:", 6) == 0)
				map_set(m, an + 6, av);
		}
		if (st->prefixes && can(p, S("parser:didStartMappingPrefix:toURI:"))) {
			for (int k = 0; k < m->n; k++) {
				MSG(p->del, S("parser:didStartMappingPrefix:toURI:"), p->self, nsstr(m->pairs[2 * k]), nsstr(m->pairs[2 * k + 1]));
				if (st->aborted)
					goto stop;
			}
		}
		for (int k = 0; k < nattrs; k++) {
			const char *an = attrs[2 * k];
			if (strcmp(an, "xmlns") == 0 || strncmp(an, "xmlns:", 6) == 0)
				continue;
			char *local, *uri;
			resolve(p, an, 1, &local, &uri);
			keys[nkept] = nsstr(local);
			vals[nkept++] = nsstr(attrs[2 * k + 1]);
			free(local);
			free(uri);
		}
	} else {
		for (int k = 0; k < nattrs; k++) {
			keys[nkept] = nsstr(attrs[2 * k]);
			vals[nkept++] = nsstr(attrs[2 * k + 1]);
		}
	}
	if (can(p, S("parser:didStartElement:namespaceURI:qualifiedName:attributes:"))) {
		id names[3];
		element_names(p, name, names);
		id dict = MSG(CLS("NSDictionary"), S("dictionaryWithObjects:forKeys:count:"), (uint32_t)(uintptr_t)vals,
		              (uint32_t)(uintptr_t)keys, (uint32_t)nkept);
		MSG(p->del, S("parser:didStartElement:namespaceURI:qualifiedName:attributes:"), p->self, names[0], names[1], names[2], dict);
	}
stop:
	free(keys);
	free(vals);
	return !st->aborted;
}

static int on_end(xparse *p, const char *name)
{
	xparser *st = p->st;
	if (can(p, S("parser:didEndElement:namespaceURI:qualifiedName:"))) {
		id names[3];
		element_names(p, name, names);
		MSG(p->del, S("parser:didEndElement:namespaceURI:qualifiedName:"), p->self, names[0], names[1], names[2]);
	}
	if (st->ns && p->depth) {
		nsmap *m = &p->maps[--p->depth];
		if (st->prefixes && can(p, S("parser:didEndMappingPrefix:")))
			for (int k = 0; k < m->n; k++)
				MSG(p->del, S("parser:didEndMappingPrefix:"), p->self, nsstr(m->pairs[2 * k]));
		map_free(m);
	}
	return !st->aborted;
}

static int on_event(void *ctx, int kind, const char *name, const char *text, uint32_t len, const char *const *attrs, int nattrs)
{
	xparse *p = ctx;
	switch (kind) {
	case XML_START:
		return on_start(p, name, attrs, nattrs);
	case XML_END:
		return on_end(p, name);
	case XML_TEXT:
		if (!can(p, S("parser:foundCharacters:")))
			return 1;
		MSG(p->del, S("parser:foundCharacters:"), p->self, str_n(text, len));
		break;
	case XML_CDATA:
		if (can(p, S("parser:foundCDATA:")))
			MSG(p->del, S("parser:foundCDATA:"), p->self,
			    MSG(CLS("NSData"), S("dataWithBytes:length:"), (uint32_t)(uintptr_t)text, len));
		else if (can(p, S("parser:foundCharacters:")))
			MSG(p->del, S("parser:foundCharacters:"), p->self, str_n(text, len));
		break;
	case XML_COMMENT:
		if (can(p, S("parser:foundComment:")))
			MSG(p->del, S("parser:foundComment:"), p->self, str_n(text, len));
		break;
	case XML_PI:
		if (can(p, S("parser:foundProcessingInstructionWithTarget:data:")))
			MSG(p->del, S("parser:foundProcessingInstructionWithTarget:data:"), p->self, nsstr(name), str_n(text, len));
		break;
	}
	return !p->st->aborted;
}

/* the parse fails: the error is kept and sent to the delegate */
static signed char parse_fail(xparse *p, int code, const char *message)
{
	id key = nsstr_const("NSXMLParserErrorMessage"), msg = nsstr(message);
	id info = MSG(CLS("NSDictionary"), S("dictionaryWithObjects:forKeys:count:"), (uint32_t)(uintptr_t)&msg,
	              (uint32_t)(uintptr_t)&key, 1u);
	id err = MSG(CLS("NSError"), S("errorWithDomain:code:userInfo:"), nsstr_const("NSXMLParserErrorDomain"), (uint32_t)code, info);
	objc_release(p->st->error);
	p->st->error = objc_retain(err);
	if (can(p, S("parser:parseErrorOccurred:")))
		MSG(p->del, S("parser:parseErrorOccurred:"), p->self, err);
	return 0;
}

static signed char parse(xparse *p)
{
	xparser *st = p->st;
	if (!st->data || !st->len)
		return parse_fail(p, XML_ERR_DOCUMENT_EMPTY, "Document is empty");
	uint32_t n;
	char *text = xml_text_utf8(st->data, st->len, &n);
	if (!text)
		return parse_fail(p, XML_ERR_INVALID_CHAR, "Input is not proper UTF-8, indicate encoding !");
	if (can(p, S("parserDidStartDocument:")))
		MSG(p->del, S("parserDidStartDocument:"), p->self);
	if (st->aborted) {
		free(text);
		return parse_fail(p, XML_ERR_DELEGATE_ABORT, "Delegate aborted the parse");
	}
	char msg[256];
	int code = xml_tokenize(text, n, on_event, p, &st->line, &st->col, msg, sizeof(msg));
	free(text);
	if (st->aborted)
		return parse_fail(p, XML_ERR_DELEGATE_ABORT, "Delegate aborted the parse");
	if (code)
		return parse_fail(p, code, msg);
	if (can(p, S("parserDidEndDocument:")))
		MSG(p->del, S("parserDidEndDocument:"), p->self);
	return 1;
}

signed char xml_m_parse(id self, SEL _cmd)
{
	(void)_cmd;
	objc_retain(self);   /* a delegate may release the parser from a callback */
	xparse p = { .self = self, .st = xp(self) };
	p.st->aborted = 0;
	objc_release(p.st->error);
	p.st->error = 0;
	p.st->line = p.st->col = 0;
	p.del = p.st->delegate;
	signed char ok = parse(&p);
	for (int d = 0; d < p.depth; d++)
		map_free(&p.maps[d]);
	free(p.maps);
	objc_release(self);
	return ok;
}

/* ==== libxml2 ========================================================================== */

/* xmlFree (X line): the guest-callable stub of the _free import */
char xml_free_cell[4] __attribute__((aligned(4)));

void xml_init(void)
{
	uint32_t fn = (uint32_t)import_lookup("_free");
	if (!fn)
		tlog("xml: no _free import for xmlFree");
	memcpy(xml_free_cell, &fn, 4);
}

static void xml_fails(const char *name)
{
	char key[48];
	snprintf(key, sizeof(key), "libxml2-%s", name);
	objc_warn_once(key, "libxml2: %s is not available (SDK only); it fails", name);
}

void *hle_xmlReaderForMemory(void *buffer, int size, void *url, void *encoding, int options)
{
	(void)buffer;
	(void)size;
	(void)url;
	(void)encoding;
	(void)options;
	xml_fails("xmlReaderForMemory");
	return NULL;
}

int hle_xmlTextReaderRead(void *reader) { (void)reader; xml_fails("xmlTextReaderRead"); return -1; }
int hle_xmlTextReaderNodeType(void *reader) { (void)reader; xml_fails("xmlTextReaderNodeType"); return -1; }
void *hle_xmlTextReaderConstName(void *reader) { (void)reader; xml_fails("xmlTextReaderConstName"); return NULL; }
void *hle_xmlTextReaderValue(void *reader) { (void)reader; xml_fails("xmlTextReaderValue"); return NULL; }
int hle_xmlTextReaderIsEmptyElement(void *reader) { (void)reader; xml_fails("xmlTextReaderIsEmptyElement"); return -1; }

/* 1 when both strings are equal (two NULLs too), else 0 */
int hle_xmlStrEqual(void *a, void *b)
{
	if (a == b)
		return 1;
	if (!a || !b)
		return 0;
	return strcmp(a, b) == 0;
}
