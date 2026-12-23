/*
 * GCC 4.2 libstdc++.6.dylib out-of-line C++ standard library HLE.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cxxabi.h"
#include "log.h"

void *ios_new(size_t n);   /* crt.c: operator new */
void ios_free(void *p);    /* crt.c: operator delete */
void cxx_typeinfo_init(void);
void cxx_sjlj_init(void);

#define NPOS 0xffffffffu

typedef struct {
	uint32_t length, capacity;
	int32_t refcount;
} rep_t;

/* _S_empty_rep_storage of std::string and std::wstring (X lines: the code
 * below compares reps with these very blocks) */
uint32_t cxx_empty_rep_storage[4], cxx_wempty_rep_storage[4];

typedef struct {
	int cw;                 /* character width: 1 or 4 */
	uint32_t max_size;      /* _Rep::_S_max_size */
	uint32_t *empty;
} str_kind;

static const str_kind S8 = { 1, ((NPOS - sizeof(rep_t)) / 1 - 1) / 4, cxx_empty_rep_storage };
static const str_kind S32 = { 4, ((NPOS - sizeof(rep_t)) / 4 - 1) / 4, cxx_wempty_rep_storage };

static void throw_length(const char *what)
{
	char why[96];
	snprintf(why, sizeof(why), "std::length_error (%s)", what);
	cxx_terminate(why);
}

static void throw_range(const char *what)
{
	char why[96];
	snprintf(why, sizeof(why), "std::out_of_range (%s)", what);
	cxx_terminate(why);
}

static uint8_t **str_p(void *s) { return (uint8_t **)s; }
static rep_t *rep_of(const void *s) { return (rep_t *)(*(uint8_t *const *)s) - 1; }
static int is_empty_rep(const str_kind *k, const rep_t *r) { return (const void *)r == (const void *)k->empty; }
static uint8_t *refdata(rep_t *r) { return (uint8_t *)(r + 1); }

/* _Rep::_S_create(capacity, old_capacity): the page-rounding growth of GCC 4.2 */
static rep_t *rep_create(const str_kind *k, uint32_t cap, uint32_t old_cap)
{
	if (cap > k->max_size)
		throw_length("basic_string::_S_create");
	const uint32_t pagesize = 4096, malloc_header = 4 * sizeof(void *);
	if (cap > old_cap && cap < 2 * old_cap)
		cap = 2 * old_cap;
	uint32_t size = (cap + 1) * k->cw + sizeof(rep_t);
	if (size + malloc_header > pagesize && cap > old_cap) {
		uint32_t extra = pagesize - (size + malloc_header) % pagesize;
		cap += extra / k->cw;
		if (cap > k->max_size)
			cap = k->max_size;
		size = (cap + 1) * k->cw + sizeof(rep_t);
	}
	rep_t *r = ios_new(size);
	r->capacity = cap;
	r->refcount = 0;
	return r;
}

static void set_length_and_sharable(const str_kind *k, rep_t *r, uint32_t n)
{
	if (is_empty_rep(k, r))
		return;
	r->refcount = 0;
	r->length = n;
	memset(refdata(r) + n * k->cw, 0, k->cw);
}

static void rep_dispose(const str_kind *k, rep_t *r)
{
	if (!is_empty_rep(k, r) && __sync_fetch_and_add(&r->refcount, -1) <= 0)
		ios_free(r);
}

/* _M_clone: a private copy with room for `res` more characters */
static uint8_t *rep_clone(const str_kind *k, rep_t *r, uint32_t res)
{
	rep_t *n = rep_create(k, r->length + res, r->capacity);
	if (r->length)
		memcpy(refdata(n), refdata(r), r->length * k->cw);
	set_length_and_sharable(k, n, r->length);
	return refdata(n);
}

