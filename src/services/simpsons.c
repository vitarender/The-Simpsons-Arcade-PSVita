/*
 * Game-specific patches, cheats, and VitaRender menu integration for
 * simpsons3_iphone_en 1.1.43 (The Simpsons Arcade).
 *
 * Settings in DATA_DIR/conf.ini (key=value):
 *   widescreen=0|1   16:9 levels (564x320) with 480x320 menus
 *   hires=0|1        display-resolution offscreen framebuffer
 *   showtouch=0|1    keep original touch controls visible in levels
 */
#include <psp2/kernel/processmgr.h>

#include <kubridge.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vitarender.h>

#include "gl/gles.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc.h"
#include "services.h"
#include "simpsons.h"

extern int uikit_screen_h_pt;   /* uikit/device.c */

/* One word of the image (link address) becomes `to`, if it matches `from`
 * (the 1.1.43 build); code words go through the RX block's unrestricted copy. */
static int patch_word(uint32_t link, uint32_t from, uint32_t to)
{
	uint32_t *p = (uint32_t *)(uintptr_t)(link + SLIDE);
	if (*p != from) {
		tlog("simpsons: word at 0x%x is 0x%08x, not 0x%08x: not changed", (unsigned)link, (unsigned)*p, (unsigned)from);
		return -1;
	}
	kuKernelCpuUnrestrictedMemcpy(p, &to, 4);
	kuKernelFlushCaches(p, 4);
	return 0;
}

static uint32_t fbits(float f) { union { float f; uint32_t u; } c = { .f = f }; return c.u; }

/* ARM data-processing immediate (imm12) of v, or -1 */
static int arm_imm(uint32_t v)
{
	for (int r = 0; r < 16; r++) {
		uint32_t x = (v << (2 * r)) | (r ? v >> (32 - 2 * r) : 0);
		if (x < 256)
			return (r << 8) | (int)x;
	}
	return -1;
}

/* ---- game link addresses & struct offsets (1.1.43) ------------------------- */

#define A_APP_ENGINE         0xdff74   /* AppEngine_instance */
#define A_S_DISPLAY          0xdf274   /* midp::DisplayIPhone::s_display */
#define A_GET_SCENE_GAME     0x4a570   /* SceneGame::getSceneGame() */
#define A_ON_INCREASE_HEALTH 0x47a38   /* SceneGame::onObjectIncreaseHealth(GameObject*, int, int) */
#define A_ON_REDUCE_HEALTH   0x4820c   /* SceneGame::onObjectReduceHealth(GameObject*, int, int) */
#define A_DECREMENT_LIVES    0x4a584   /* SceneGame::decrementPlayerLives() */
#define A_SCENE_VIEWPORT     0x48a50   /* SceneGame::setViewport(x, y, w, h) */
#define A_TILEMAP_VIEWPORT   0x3b518   /* TileMap::setViewport(x, y, w, h) */
#define A_REDUCE_HEALTH      0x74f5c   /* GameObject::reduceHealth(int) */
#define A_GET_MAX_LEVEL      0xa8a60   /* GameDataRMS::getMaxLevelComplete() */
#define VT_SCENE_GAME        0xd60bc   /* vtable for SceneGame */
#define ENGINE_SCENES        0x50ac    /* AppEngine: std::list<Scene*> sentinel */
#define SCENE_FLOW           0x5c      /* Scene: FlowManager* */
#define FLOW_DEPTH           0x4c      /* FlowManager: int16 states stack depth */
#define FLOW_STACK           0x5c      /* FlowManager: states holder (int16 at +8) */
#define GAME_TILEMAP         0xd0      /* SceneGame: TileMap* */
#define GAME_PLAYER          0xdc      /* SceneGame: PlayerObject* */
#define GAME_VIEW            0x1f0     /* SceneGame: viewport (16.16) */
#define GAME_LIVES           0x290     /* SceneGame: player lives counter */
#define OBJ_HEALTH           0x18      /* GameObject: int16 health */
#define RMS_MAX_LEVEL        0x18      /* GameDataRMS: int32 max level complete */
#define PLAYER_MAX_HP        200       /* PlayerObject::getMaxHealth() == 0xc8 */
#define DISPLAY_CURRENT      0x08      /* midp::Display: current Displayable */
#define DISPLAY_GRAPHICS     0x0c      /* midp::Display: GraphicsIPhoneGLES11* */
#define GLES_BIND_2D         0x31      /* GraphicsIPhoneGLES11: re-bind 2D flag */
#define DISP_W               0x08      /* midp::Displayable: width, height, orient */
#define DISP_H               0x0c
#define DISP_ORIENT          0x10
#define IPHONE_W             480

