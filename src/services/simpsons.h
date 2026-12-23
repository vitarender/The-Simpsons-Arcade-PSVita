/*
 * The game-specific modules of simpsons3_iphone_en 1.1.43 (services/simpsons*.c).
 */
#ifndef SIMPSONS_H
#define SIMPSONS_H

/* Button icons in the game's texts: private-use characters, as UTF-8.
 * services/simpsons_glyphs.c gives them glyphs in the game's fonts and draws
 * them as the Vita's buttons. ENTER and BACK are cross and circle, or circle
 * and cross when the system's enter button is circle. */
#define BTN_CROSS    "\xee\x80\x80"   /* U+E000 */
#define BTN_CIRCLE   "\xee\x80\x81"   /* U+E001 */
#define BTN_SQUARE   "\xee\x80\x82"   /* U+E002 */
#define BTN_TRIANGLE "\xee\x80\x83"   /* U+E003 */
#define BTN_L        "\xee\x80\x84"   /* U+E004 */
#define BTN_R        "\xee\x80\x85"   /* U+E005 */
#define BTN_START    "\xee\x80\x86"   /* U+E006 */
#define BTN_SELECT   "\xee\x80\x87"   /* U+E007 */
#define BTN_LSTICK   "\xee\x80\x88"   /* U+E008 */
#define BTN_DPAD     "\xee\x80\x89"   /* U+E009 */
#define BTN_ENTER    "\xee\x80\x8a"   /* U+E00A */
#define BTN_BACK     "\xee\x80\x8b"   /* U+E00B */
#define BTN_FIRST    0xe000
#define BTN_COUNT    12

#include <stdint.h>

/* services/simpsons.c: settings in DATA_DIR/conf.ini (key=value) and VitaRender menu */
int simpsons_conf(const char *key, int def);
void simpsons_register_vren_menu(void);

/* services/simpsons_input.c */
void simpsons_input_install(void);
/* 1 when the system's enter button is circle (Japanese consoles' default) */
int simpsons_enter_is_circle(void);
/* An ARM function of the image (link address) jumps to host function fn;
 * `first` is its first instruction, checked. 0 when done. */
int simpsons_redirect(uint32_t link, uint32_t first, void *fn, const char *name);

/* services/simpsons_text.c */
void simpsons_text_install(void);

/* services/simpsons_glyphs.c */
void simpsons_glyphs_install(void);

/* services/simpsons_art.c */
void simpsons_art_install(void);

#endif