/* _M_grab: share the rep, or copy a leaked one */
static uint8_t *rep_grab(const str_kind *k, rep_t *r)
{
	if (r->refcount < 0)
		return rep_clone(k, r, 0);
	if (!is_empty_rep(k, r))
		__sync_fetch_and_add(&r->refcount, 1);
	return refdata(r);
}

/* _S_construct(beg, end) */
static uint8_t *construct(const str_kind *k, const uint8_t *src, uint32_t n)
{
	if (!n)
		return refdata((rep_t *)k->empty);
	if (!src)
		cxx_terminate("std::logic_error (basic_string::_S_construct NULL not valid)");
	rep_t *r = rep_create(k, n, 0);
	memcpy(refdata(r), src, n * k->cw);
	set_length_and_sharable(k, r, n);
	return refdata(r);
}

static uint32_t wide_length(const uint32_t *p)
{
	uint32_t n = 0;
	while (p[n])
		n++;
	return n;
}

static void str_reserve(const str_kind *k, void *s, uint32_t res)
{
	rep_t *r = rep_of(s);
	if (res != r->capacity || r->refcount > 0) {
		if (res < r->length)
			res = r->length;
		uint8_t *tmp = rep_clone(k, r, res - r->length);
		rep_dispose(k, r);
		*str_p(s) = tmp;
	}
}

/* _M_mutate(pos, len1, len2): make room for replacing len1 chars at pos by len2 */
static void str_mutate(const str_kind *k, void *s, uint32_t pos, uint32_t len1, uint32_t len2)
{
	rep_t *r = rep_of(s);
	uint32_t old_size = r->length, new_size = old_size + len2 - len1, how_much = old_size - pos - len1;
	uint8_t *data = *str_p(s);
	if (new_size > r->capacity || r->refcount > 0) {
		rep_t *n = rep_create(k, new_size, r->capacity);
		if (pos)
			memcpy(refdata(n), data, pos * k->cw);
		if (how_much)
			memcpy(refdata(n) + (pos + len2) * k->cw, data + (pos + len1) * k->cw, how_much * k->cw);
		rep_dispose(k, r);
		*str_p(s) = refdata(n);
	} else if (how_much && len1 != len2) {
		memmove(data + (pos + len2) * k->cw, data + (pos + len1) * k->cw, how_much * k->cw);
	}
	set_length_and_sharable(k, rep_of(s), new_size);
}

static int disjunct(const str_kind *k, void *s, const uint8_t *p)
{
	const uint8_t *d = *str_p(s);
	return p < d || d + rep_of(s)->length * k->cw < p;
}

static void *replace_safe(const str_kind *k, void *s, uint32_t pos, uint32_t n1, const uint8_t *src, uint32_t n2)
{
	str_mutate(k, s, pos, n1, n2);
	if (n2)
		memcpy(*str_p(s) + pos * k->cw, src, n2 * k->cw);
	return s;
}

static void check_length(const str_kind *k, void *s, uint32_t n1, uint32_t n2, const char *what)
{
	if (k->max_size - (rep_of(s)->length - n1) < n2)
		throw_length(what);
}

static void *str_assign_n(const str_kind *k, void *s, const uint8_t *src, uint32_t n)
{
	check_length(k, s, rep_of(s)->length, n, "basic_string::assign");
	if (disjunct(k, s, src) || rep_of(s)->refcount > 0)
		return replace_safe(k, s, 0, rep_of(s)->length, src, n);
	uint8_t *d = *str_p(s);
	uint32_t pos = (uint32_t)(src - d) / k->cw;
	if (pos >= n)
		memcpy(d, src, n * k->cw);
	else if (pos)
		memmove(d, src, n * k->cw);
	set_length_and_sharable(k, rep_of(s), n);
	return s;
}

static void *str_assign_str(const str_kind *k, void *s, const void *o)
{
	if (rep_of(s) != rep_of(o)) {
		uint8_t *tmp = rep_grab(k, rep_of(o));
		rep_dispose(k, rep_of(s));
		*str_p(s) = tmp;
	}
	return s;
}

