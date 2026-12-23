/*
 * Button icons in the game's texts (services/simpsons.c installs it). The
 * texts of services/simpsons_text.c hold private-use characters U+E000..
 * U+E00B for the Vita's buttons (simpsons.h). The game maps characters to
 * glyphs itself, through the cmap it reads from comic.ttf into a hash_map
 * (midp::FontIPhoneCGTTF), and draws with CoreGraphics; a string with a
 * character the map does not have falls back to the system font. So the three
 * FontIPhoneCGTTF functions that look characters up answer the private-use
 * characters with the glyph ids 0xff00 + n, which cg/cgfont.c draws as the
 * buttons (and gives their advances), and look every other character up in
 * the game's own map:
 *
 *   charToGlyph(int)                                     0xa2948
 *   stringToGlyphs(CFStringInlineBuffer*, ushort*, int)  0xa2834
 *   canRenderString(midp::String*)                       0xa27c0
 *
 * The originals look up with hashtable::find_or_insert, which also adds the
 * characters the font lacks (as glyph 0); these only read the map, with the
 * same answers.
 */
#include <stdint.h>

#include "sys/hle_lock.h"
#include "log.h"
#include "objc.h"
#include "simpsons.h"

#define A_CHAR_TO_GLYPH    0xa2948   /* midp::FontIPhoneCGTTF::charToGlyph(int) */
#define A_STRING_TO_GLYPHS 0xa2834   /* midp::FontIPhoneCGTTF::stringToGlyphs(CFStringInlineBuffer*, unsigned short*, int) */
#define A_CAN_RENDER       0xa27c0   /* midp::FontIPhoneCGTTF::canRenderString(midp::String*) */
#define BTN_GLYPH          0xff00    /* cg/cgfont.c */

/* FontIPhoneCGTTF +8: hash_map<int, int>, the font's cmap. Its hashtable:
 * +4 the buckets (vector<node*>: begin, end, capacity), +0x10 the count;
 * a node: +0 next, +4 the character, +8 its glyph. Buckets by c % count. */
#define TTF_MAP     0x08
#define HT_BUCKETS  0x04
#define STRING_CF   0x08      /* midp::String: its CFString (or 0) */

#define RD(a) (*(const uint32_t *)(uintptr_t)(a))

static uint32_t lookup(uint32_t ttf, int c)
{
	if (c >= BTN_FIRST && c < BTN_FIRST + BTN_COUNT)
		return BTN_GLYPH + (uint32_t)(c - BTN_FIRST);
	const uint32_t ht = ttf + TTF_MAP, begin = RD(ht + HT_BUCKETS), n = (RD(ht + HT_BUCKETS + 4) - begin) / 4;
	if (!n)
		return 0;
	for (uint32_t node = RD(begin + 4 * ((uint32_t)c % n)); node; node = RD(node))
		if ((int)RD(node + 4) == c)
			return RD(node + 8);
	return 0;
}

uint32_t sp_char_to_glyph(uint32_t ttf, int c)
{
	return lookup(ttf, c);
}

/* CFStringInlineBuffer: +0x80 the string, +0x84 its UTF-16 when the string
 * gave it directly (CFStringGetCharactersPtr) or 0, +0x88 the range's start,
 * +0x8c its length */
void sp_string_to_glyphs(uint32_t ttf, uint32_t buf, uint16_t *out, int n)
{
	const uint32_t direct = RD(buf + 0x84);
	const int start = (int)RD(buf + 0x88), len = (int)RD(buf + 0x8c);
	const uint16_t *chars = (const uint16_t *)(uintptr_t)direct;
	uint32_t slen = 0;
	if (!direct) {
		hle_enter();
		chars = nsstr_chars(RD(buf + 0x80), &slen);
		hle_leave();
		if ((uint32_t)(start + len) > slen)
			chars = NULL;
	}
	for (int i = 0; i < n; i++)
		out[i] = (uint16_t)lookup(ttf, chars && i < len ? chars[start + i] : 0);
}

int sp_can_render_string(uint32_t ttf, uint32_t string)
{
	uint32_t n = 0;
	const uint16_t *chars = NULL;
	if (string && RD(string + STRING_CF)) {
		hle_enter();
		chars = nsstr_chars(RD(string + STRING_CF), &n);
		hle_leave();
	}
	for (uint32_t i = 0; chars && i < n; i++)
		if (!lookup(ttf, chars[i]))
			return 0;
	return 1;
}

void simpsons_glyphs_install(void)
{
	int ok = simpsons_redirect(A_CHAR_TO_GLYPH, 0xe92d4080u, sp_char_to_glyph, "FontIPhoneCGTTF::charToGlyph") == 0;
	ok &= simpsons_redirect(A_STRING_TO_GLYPHS, 0xe92d40f0u, sp_string_to_glyphs, "FontIPhoneCGTTF::stringToGlyphs") == 0;
	ok &= simpsons_redirect(A_CAN_RENDER, 0xe92d40f0u, sp_can_render_string, "FontIPhoneCGTTF::canRenderString") == 0;
	tlog("glyphs: button icons in texts %s", ok ? "on" : "off");
}