static int wide_w;
static int cur_w;

/* Live cheat states (toggled in VitaRender L+R+SELECT -> Cheats) */
static bool g_cheat_inf_health;
static int  g_cheat_damage_mult;       /* 0 = 1x, 1 = 2x, 2 = 4x */
static bool g_cheat_inf_lives;
static bool g_cheat_unlock_levels;

static uint32_t rd(uint32_t a) { return *(volatile uint32_t *)(uintptr_t)a; }

static void poke_word(uint32_t link, uint32_t v)
{
	uint32_t *p = (uint32_t *)(uintptr_t)(link + SLIDE);
	if (*p == v)
		return;
	kuKernelCpuUnrestrictedMemcpy(p, &v, 4);
	kuKernelFlushCaches(p, 4);
}

static int canvas_width(uint32_t d, int w)
{
	if (!d)
		return 0;
	const uint32_t o = rd(d + DISP_ORIENT);
	volatile uint32_t *f = (volatile uint32_t *)(uintptr_t)(d + (o == 2 || o == 3 ? DISP_H : DISP_W));
	if (*f == (uint32_t)w)
		return 0;
	*f = (uint32_t)w;
	return 1;
}

static void keep_width(int w)
{
	const uint32_t engine = rd(A_APP_ENGINE + SLIDE), disp = rd(A_S_DISPLAY + SLIDE);
	int changed = canvas_width(engine, w);
	if (disp) {
		if (rd(disp + DISPLAY_CURRENT) != engine)
			changed |= canvas_width(rd(disp + DISPLAY_CURRENT), w);
		const uint32_t g = rd(disp + DISPLAY_GRAPHICS);
		if (g && changed)
			*(volatile uint8_t *)(uintptr_t)(g + GLES_BIND_2D) = 1;
	}
}

static void set_width(int w)
{
	poke_word(0x9a930, 0xe3a03000u | (uint32_t)arm_imm((uint32_t)w));
	poke_word(0x9a948, 0xe2433000u | (uint32_t)arm_imm((uint32_t)(w - 320)));
	poke_word(0x9ac20, fbits((float)w));
	poke_word(0x9ac28, fbits(w / 2.0f));
	poke_word(0x9ac30, fbits(-w / 2.0f));
	const uint32_t disp = rd(A_S_DISPLAY + SLIDE), g = disp ? rd(disp + DISPLAY_GRAPHICS) : 0;
	if (g)
		*(volatile uint8_t *)(uintptr_t)(g + GLES_BIND_2D) = 1;
	keep_width(w);
	gles_set_crop(w < wide_w ? wide_w - w : 0, w < wide_w ? w : 0);
	cur_w = w;
}

static int flow_state(uint32_t flow)
{
	if (!flow)
		return -1;
	const int depth = *(volatile int16_t *)(uintptr_t)(flow + FLOW_DEPTH);
	const uint32_t h = rd(flow + FLOW_STACK), d = h ? rd(h + 8) : 0;
	return depth > 0 && d ? *(volatile int16_t *)(uintptr_t)(d + 2 * (uint32_t)(depth - 1)) : -1;
}

