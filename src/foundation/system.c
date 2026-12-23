/*
 * CommonCrypto, time helpers (gmtime/timegm/strptime), and sysctl HLE.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "objc.h"

/* ---- digests (CommonCrypto) ---------------------------------------------------- */

/* CCHmacAlgorithm: kCCHmacAlgSHA1 0, MD5 1, SHA256 2, SHA384 3, SHA512 4, SHA224 5 */
enum { ALG_SHA1 = 0, ALG_MD5 = 1, ALG_SHA256 = 2, ALG_SHA224 = 5 };

typedef struct {
	int alg;
	uint32_t h[8];
	uint64_t len;        /* bytes hashed so far */
	uint8_t buf[64];
	uint32_t n;          /* bytes in buf */
} digest;

static const uint32_t MD5_K[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
	0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
	0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
	0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
	0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
	0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
	0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
static const uint8_t MD5_S[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };

static const uint32_t SHA256_K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static inline uint32_t rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
static inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static inline uint32_t get_le(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint32_t get_be(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static void put_be(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void put_le(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void md5_block(uint32_t *h, const uint8_t *p)
{
	uint32_t M[16], A = h[0], B = h[1], C = h[2], D = h[3];
	for (int i = 0; i < 16; i++)
		M[i] = get_le(p + 4 * i);
	for (int i = 0; i < 64; i++) {
		uint32_t F;
		int g;
		if (i < 16) {
			F = (B & C) | (~B & D);
			g = i;
		} else if (i < 32) {
			F = (D & B) | (~D & C);
			g = (5 * i + 1) & 15;
		} else if (i < 48) {
			F = B ^ C ^ D;
			g = (3 * i + 5) & 15;
		} else {
			F = C ^ (B | ~D);
			g = (7 * i) & 15;
		}
		F = F + A + MD5_K[i] + M[g];
		A = D;
		D = C;
		C = B;
		B = B + rol(F, MD5_S[(i >> 4) * 4 + (i & 3)]);
	}
	h[0] += A;
	h[1] += B;
	h[2] += C;
	h[3] += D;
}

static void sha1_block(uint32_t *h, const uint8_t *p)
{
	uint32_t W[80];
	for (int t = 0; t < 16; t++)
		W[t] = get_be(p + 4 * t);
	for (int t = 16; t < 80; t++)
		W[t] = rol(W[t - 3] ^ W[t - 8] ^ W[t - 14] ^ W[t - 16], 1);
	uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
	for (int t = 0; t < 80; t++) {
		uint32_t f, k;
		if (t < 20) {
			f = (b & c) | (~b & d);
			k = 0x5a827999;
		} else if (t < 40) {
			f = b ^ c ^ d;
			k = 0x6ed9eba1;
		} else if (t < 60) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8f1bbcdc;
		} else {
			f = b ^ c ^ d;
			k = 0xca62c1d6;
		}
		uint32_t tmp = rol(a, 5) + f + e + k + W[t];
		e = d;
		d = c;
		c = rol(b, 30);
		b = a;
		a = tmp;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
}

static void sha256_block(uint32_t *H, const uint8_t *p)
{
	uint32_t W[64];
	for (int t = 0; t < 16; t++)
		W[t] = get_be(p + 4 * t);
	for (int t = 16; t < 64; t++) {
		uint32_t s0 = ror(W[t - 15], 7) ^ ror(W[t - 15], 18) ^ (W[t - 15] >> 3);
		uint32_t s1 = ror(W[t - 2], 17) ^ ror(W[t - 2], 19) ^ (W[t - 2] >> 10);
		W[t] = W[t - 16] + s0 + W[t - 7] + s1;
	}
	uint32_t a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], f = H[5], g = H[6], h = H[7];
	for (int t = 0; t < 64; t++) {
		uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = h + S1 + ch + SHA256_K[t] + W[t];
		uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;
		h = g;
		g = f;
		f = e;
		e = d + t1;
		d = c;
		c = b;
		b = a;
		a = t1 + t2;
	}
	H[0] += a;
	H[1] += b;
	H[2] += c;
	H[3] += d;
	H[4] += e;
	H[5] += f;
	H[6] += g;
	H[7] += h;
}

/* digest size in bytes, 0 for an algorithm we do not have */
static int digest_init(digest *d, int alg)
{
	static const uint32_t IV_MD5[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
	static const uint32_t IV_SHA1[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };
	static const uint32_t IV_SHA256[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
	                                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	static const uint32_t IV_SHA224[8] = { 0xc1059ed8, 0x367cd507, 0x3070dd17, 0xf70e5939,
	                                       0xffc00b31, 0x68581511, 0x64f98fa7, 0xbefa4fa4 };
	memset(d, 0, sizeof(*d));
	d->alg = alg;
	switch (alg) {
	case ALG_MD5: memcpy(d->h, IV_MD5, sizeof(IV_MD5)); return 16;
	case ALG_SHA1: memcpy(d->h, IV_SHA1, sizeof(IV_SHA1)); return 20;
	case ALG_SHA256: memcpy(d->h, IV_SHA256, sizeof(IV_SHA256)); return 32;
	case ALG_SHA224: memcpy(d->h, IV_SHA224, sizeof(IV_SHA224)); return 28;
	default: return 0;
	}
}

static void digest_block(digest *d, const uint8_t *p)
{
	if (d->alg == ALG_MD5)
		md5_block(d->h, p);
	else if (d->alg == ALG_SHA1)
		sha1_block(d->h, p);
	else
		sha256_block(d->h, p);
}

static void digest_update(digest *d, const void *data, size_t n)
{
	const uint8_t *p = data;
	d->len += n;
	while (n) {
		if (!d->n && n >= 64) {
			digest_block(d, p);
			p += 64;
			n -= 64;
			continue;
		}
		uint32_t k = 64 - d->n;
		if (k > n)
			k = (uint32_t)n;
		memcpy(d->buf + d->n, p, k);
		d->n += k;
		p += k;
		n -= k;
		if (d->n == 64) {
			digest_block(d, d->buf);
			d->n = 0;
		}
	}
}

/* padding with the bit length (little-endian for MD5, big-endian for SHA) */
static void digest_final(digest *d, uint8_t *out)
{
	uint64_t bits = d->len * 8;
	d->buf[d->n++] = 0x80;
	if (d->n > 56) {
		memset(d->buf + d->n, 0, 64 - d->n);
		digest_block(d, d->buf);
		d->n = 0;
	}
	memset(d->buf + d->n, 0, 56 - d->n);
	if (d->alg == ALG_MD5) {
		put_le(d->buf + 56, (uint32_t)bits);
		put_le(d->buf + 60, (uint32_t)(bits >> 32));
	} else {
		put_be(d->buf + 56, (uint32_t)(bits >> 32));
		put_be(d->buf + 60, (uint32_t)bits);
	}
	digest_block(d, d->buf);
	int words = d->alg == ALG_MD5 ? 4 : d->alg == ALG_SHA1 ? 5 : d->alg == ALG_SHA224 ? 7 : 8;
	for (int i = 0; i < words; i++) {
		if (d->alg == ALG_MD5)
			put_le(out + 4 * i, d->h[i]);
		else
			put_be(out + 4 * i, d->h[i]);
	}
}

/* unsigned char *CC_MD5(const void *data, CC_LONG len, unsigned char *md): returns md */
void *hle_CC_MD5(void *data, unsigned int len, void *md)
{
	digest d;
	digest_init(&d, ALG_MD5);
	digest_update(&d, data, len);
	digest_final(&d, md);
	return md;
}

void *hle_CC_SHA1(void *data, unsigned int len, void *md)
{
	digest d;
	digest_init(&d, ALG_SHA1);
	digest_update(&d, data, len);
	digest_final(&d, md);
	return md;
}

/* CCHmac(algorithm, key, keyLength, data, dataLength, macOut): RFC 2104 with
 * 64-byte blocks (SHA-384 and SHA-512 are not supported) */
void hle_CCHmac(unsigned int alg, void *key, size_t keylen, void *data, size_t datalen, void *mac)
{
	digest d;
	int size = digest_init(&d, (int)alg);
	if (!size)
		objc_fatal("CCHmac: unsupported algorithm %u", alg);
	uint8_t k[64], pad[64], inner[32];
	memset(k, 0, sizeof(k));
	if (keylen > 64) {
		digest_update(&d, key, keylen);
		digest_final(&d, k);
		digest_init(&d, (int)alg);
	} else if (keylen) {
		memcpy(k, key, keylen);
	}
	for (int i = 0; i < 64; i++)
		pad[i] = k[i] ^ 0x36;
	digest_update(&d, pad, 64);
	digest_update(&d, data, datalen);
	digest_final(&d, inner);
	digest_init(&d, (int)alg);
	for (int i = 0; i < 64; i++)
		pad[i] = k[i] ^ 0x5c;
	digest_update(&d, pad, 64);
	digest_update(&d, inner, (size_t)size);
	digest_final(&d, mac);
}

/* ---- calendar (proleptic Gregorian, UTC) ------------------------------------------ */

static int64_t floor_div(int64_t a, int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
static int64_t floor_mod(int64_t a, int64_t b) { return a - floor_div(a, b) * b; }

static int64_t days_from_civil(int64_t y, int64_t m, int64_t d)
{
	y -= m <= 2;
	int64_t era = floor_div(y, 400);
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, int *m, int *d)
{
	z += 719468;
	int64_t era = floor_div(z, 146097);
	int64_t doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;
	*d = (int)(doy - (153 * mp + 2) / 5 + 1);
	*m = (int)(mp < 10 ? mp + 3 : mp - 9);
	*y = yoe + era * 400 + (*m <= 2);
}

/* the 9 int fields of struct tm (tm_isdst last) */
typedef struct { int sec, min, hour, mday, mon, year, wday, yday, isdst; } tm9;

/* broken-down UTC time of t (seconds since 1970) */
static void utc_fields(int64_t t, tm9 *tm)
{
	int64_t days = floor_div(t, 86400), secs = t - days * 86400, y;
	int mo, d;
	civil_from_days(days, &y, &mo, &d);
	tm->hour = (int)(secs / 3600);
	secs -= tm->hour * 3600;
	tm->min = (int)(secs / 60);
	tm->sec = (int)(secs - tm->min * 60);
	tm->mday = d;
	tm->mon = mo - 1;
	tm->year = (int)(y - 1900);
	tm->wday = (int)(((days % 7) + 11) % 7);
	tm->yday = (int)(days - days_from_civil(y, 1, 1));
}

/* seconds since 1970 of the fields (tzcode's time2 normalization: any field may overflow) */
static int64_t tm_seconds(const tm9 *tm)
{
	int64_t y = (int64_t)tm->year + 1900 + floor_div(tm->mon, 12), mo = floor_mod(tm->mon, 12);
	int64_t days = days_from_civil(y, mo + 1, 1) + tm->mday - 1;
	return days * 86400 + (int64_t)tm->hour * 3600 + (int64_t)tm->min * 60 + tm->sec;
}

/* ---- gmtime, timegm, strptime ------------------------------------------------------ */

#define TM_WORDS 11          /* struct tm: 9 ints, tm_gmtoff, tm_zone = 44 bytes */
static const char utc_zone[] = "UTC";
static uint32_t tm_static[TM_WORDS];

static void write_tm(void *p, const tm9 *f)
{
	uint32_t w[TM_WORDS];
	memcpy(w, f, 8 * 4);
	w[8] = 0;                                  /* tm_isdst */
	w[9] = 0;                                  /* tm_gmtoff */
	w[10] = (uint32_t)(uintptr_t)utc_zone;     /* tm_zone */
	memcpy(p, w, sizeof(w));
}

/* struct tm *gmtime(const time_t *): one static result, as libc's */
void *hle_gmtime(void *tp)
{
	int32_t t;
	memcpy(&t, tp, 4);
	tm9 f;
	utc_fields(t, &f);
	write_tm(tm_static, &f);
	return tm_static;
}

/* timegm normalizes every field and rewrites the struct; -1 past the 32-bit time_t */
int hle_timegm(void *p)
{
	tm9 f;
	memcpy(&f, p, sizeof(f));
	int64_t t = tm_seconds(&f);
	if (t < INT32_MIN || t > INT32_MAX)
		return -1;
	utc_fields(t, &f);
	write_tm(p, &f);
	return (int)t;
}

static const char *const WDAYS[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const MONTHS[12] = { "January", "February", "March", "April", "May", "June", "July",
	"August", "September", "October", "November", "December" };

typedef struct {
	const char *s;
	size_t i, n;
	tm9 *tm;
	int century, yy, pm, gmt;
} sp_ctx;

static int sp_space(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
static int sp_digit(const sp_ctx *c) { return c->i < c->n && c->s[c->i] >= '0' && c->s[c->i] <= '9'; }

static void sp_skip(sp_ctx *c)
{
	while (c->i < c->n && sp_space((unsigned char)c->s[c->i]))
		c->i++;
}

/* up to max_len digits in [lo, hi] */
static int sp_num(sp_ctx *c, int max_len, int lo, int hi, int *out)
{
	if (!sp_digit(c))
		return 0;
	int v = 0, k = 0;
	while (k < max_len && sp_digit(c)) {
		v = v * 10 + (c->s[c->i] - '0');
		c->i++;
		k++;
	}
	if (v < lo || v > hi)
		return 0;
	*out = v;
	return 1;
}

static int sp_lower(int ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }

/* a full name or its first three letters, case-insensitively; the index or -1 */
static int sp_name(sp_ctx *c, const char *const *list, int count)
{
	for (int k = 0; k < count; k++) {
		size_t full = strlen(list[k]);
		size_t lens[2] = { full, 3 };
		for (int j = 0; j < 2; j++) {
			size_t len = lens[j];
			if (c->i + len > c->n)
				continue;
			size_t q = 0;
			while (q < len && sp_lower((unsigned char)c->s[c->i + q]) == sp_lower((unsigned char)list[k][q]))
				q++;
			if (q == len) {
				c->i += len;
				return k;
			}
		}
	}
	return -1;
}

static int sp_run(sp_ctx *c, const char *f)
{
	tm9 *tm = c->tm;
	for (size_t j = 0; f[j]; j++) {
		int ch = (unsigned char)f[j];
		if (sp_space(ch)) {
			sp_skip(c);
			continue;
		}
		if (ch != '%') {
			if (c->i >= c->n || (unsigned char)c->s[c->i] != ch)
				return 0;
			c->i++;
			continue;
		}
		ch = (unsigned char)f[++j];
		if (ch == 'E' || ch == 'O')
			ch = (unsigned char)f[++j];
		int v;
		switch (ch) {
		case '%':
			if (c->i >= c->n || c->s[c->i] != '%')
				return 0;
			c->i++;
			break;
		case '+': if (!sp_run(c, "%a %b %e %H:%M:%S %Z %Y")) return 0; break;
		case 'c': if (!sp_run(c, "%a %b %e %H:%M:%S %Y")) return 0; break;
		case 'D': case 'x': if (!sp_run(c, "%m/%d/%y")) return 0; break;
		case 'F': if (!sp_run(c, "%Y-%m-%d")) return 0; break;
		case 'R': if (!sp_run(c, "%H:%M")) return 0; break;
		case 'r': if (!sp_run(c, "%I:%M:%S %p")) return 0; break;
		case 'T': case 'X': if (!sp_run(c, "%H:%M:%S")) return 0; break;
		case 'n': case 't': sp_skip(c); break;
		case 'a': case 'A':
			if ((v = sp_name(c, WDAYS, 7)) < 0)
				return 0;
			tm->wday = v;
			break;
		case 'b': case 'B': case 'h':
			if ((v = sp_name(c, MONTHS, 12)) < 0)
				return 0;
			tm->mon = v;
			break;
		case 'C':
			if (!sp_num(c, 2, 0, 99, &v))
				return 0;
			c->century = v;
			break;
		case 'd': case 'e':
			if (ch == 'e')
				sp_skip(c);
			if (!sp_num(c, 2, 1, 31, &v))
				return 0;
			tm->mday = v;
			break;
		case 'H': case 'k':
			if (ch == 'k')
				sp_skip(c);
			if (!sp_num(c, 2, 0, 23, &v))
				return 0;
			tm->hour = v;
			break;
		case 'I': case 'l':
			if (ch == 'l')
				sp_skip(c);
			if (!sp_num(c, 2, 1, 12, &v))
				return 0;
			tm->hour = v % 12;
			break;
		case 'j':
			if (!sp_num(c, 3, 1, 366, &v))
				return 0;
			tm->yday = v - 1;
			break;
		case 'M':
			if (!sp_num(c, 2, 0, 59, &v))
				return 0;
			tm->min = v;
			break;
		case 'S':
			if (!sp_num(c, 2, 0, 61, &v))
				return 0;
			tm->sec = v;
			break;
		case 'm':
			if (!sp_num(c, 2, 1, 12, &v))
				return 0;
			tm->mon = v - 1;
			break;
		case 'p': {
			if (c->i + 2 > c->n)
				return 0;
			int a = sp_lower((unsigned char)c->s[c->i]), b = sp_lower((unsigned char)c->s[c->i + 1]);
			if ((a != 'a' && a != 'p') || b != 'm')
				return 0;
			c->pm = a == 'p';
			c->i += 2;
			break;
		}
		case 's': {
			size_t k = c->i;
			int neg = 0, any = 0;
			int64_t n = 0;
			if (k < c->n && c->s[k] == '-') {
				neg = 1;
				k++;
			}
			while (k < c->n && c->s[k] >= '0' && c->s[k] <= '9') {
				n = n * 10 + (c->s[k] - '0');
				k++;
				any = 1;
			}
			if (!any)
				return 0;
			c->i = k;
			utc_fields(neg ? -n : n, tm);
			tm->isdst = 0;
			c->gmt = 1;
			break;
		}
		case 'U': case 'W':
			if (!sp_num(c, 2, 0, 53, &v))
				return 0;
			break;
		case 'u':
			if (!sp_num(c, 1, 1, 7, &v))
				return 0;
			tm->wday = v % 7;
			break;
		case 'w':
			if (!sp_num(c, 1, 0, 6, &v))
				return 0;
			tm->wday = v;
			break;
		case 'Y':
			if (!sp_num(c, 4, 0, 9999, &v))
				return 0;
			tm->year = v - 1900;
			c->century = -1;
			c->yy = -1;
			break;
		case 'y':
			if (!sp_num(c, 2, 0, 99, &v))
				return 0;
			c->yy = v;
			break;
		case 'Z': {
			/* upper-case letters: "GMT", or the local zone's name (UTC here); none is fine */
			size_t k = c->i;
			while (k < c->n && c->s[k] >= 'A' && c->s[k] <= 'Z')
				k++;
			size_t len = k - c->i;
			if (len == 3 && !memcmp(c->s + c->i, "GMT", 3))
				c->gmt = 1;
			else if (len == 3 && !memcmp(c->s + c->i, "UTC", 3))
				tm->isdst = 0;
			else if (len)
				return 0;
			c->i = k;
			break;
		}
		case 'z': {
			int sg = c->i < c->n ? (c->s[c->i] == '+' ? 1 : c->s[c->i] == '-' ? -1 : 0) : 0;
			if (!sg)
				return 0;
			c->i++;
			if (c->i + 4 > c->n)
				return 0;
			int hm = 0;
			for (int q = 0; q < 4; q++) {
				char d = c->s[c->i + q];
				if (d < '0' || d > '9')
					return 0;
				hm = hm * 10 + (d - '0');
			}
			c->i += 4;
			tm->hour -= sg * (hm / 100);
			tm->min -= sg * (hm % 100);
			c->gmt = 1;
			break;
		}
		default:
			return 0;
		}
	}
	return 1;
}

/* strptime in the C locale, as the FreeBSD code in iOS 7's Libc: fields not in
 * the format are left alone (no tm_yday / tm_wday computation), and %z, %s or
 * a "GMT" %Z make the result go through timegm + localtime_r (local time is
 * UTC here), which normalizes every field. Returns the end of the parsed text. */
void *hle_strptime(void *s, void *fmt, void *tmp)
{
	if (!s)
		return NULL;
	tm9 tm;
	memcpy(&tm, tmp, sizeof(tm));
	sp_ctx c = { .s = s, .i = 0, .n = strlen(s), .tm = &tm, .century = -1, .yy = -1, .pm = -1, .gmt = 0 };
	if (!sp_run(&c, fmt ? (const char *)fmt : ""))
		return NULL;
	if (c.yy >= 0)
		tm.year = (c.century >= 0 ? c.century * 100 + c.yy : c.yy < 69 ? 2000 + c.yy : 1900 + c.yy) - 1900;
	else if (c.century >= 0)
		tm.year = c.century * 100 - 1900;
	if (c.pm > 0 && tm.hour < 12)
		tm.hour += 12;
	if (c.gmt) {
		utc_fields(tm_seconds(&tm), &tm);
		tm.isdst = 0;
	}
	memcpy(tmp, &tm, sizeof(tm));
	return (char *)s + c.i;
}

/* ---- sysctl: device profile iPhone 4 (iPhone3,1), iOS 4.3.3 ------------------------------ */

enum { SV_STR, SV_INT, SV_QUAD };

static const struct { const char *name; int kind; const char *s; int64_t v; } SYSCTL[] = {
	{ "hw.machine", SV_STR, "iPhone3,1", 0 },
	{ "hw.model", SV_STR, "N90AP", 0 },
	{ "hw.ncpu", SV_INT, NULL, 1 },
	{ "hw.activecpu", SV_INT, NULL, 1 },
	{ "hw.physicalcpu", SV_INT, NULL, 1 },
	{ "hw.physicalcpu_max", SV_INT, NULL, 1 },
	{ "hw.logicalcpu", SV_INT, NULL, 1 },
	{ "hw.logicalcpu_max", SV_INT, NULL, 1 },
	{ "hw.byteorder", SV_INT, NULL, 1234 },
	{ "hw.pagesize", SV_INT, NULL, 4096 },
	{ "hw.physmem", SV_INT, NULL, 536870912 },
	{ "hw.usermem", SV_INT, NULL, 427327488 },
	{ "hw.memsize", SV_QUAD, NULL, 536870912 },
	{ "hw.cputype", SV_INT, NULL, 12 },
	{ "hw.cpusubtype", SV_INT, NULL, 11 },
	{ "hw.cpufamily", SV_INT, NULL, 0x1e2d6381 },
	{ "kern.ostype", SV_STR, "Darwin", 0 },
	{ "kern.osrelease", SV_STR, "14.0.0", 0 },
	{ "kern.osversion", SV_STR, "11D257", 0 },
	{ "kern.hostname", SV_STR, "iPhone", 0 },
	{ "kern.version", SV_STR, "Darwin Kernel Version 14.0.0: Sun Mar 29 19:43:53 PDT 2014; "
	                          "root:xnu-2423.10.71~1/RELEASE_ARM_S5L8950X", 0 },
};

/* CTL_KERN 1, CTL_HW 6 */
static const struct { int a, b; const char *name; } MIB[] = {
	{ 1, 1, "kern.ostype" }, { 1, 2, "kern.osrelease" }, { 1, 4, "kern.version" }, { 1, 10, "kern.hostname" },
	{ 1, 65, "kern.osversion" }, { 6, 1, "hw.machine" }, { 6, 2, "hw.model" }, { 6, 3, "hw.ncpu" },
	{ 6, 4, "hw.byteorder" }, { 6, 5, "hw.physmem" }, { 6, 6, "hw.usermem" }, { 6, 7, "hw.pagesize" },
	{ 6, 24, "hw.memsize" }, { 6, 25, "hw.activecpu" },
};

/* the oldp / *oldlenp protocol: a NULL oldp asks for the size; a short buffer
 * gets what fits and ENOMEM (-1, *oldlenp unchanged); newp (setting) is refused */
static int sysctl_out(const char *name, void *oldp, void *oldlenp, void *newp)
{
	int k = -1;
	for (int i = 0; name && i < (int)(sizeof(SYSCTL) / sizeof(SYSCTL[0])); i++)
		if (!strcmp(SYSCTL[i].name, name))
			k = i;
	if (k < 0)
		return -1;   /* ENOENT */
	if (newp)
		return -1;   /* EPERM */
	uint8_t bytes[8];
	const void *src = bytes;
	uint32_t len;
	if (SYSCTL[k].kind == SV_STR) {
		src = SYSCTL[k].s;
		len = (uint32_t)strlen(SYSCTL[k].s) + 1;
	} else if (SYSCTL[k].kind == SV_INT) {
		put_le(bytes, (uint32_t)SYSCTL[k].v);
		len = 4;
	} else {
		put_le(bytes, (uint32_t)SYSCTL[k].v);
		put_le(bytes + 4, (uint32_t)((uint64_t)SYSCTL[k].v >> 32));
		len = 8;
	}
	if (!oldlenp)
		return oldp ? -1 : 0;
	if (!oldp) {
		memcpy(oldlenp, &len, 4);
		return 0;
	}
	uint32_t cap;
	memcpy(&cap, oldlenp, 4);
	memcpy(oldp, src, cap < len ? cap : len);
	if (cap < len)
		return -1;   /* ENOMEM */
	memcpy(oldlenp, &len, 4);
	return 0;
}

/* sysctlbyname(name, oldp, oldlenp, newp, newlen) */
int hle_sysctlbyname(void *name, void *oldp, void *oldlenp, void *newp, size_t newlen)
{
	(void)newlen;
	return sysctl_out(name, oldp, oldlenp, newp);
}

/* sysctl(name, namelen, oldp, oldlenp, newp, newlen): two-level MIBs only */
int hle_sysctl(void *name, unsigned int namelen, void *oldp, void *oldlenp, void *newp, size_t newlen)
{
	(void)newlen;
	if (!name || namelen != 2)
		return -1;
	int32_t mib[2];
	memcpy(mib, name, 8);
	for (int i = 0; i < (int)(sizeof(MIB) / sizeof(MIB[0])); i++)
		if (MIB[i].a == mib[0] && MIB[i].b == mib[1])
			return sysctl_out(MIB[i].name, oldp, oldlenp, newp);
	return -1;
}

/* ---- CFReadStream: no CFNetwork, every call fails (SDK only) -------------------------- */

static void stream_fails(const char *fn) { objc_warn_once(fn, "%s fails (no network streams)", fn); }

unsigned char hle_CFReadStreamOpen(id stream)
{
	(void)stream;
	stream_fails("CFReadStreamOpen");
	return 0;
}

int hle_CFReadStreamRead(id stream, void *buffer, int length)
{
	(void)stream;
	(void)buffer;
	(void)length;
	stream_fails("CFReadStreamRead");
	return -1;
}

unsigned char hle_CFReadStreamHasBytesAvailable(id stream)
{
	(void)stream;
	stream_fails("CFReadStreamHasBytesAvailable");
	return 0;
}

void hle_CFReadStreamClose(id stream)
{
	(void)stream;
	stream_fails("CFReadStreamClose");
}

id hle_CFReadStreamCopyError(id stream)
{
	(void)stream;
	stream_fails("CFReadStreamCopyError");
	return 0;
}

id hle_CFReadStreamCopyProperty(id stream, id property)
{
	(void)stream;
	(void)property;
	stream_fails("CFReadStreamCopyProperty");
	return 0;
}

unsigned char hle_CFReadStreamSetProperty(id stream, id property, id value)
{
	(void)stream;
	(void)property;
	(void)value;
	stream_fails("CFReadStreamSetProperty");
	return 0;
}

/* CFReadStreamSetClient(stream, CFOptionFlags events, callback, CFStreamClientContext *) */
unsigned char hle_CFReadStreamSetClient(id stream, unsigned int events, void *callback, void *context)
{
	(void)stream;
	(void)events;
	(void)callback;
	(void)context;
	stream_fails("CFReadStreamSetClient");
	return 0;
}

void hle_CFReadStreamScheduleWithRunLoop(id stream, id run_loop, id mode)
{
	(void)stream;
	(void)run_loop;
	(void)mode;
	stream_fails("CFReadStreamScheduleWithRunLoop");
}

/* ---- constants (X lines in system.def; kCFAllocatorDefault is a NULL D block) ---- */

uint32_t hle_kCFStreamPropertySOCKSProxy, hle_kCFStreamPropertySOCKSProxyHost, hle_kCFStreamPropertySOCKSProxyPort;
uint32_t hle_kCFStreamSocketSecurityLevelNegotiatedSSL;

void system_imports_init(void)
{
	hle_kCFStreamPropertySOCKSProxy = nsstr_const("kCFStreamPropertySOCKSProxy");
	hle_kCFStreamPropertySOCKSProxyHost = nsstr_const("SOCKSProxy");
	hle_kCFStreamPropertySOCKSProxyPort = nsstr_const("SOCKSPort");
	hle_kCFStreamSocketSecurityLevelNegotiatedSSL = nsstr_const("kCFStreamSocketSecurityLevelNegotiatedSSL");
}
