/* Text with the Vita system fonts (ScePvf): Latin/Japanese + Korean. */
#ifndef FONT_H
#define FONT_H

#include <stdint.h>

enum { ALIGN_LEFT = 0, ALIGN_CENTER = 1, ALIGN_RIGHT = 2 };

int font_init(void);
/* Draw UTF-8 text with its line box top at (x, y) in dp, `size` dp tall.
 * `max_w` > 0 shrinks the text to fit that width. Returns the drawn width. */
float font_draw(const char *utf8, float x, float y, float size, uint32_t color, int align, float max_w);
float font_width(const char *utf8, float size);

#endif