static void *str_append_n(const str_kind *k, void *s, const uint8_t *src, uint32_t n)
{
	if (n) {
		check_length(k, s, 0, n, "basic_string::append");
		uint32_t len = n + rep_of(s)->length;
		if (len > rep_of(s)->capacity || rep_of(s)->refcount > 0) {
			if (disjunct(k, s, src)) {
				str_reserve(k, s, len);
			} else {
				uint32_t off = (uint32_t)(src - *str_p(s));
				str_reserve(k, s, len);
				src = *str_p(s) + off;
			}
		}
		memcpy(*str_p(s) + rep_of(s)->length * k->cw, src, n * k->cw);
		set_length_and_sharable(k, rep_of(s), len);
	}
	return s;
}

static uint32_t check_pos(const void *s, uint32_t pos, const char *what)
{
	if (pos > rep_of(s)->length)
		throw_range(what);
	return pos;
}

static uint32_t limit(const void *s, uint32_t pos, uint32_t off)
{
	uint32_t left = rep_of(s)->length - pos;
	return off < left ? off : left;
}

/* ---- std::string ------------------------------------------------------------------- */

void *ios_ss_ctor_cstr(void *s, const char *p, void *alloc)
{
	(void)alloc;
	if (!p)
		cxx_terminate("std::logic_error (basic_string::_S_construct NULL not valid)");
	*str_p(s) = construct(&S8, (const uint8_t *)p, strlen(p));
	return s;
}

void *ios_ss_ctor_cstr_n(void *s, const char *p, size_t n, void *alloc)
{
	(void)alloc;
	*str_p(s) = construct(&S8, (const uint8_t *)p, n);
	return s;
}

void *ios_ss_ctor_copy(void *s, const void *o)
{
	*str_p(s) = rep_grab(&S8, rep_of(o));
	return s;
}

void *ios_ss_ctor_sub(void *s, const void *o, size_t pos, size_t n)
{
	check_pos(o, pos, "basic_string::basic_string");
	*str_p(s) = construct(&S8, *(uint8_t *const *)o + pos, limit(o, pos, n));
	return s;
}

void *ios_ss_dtor(void *s)
{
	rep_dispose(&S8, rep_of(s));
	return s;
}

void ios_ss_rep_destroy(void *rep, void *alloc)
{
	(void)alloc;
	ios_free(rep);
}

void *ios_ss_rep_create(size_t cap, size_t old_cap, void *alloc)
{
	(void)alloc;
	return rep_create(&S8, cap, old_cap);
}

void *ios_ss_assign_str(void *s, const void *o) { return str_assign_str(&S8, s, o); }
void *ios_ss_assign_n(void *s, const char *p, size_t n) { return str_assign_n(&S8, s, (const uint8_t *)p, n); }

void *ios_ss_assign_sub(void *s, const void *o, size_t pos, size_t n)
{
	check_pos(o, pos, "basic_string::assign");
	return str_assign_n(&S8, s, *(uint8_t *const *)o + pos, limit(o, pos, n));
}

void *ios_ss_append_n(void *s, const char *p, size_t n) { return str_append_n(&S8, s, (const uint8_t *)p, n); }

void *ios_ss_append_str(void *s, const void *o)
{
	uint32_t size = rep_of(o)->length;
	if (size) {
		uint32_t len = size + rep_of(s)->length;
		if (len > rep_of(s)->capacity || rep_of(s)->refcount > 0)
			str_reserve(&S8, s, len);
		memcpy(*str_p(s) + rep_of(s)->length, *(uint8_t *const *)o, size);
		set_length_and_sharable(&S8, rep_of(s), len);
	}
	return s;
}

void ios_ss_reserve(void *s, size_t res) { str_reserve(&S8, s, res); }
void ios_ss_mutate(void *s, size_t pos, size_t len1, size_t len2) { str_mutate(&S8, s, pos, len1, len2); }