static int game_menu_state(int s)
{
	switch (s) {
	case 0x01: case 0x08: case 0x09: case 0x0a: case 0x24: case 0x3c:
	case 0x2e: case 0x2f: case 0x31: case 0x32: case 0x39:
	case 0x28:
	case 0x35:
	case 0x3d: case 0x3e: case 0x3f: case 0x40:
	case 0x41: case 0x42:
		return 1;
	}
	return 0;
}

void sp_scene_set_viewport(uint32_t self, int x, int y, int w, int h)
{
	if (wide_w && w == IPHONE_W)
		w = wide_w;
	GUEST_CALL(A_TILEMAP_VIEWPORT + SLIDE, rd(self + GAME_TILEMAP), (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h);
	volatile int32_t *v = (volatile int32_t *)(uintptr_t)(self + GAME_VIEW);
	v[0] = x << 16;
	v[1] = y << 16;
	v[2] = w << 16;
	v[3] = h << 16;
}

/* ---- cheats (GameObject::reduceHealth, lives, level unlock) ---------------- */

/* GameObject::reduceHealth(int damage) @ 0x074f5c */
static int sp_reduce_health(uint32_t self, int damage)
{
	const uint32_t sg = (uint32_t)GUEST_CALL(A_GET_SCENE_GAME + SLIDE);
	const int is_player = (sg != 0 && self == rd(sg + GAME_PLAYER));

	if (is_player && g_cheat_inf_health) {
		*(volatile int16_t *)(uintptr_t)(self + OBJ_HEALTH) = PLAYER_MAX_HP;
		return 0;
	}
	if (!is_player && damage > 0) {
		if (g_cheat_damage_mult == 1)
			damage *= 2;
		else if (g_cheat_damage_mult == 2)
			damage *= 4;
	}

	int16_t old_hp = *(volatile int16_t *)(uintptr_t)(self + OBJ_HEALTH);
	int32_t diff = (int32_t)old_hp - damage;
	if (diff < -32768)
		diff = -32768;
	else if (diff > 32767)
		diff = 32767;
	int16_t new_hp = (int16_t)diff;
	*(volatile int16_t *)(uintptr_t)(self + OBJ_HEALTH) = new_hp;
	if (sg)
		GUEST_CALL(A_ON_REDUCE_HEALTH + SLIDE, sg, self, (uint32_t)(int32_t)old_hp, (uint32_t)(int32_t)new_hp);
	return *(volatile int16_t *)(uintptr_t)(self + OBJ_HEALTH) <= 0 ? 1 : 0;
}

/* SceneGame::decrementPlayerLives() @ 0x04a584 */
static void sp_decrement_lives(uint32_t sg)
{
	if (g_cheat_inf_lives)
		return;
	int32_t v = (int32_t)rd(sg + GAME_LIVES) - 1;
	if (v < 0)
		v = 0;
	*(volatile uint32_t *)(uintptr_t)(sg + GAME_LIVES) = (uint32_t)v;
}

/* GameDataRMS::getMaxLevelComplete() @ 0x0a8a60 */
static int sp_get_max_level_complete(uint32_t rms)
{
	if (g_cheat_unlock_levels)
		return 5;
	return (int32_t)rd(rms + RMS_MAX_LEVEL);
}

static void cheats_install(void)
{
	simpsons_redirect(A_REDUCE_HEALTH, 0xe92d40b0u, sp_reduce_health, "GameObject::reduceHealth");
	simpsons_redirect(A_DECREMENT_LIVES, 0xe5903290u, sp_decrement_lives, "SceneGame::decrementPlayerLives");
	simpsons_redirect(A_GET_MAX_LEVEL, 0xe5900018u, sp_get_max_level_complete, "GameDataRMS::getMaxLevelComplete");
}

/* ---- glyph cache expansion (fixes Inflato Head pack overflow) -------------- */

#define A_GLYPH_CACHE_SIZE 0x3244c
#define A_GLYPH_ALLOC      0xaac48
#define A_GLYPH_CLEAR      0xaaa98
#define A_BOX_ALLOC        0xac9c0
#define GLYPH_BOXES        0x04
#define GLYPH_CACHES       4

static struct { uint32_t gsr; int used; } glyph_cache[GLYPH_CACHES];
static int glyph_room = 256 * 256;

static uint32_t sp_glyph_alloc(uint32_t gsr, int w, int h)
{
	for (int i = 0; i < GLYPH_CACHES; i++)
		if (glyph_cache[i].gsr == gsr || !glyph_cache[i].gsr) {
			glyph_cache[i].gsr = gsr;
			glyph_cache[i].used += w * h;
			break;
		}
	return GUEST_CALL(A_BOX_ALLOC + SLIDE, gsr + GLYPH_BOXES, (uint32_t)w, (uint32_t)h);
}

static void glyph_cache_frame(void)
{
	for (int i = 0; i < GLYPH_CACHES && glyph_cache[i].gsr; i++)
		if (glyph_cache[i].used > glyph_room / 2) {
			glyph_cache[i].used = 0;
			GUEST_CALL(A_GLYPH_CLEAR + SLIDE, glyph_cache[i].gsr);
		}
}

static void glyph_cache_install(void)
{
	if (patch_word(A_GLYPH_CACHE_SIZE, 0xe3a01c01u, 0xe3a01c02u) == 0)
		glyph_room = 512 * 512;
	simpsons_redirect(A_GLYPH_ALLOC, 0xe92d40f0u, sp_glyph_alloc, "GlyphStringRenderer::alloc");
}

void gles_frame_hook(void)
{
	glyph_cache_frame();

	const uint32_t engine = rd(A_APP_ENGINE + SLIDE);
	uint32_t scene = 0;
	if (engine) {
		const uint32_t head = engine + ENGINE_SCENES, last = rd(head + 4);
		if (rd(head) != head && last)
			scene = rd(last + 8);
	}
	const uint32_t vp = scene ? rd(scene) : 0;
	const int in_scene_game = (vp >= VT_SCENE_GAME + SLIDE && vp < VT_SCENE_GAME + SLIDE + 0x40);

	/* Keep Homer's health bar full immediately when Infinite Health is enabled */
	if (g_cheat_inf_health && in_scene_game) {
		const uint32_t player = rd(scene + GAME_PLAYER);
		if (player) {
			int16_t hp = *(volatile int16_t *)(uintptr_t)(player + OBJ_HEALTH);
			if (hp > 0 && hp < PLAYER_MAX_HP) {
				*(volatile int16_t *)(uintptr_t)(player + OBJ_HEALTH) = PLAYER_MAX_HP;
				GUEST_CALL(A_ON_INCREASE_HEALTH + SLIDE, scene, player, (uint32_t)(int32_t)hp, (uint32_t)PLAYER_MAX_HP);
			}
		}
	}

	if (!wide_w)
		return;
	const int game = in_scene_game && !game_menu_state(flow_state(rd(scene + SCENE_FLOW)));
	const int w = game ? wide_w : IPHONE_W;
	if (w != cur_w)
		set_width(w);
	else
		keep_width(w);
}

static void widescreen_install(int w)
{
	if (arm_imm((uint32_t)w) < 0 || arm_imm((uint32_t)(w - 320)) < 0 || w < IPHONE_W)
		return;
	int ok = 1;
	ok &= patch_word(0x9a930, 0xe3a03e1eu, 0xe3a03e1eu) == 0;
	ok &= patch_word(0x9a948, 0xe24330a0u, 0xe24330a0u) == 0;
	ok &= patch_word(0x9ac20, fbits(480.0f), fbits(480.0f)) == 0;
	ok &= patch_word(0x9ac28, fbits(240.0f), fbits(240.0f)) == 0;
	ok &= patch_word(0x9ac30, fbits(-240.0f), fbits(-240.0f)) == 0;
	if (!ok)
		return;
	wide_w = cur_w = w;
	set_width(w);
	simpsons_redirect(A_SCENE_VIEWPORT, 0xe92d40f0u, sp_scene_set_viewport, "SceneGame::setViewport");
}

/* ---- conf.ini & VitaRender menu (L + R + SELECT) --------------------------- */

#define CONF_PATH DATA_DIR "/conf.ini"

int simpsons_conf(const char *key, int def)
{
	FILE *f = fopen(CONF_PATH, "r");
	if (!f)
		return def;
	char line[128];
	const size_t n = strlen(key);
	int v = def;
	while (fgets(line, sizeof(line), f)) {
		const char *p = line;
		while (*p == ' ' || *p == '\t')
			p++;
		if (strncmp(p, key, n) != 0)
			continue;
		p += n;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '=')
			v = atoi(p + 1);
	}
	fclose(f);
	return v;
}