void ios_ss_push_back(void *s, int c)
{
	uint32_t len = rep_of(s)->length + 1;
	if (len > rep_of(s)->capacity || rep_of(s)->refcount > 0)
		str_reserve(&S8, s, len);
	(*str_p(s))[len - 1] = (uint8_t)c;
	set_length_and_sharable(&S8, rep_of(s), len);
}

void *ios_ss_insert(void *s, size_t pos, const char *p)
{
	uint32_t n = strlen(p);
	check_pos(s, pos, "basic_string::insert");
	check_length(&S8, s, 0, n, "basic_string::insert");
	if (disjunct(&S8, s, (const uint8_t *)p) || rep_of(s)->refcount > 0)
		return replace_safe(&S8, s, pos, 0, (const uint8_t *)p, n);
	uint32_t off = (uint32_t)((const uint8_t *)p - *str_p(s));
	str_mutate(&S8, s, pos, 0, n);
	const uint8_t *src = *str_p(s) + off;
	uint8_t *dst = *str_p(s) + pos;
	if (src + n <= dst) {
		memcpy(dst, src, n);
	} else if (src >= dst) {
		memcpy(dst, src + n, n);
	} else {
		uint32_t nleft = (uint32_t)(dst - src);
		memcpy(dst, src, nleft);
		memcpy(dst + nleft, dst + n, n - nleft);
	}
	return s;
}

/* _M_leak_hard: the caller is about to write through an iterator */
void ios_ss_leak_hard(void *s)
{
	if (is_empty_rep(&S8, rep_of(s)))
		return;
	if (rep_of(s)->refcount > 0)
		str_mutate(&S8, s, 0, 0, 0);
	rep_of(s)->refcount = -1;
}

static void leak(void *s)
{
	if (rep_of(s)->refcount >= 0)
		ios_ss_leak_hard(s);
}

void *ios_ss_begin(void *s) { leak(s); return *str_p(s); }
void *ios_ss_end(void *s) { leak(s); return *str_p(s) + rep_of(s)->length; }

void ios_ss_swap(void *s, void *o)
{
	if (rep_of(s)->refcount < 0)
		rep_of(s)->refcount = 0;
	if (rep_of(o)->refcount < 0)
		rep_of(o)->refcount = 0;
	uint8_t *tmp = *str_p(s);
	*str_p(s) = *str_p(o);
	*str_p(o) = tmp;
}

static int compare_n(const uint8_t *a, uint32_t na, const uint8_t *b, uint32_t nb)
{
	uint32_t n = na < nb ? na : nb;
	int r = n ? memcmp(a, b, n) : 0;
	return r ? r : (int)(na - nb);
}

int ios_ss_compare_cstr(const void *s, const char *p)
{
	return compare_n(*(uint8_t *const *)s, rep_of(s)->length, (const uint8_t *)p, strlen(p));
}

int ios_ss_compare_str(const void *s, const void *o)
{
	return compare_n(*(uint8_t *const *)s, rep_of(s)->length, *(uint8_t *const *)o, rep_of(o)->length);
}

unsigned int ios_ss_find_n(const void *s, const char *p, size_t pos, size_t n)
{
	uint32_t size = rep_of(s)->length;
	const uint8_t *d = *(uint8_t *const *)s;
	if (!n)
		return pos <= size ? pos : NPOS;
	if (n <= size)
		for (; pos <= size - n; pos++)
			if (d[pos] == (uint8_t)p[0] && memcmp(d + pos + 1, p + 1, n - 1) == 0)
				return pos;
	return NPOS;
}

unsigned int ios_ss_find(const void *s, const char *p, size_t pos) { return ios_ss_find_n(s, p, pos, strlen(p)); }

unsigned int ios_ss_find_first_of(const void *s, const char *p, size_t pos)
{
	uint32_t n = strlen(p), size = rep_of(s)->length;
	const uint8_t *d = *(uint8_t *const *)s;
	for (; n && pos < size; pos++)
		if (memchr(p, d[pos], n))
			return pos;
	return NPOS;
}

unsigned int ios_ss_find_last_not_of(const void *s, const char *p, size_t pos)
{
	uint32_t n = strlen(p), size = rep_of(s)->length;
	const uint8_t *d = *(uint8_t *const *)s;
	if (size) {
		if (--size > pos)
			size = pos;
		do {
			if (!memchr(p, d[size], n))
				return size;
		} while (size--);
	}
	return NPOS;
}

/* find(char, pos), rfind(char, pos), find_last_of(const char *, pos) */
unsigned int ios_ss_find_char(const void *s, int c, size_t pos)
{
	uint32_t size = rep_of(s)->length;
	const uint8_t *d = *(uint8_t *const *)s;
	for (; pos < size; pos++)
		if (d[pos] == (uint8_t)c)
			return pos;
	return NPOS;
}

unsigned int ios_ss_rfind_char(const void *s, int c, size_t pos)
{
	uint32_t size = rep_of(s)->length;
	const uint8_t *d = *(uint8_t *const *)s;
	if (size) {
		if (--size > pos)
			size = pos;
		for (++size; size-- > 0;)
			if (d[size] == (uint8_t)c)
				return size;
	}
	return NPOS;
}

unsigned int ios_ss_find_last_of(const void *s, const char *p, size_t pos)
{
	uint32_t n = strlen(p), size = rep_of(s)->length;
	const uint8_t *d = *(uint8_t *const *)s;
	if (size && n) {
		if (--size > pos)
			size = pos;
		do {
			if (memchr(p, d[size], n))
				return size;
		} while (size--);
	}
	return NPOS;
}

/* erase(pos, n) */
void *ios_ss_erase(void *s, size_t pos, size_t n)
{
	check_pos(s, pos, "basic_string::erase");
	str_mutate(&S8, s, pos, limit(s, pos, n), 0);
	return s;
}

/* _M_replace_aux(pos, n1, n2, c): n1 characters at pos become n2 copies of c */
void *ios_ss_replace_aux(void *s, size_t pos, size_t n1, size_t n2, int c)
{
	check_length(&S8, s, n1, n2, "basic_string::_M_replace_aux");
	str_mutate(&S8, s, pos, n1, n2);
	if (n2)
		memset(*str_p(s) + pos, c, n2);
	return s;
}

/* substr(pos, n): the result's address comes first */
void *ios_ss_substr(void *ret, const void *s, size_t pos, size_t n)
{
	return ios_ss_ctor_sub(ret, s, check_pos(s, pos, "basic_string::substr"), n);
}

/* ---- std::wstring (IAP glue only) --------------------------------------------------- */

void ios_ws_rep_destroy(void *rep, void *alloc)
{
	(void)alloc;
	ios_free(rep);
}

void *ios_ws_assign_str(void *s, const void *o) { return str_assign_str(&S32, s, o); }

void *ios_ws_ctor_cstr(void *s, const void *p, void *alloc)
{
	(void)alloc;
	if (!p)
		cxx_terminate("std::logic_error (basic_string::_S_construct NULL not valid)");
	*str_p(s) = construct(&S32, p, wide_length(p));
	return s;
}

/* ---- iostream: what -[Bio4AppView setupView] / -onTick touch --------------------------
 * The game builds an (anonymous)::null_streambuf (vtable 0x370148, a
 * basic_streambuf<char> subclass) and gives it to std::clog with rdbuf().
 * std::clog is a fake ostream: the game computes its basic_ios as
 * &clog + vptr[-3] (the virtual-base offset, 4 here) and calls
 * basic_ios::rdbuf(sb) on it, which keeps sb at basic_ios + 0x78 (GCC 4.2:
 * ios_base is 0x70 bytes, then _M_tie, _M_fill, _M_fill_init, _M_streambuf)
 * and clears the state (basic_ios + 0x14). */