/* Remove J2ME-era 2 ms sleeps in TileMap::setCamera */
static void no_camera_sleeps(void)
{
	static const uint32_t at[3] = { 0x3b4c4, 0x3b4d4, 0x3b4e8 };
	static const uint32_t bl[3] = { 0xebff7005u, 0xebff7001u, 0xebff6ffcu };
	for (int i = 0; i < 3; i++)
		patch_word(at[i], bl[i], 0xe1a00000u);
}

static bool g_opt_widescreen;
static bool g_opt_hires;
static bool g_opt_showtouch;

static void conf_save(void)
{
	FILE *f = fopen(CONF_PATH, "w");
	if (!f)
		return;
	fprintf(f, "widescreen=%d\n", g_opt_widescreen ? 1 : 0);
	fprintf(f, "hires=%d\n", g_opt_hires ? 1 : 0);
	fprintf(f, "showtouch=%d\n", g_opt_showtouch ? 1 : 0);
	fclose(f);
}

static void on_opt_changed(void *user)
{
	(void)user;
	conf_save();
}

void simpsons_register_vren_menu(void)
{
	static const char *const k_damage_labels[] = {
		"1x (Normal)", "2x Damage", "4x Damage"
	};

	g_opt_widescreen = simpsons_conf("widescreen", 0) != 0;
	g_opt_hires      = simpsons_conf("hires", 0) != 0;
	g_opt_showtouch  = simpsons_conf("showtouch", 0) != 0;

	vrenClearMenuItems();

	/* Tab 1: Cheats */
	vrenRegisterCheatSection("PLAYER & COMBAT");
	vrenRegisterCheatBool("Infinite Health", &g_cheat_inf_health, NULL, NULL);
	vrenRegisterCheatInt("Damage Multiplier", &g_cheat_damage_mult, 0, 2, 1, k_damage_labels, NULL, NULL);
	vrenRegisterCheatBool("Infinite Lives", &g_cheat_inf_lives, NULL, NULL);
	vrenRegisterCheatSection("PROGRESSION");
	vrenRegisterCheatBool("Unlock All Levels", &g_cheat_unlock_levels, NULL, NULL);

	/* Tab 3: Game Options */
	vrenRegisterGameOptionSection("THE SIMPSONS ARCADE");
	vrenRegisterGameOptionBool("Widescreen (16:9 Levels)", &g_opt_widescreen, on_opt_changed, NULL);
	vrenMarkLastItemRequiresRestart();
	vrenRegisterGameOptionBool("Hi-Res Framebuffer", &g_opt_hires, on_opt_changed, NULL);
	vrenMarkLastItemRequiresRestart();
	vrenRegisterGameOptionBool("Show Touch Controls", &g_opt_showtouch, on_opt_changed, NULL);
	vrenMarkLastItemRequiresRestart();
}

void simpsons_install(void)
{
	uikit_screen_h_pt = simpsons_conf("widescreen", 0) ? 564 : 480;
	gles_set_screen_hires(simpsons_conf("hires", 0));
	if (uikit_screen_h_pt != 480)
		widescreen_install(uikit_screen_h_pt);
	no_camera_sleeps();
	glyph_cache_install();
	cheats_install();
	simpsons_input_install();
	simpsons_text_install();
	simpsons_glyphs_install();
	simpsons_art_install();
}