uint32_t cxx_clog[64], cxx_clog_vtable[8];
uint32_t cxx_streambuf_vtable[16];
uint32_t cxx_streambuf_typeinfo[2];
static const char streambuf_name[] = "St15basic_streambufIcSt11char_traitsIcEE";

void *ios_rdbuf(void *ios, void *sb)
{
	uint32_t *w = ios;
	void *old = (void *)(uintptr_t)w[0x78 / 4];
	w[0x78 / 4] = (uint32_t)(uintptr_t)sb;
	w[0x14 / 4] = sb ? 0 : 1;   /* goodbit / badbit */
	return old;
}

/* std::locale: one pointer to its _Impl; nothing reads through it */
static uint32_t locale_impl[8];
void *ios_locale_ctor(void *l) { *(uint32_t *)l = (uint32_t)(uintptr_t)locale_impl; return l; }
void *ios_locale_dtor(void *l) { return l; }

void *ios_ios_init_ctor(void *p) { return p; }   /* ios_base::Init: nothing to set up */
void *ios_ios_init_dtor(void *p) { return p; }

/* basic_streambuf<char>'s default virtuals, which null_streambuf inherits */
int ios_sb_sync(void *sb) { (void)sb; return 0; }
void ios_sb_imbue(void *sb, void *loc) { (void)sb; (void)loc; }
int ios_sb_eof(void *sb) { (void)sb; return -1; }                       /* uflow, underflow */
int ios_sb_eof1(void *sb, int c) { (void)sb; (void)c; return -1; }      /* overflow, pbackfail */
void *ios_sb_setbuf(void *sb, void *p, int n) { (void)p; (void)n; return sb; }
int ios_sb_xsgetn(void *sb, void *p, int n) { (void)sb; (void)p; (void)n; return 0; }
int ios_sb_xsputn(void *sb, const void *p, int n) { (void)sb; (void)p; return n; }   /* a sink */
int ios_sb_showmanyc(void *sb) { (void)sb; return 0; }
/* seekoff / seekpos return an fpos through the hidden pointer: offset -1 */
void ios_sb_seek(void *ret)
{
	int64_t bad = -1;
	memcpy(ret, &bad, sizeof(bad));
}

/* ---- red-black tree (std::map / std::set) and list helpers ----------------------------
 * _Rb_tree_node_base { color (0 red, 1 black), parent, left, right }. The
 * header node: parent = root, left = leftmost, right = rightmost, red. */
typedef struct rb_node {
	int32_t color;
	struct rb_node *parent, *left, *right;
} rb_node;
enum { RED = 0, BLACK = 1 };

rb_node *ios_rb_increment(rb_node *x)
{
	if (x->right) {
		x = x->right;
		while (x->left)
			x = x->left;
	} else {
		rb_node *y = x->parent;
		while (x == y->right) {
			x = y;
			y = y->parent;
		}
		if (x->right != y)
			x = y;
	}
	return x;
}

rb_node *ios_rb_decrement(rb_node *x)
{
	if (x->color == RED && x->parent->parent == x) {   /* the header: back to the rightmost */
		x = x->right;
	} else if (x->left) {
		rb_node *y = x->left;
		while (y->right)
			y = y->right;
		x = y;
	} else {
		rb_node *y = x->parent;
		while (x == y->left) {
			x = y;
			y = y->parent;
		}
		x = y;
	}
	return x;
}

static void rotate_left(rb_node *x, rb_node **root)
{
	rb_node *y = x->right;
	x->right = y->left;
	if (y->left)
		y->left->parent = x;
	y->parent = x->parent;
	if (x == *root)
		*root = y;
	else if (x == x->parent->left)
		x->parent->left = y;
	else
		x->parent->right = y;
	y->left = x;
	x->parent = y;
}

static void rotate_right(rb_node *x, rb_node **root)
{
	rb_node *y = x->left;
	x->left = y->right;
	if (y->right)
		y->right->parent = x;
	y->parent = x->parent;
	if (x == *root)
		*root = y;
	else if (x == x->parent->right)
		x->parent->right = y;
	else
		x->parent->left = y;
	y->right = x;
	x->parent = y;
}

/* _Rb_tree_insert_and_rebalance(insert_left, x, p, header) */
void ios_rb_insert_rebalance(int insert_left, rb_node *x, rb_node *p, rb_node *header)
{
	rb_node **root = &header->parent;
	insert_left &= 0xff;   /* a bool */
	x->parent = p;
	x->left = x->right = NULL;
	x->color = RED;
	if (insert_left) {
		p->left = x;   /* also makes leftmost = x when p == header */
		if (p == header) {
			header->parent = x;
			header->right = x;
		} else if (p == header->left) {
			header->left = x;
		}
	} else {
		p->right = x;
		if (p == header->right)
			header->right = x;
	}
	while (x != *root && x->parent->color == RED) {
		rb_node *xpp = x->parent->parent;
		if (x->parent == xpp->left) {
			rb_node *y = xpp->right;
			if (y && y->color == RED) {
				x->parent->color = BLACK;
				y->color = BLACK;
				xpp->color = RED;
				x = xpp;
			} else {
				if (x == x->parent->right) {
					x = x->parent;
					rotate_left(x, root);
				}
				x->parent->color = BLACK;
				xpp->color = RED;
				rotate_right(xpp, root);
			}
		} else {
			rb_node *y = xpp->left;
			if (y && y->color == RED) {
				x->parent->color = BLACK;
				y->color = BLACK;
				xpp->color = RED;
				x = xpp;
			} else {
				if (x == x->parent->left) {
					x = x->parent;
					rotate_right(x, root);
				}
				x->parent->color = BLACK;
				xpp->color = RED;
				rotate_left(xpp, root);
			}
		}
	}
	(*root)->color = BLACK;
}

/* _List_node_base { next, prev } */
typedef struct list_node {
	struct list_node *next, *prev;
} list_node;

void ios_list_hook(list_node *self, list_node *pos)
{
	self->next = pos;
	self->prev = pos->prev;
	pos->prev->next = self;
	pos->prev = self;
}

void ios_list_unhook(list_node *self)
{
	list_node *next = self->next, *prev = self->prev;
	prev->next = next;
	next->prev = prev;
}

/* ---- error paths --------------------------------------------------------------------- */

void ios_throw_bad_alloc(void) { cxx_terminate("std::bad_alloc"); }

void ios_throw_logic_error(const char *s)
{
	char why[128];
	snprintf(why, sizeof(why), "std::logic_error (%s)", s);
	cxx_terminate(why);
}

void ios_throw_length_error(const char *s) { throw_length(s); }
void ios_throw_out_of_range(const char *s) { throw_range(s); }

/* ---- setup -------------------------------------------------------------------------- */

void libstdcxx_init(void)
{
	cxx_typeinfo_init();
	cxx_sjlj_init();
	cxx_streambuf_typeinfo[0] = (uint32_t)(uintptr_t)&cxx_vt_class_type_info[2];
	cxx_streambuf_typeinfo[1] = (uint32_t)(uintptr_t)streambuf_name;
	/* basic_streambuf<char>'s own vtable: only used while its constructor and
	 * destructor run inside null_streambuf's, so no virtual call goes through it */
	cxx_streambuf_vtable[1] = (uint32_t)(uintptr_t)cxx_streambuf_typeinfo;
	/* std::clog: vptr -> clog_vtable[3]; vptr[-3] = 4 (where basic_ios starts) */
	cxx_clog_vtable[0] = 4;
	cxx_clog[0] = (uint32_t)(uintptr_t)&cxx_clog_vtable[3];
}
