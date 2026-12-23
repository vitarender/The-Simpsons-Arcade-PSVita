/*
 * The Simpsons Arcade for PS Vita (unofficial port of the iOS game,
 * simpsons3_iphone_en 1.1.43): entry point.
 *
 * Checks what the port needs (kubridge, the shader compiler, the owner's
 * simpsons3_iphone_en.app), loads the game with macho.c, runs its static
 * initializers and calls its main(). No game data is part of the VPK:
 * everything is read from DATA_DIR.
 */
#include <psp2/appmgr.h>
#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/message_dialog.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/power.h>
#include <psp2/vshbridge.h>
#include <kubridge.h>

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <vitarender.h>
#include <vren_gl.h>

#include "font.h"
#include "fs/vfs.h"
#include "gfx.h"
#include "imports.h"
#include "input.h"
#include "ipa.h"
#include "log.h"
#include "macho.h"
#include "objc.h"
#include "services/services.h"
#include "services/simpsons.h"
#include "sys/hle_lock.h"

void libsystem_init(void);
void threads_init(void);
void libstdcxx_init(void);
extern int uikit_main_reached;

/*
 * MAIN memory (365 MiB with ATTRIBUTE2=12):
 *   image          1 MiB  kubridge blocks at link address + SLIDE, taken
 *                         before VitaRender: __TEXT 0.8 MiB, __DATA 68 KiB
 *   newlib heap  160 MiB  shared by the game (its images are decoded here
 *                         before they become textures) and the host
 *   main stack     4 MiB  the UIKit thread; the game's pthreads take theirs
 *                         from remaining MAIN memory (sys/threads.c)
 *   VitaRender    24 MiB  GPU-mapped RAM pool + 12 MiB scratch ring + CDRAM
 */
unsigned int _newlib_heap_size_user = 160 * 1024 * 1024;
unsigned int sceLibcHeapSize = 4 * 1024 * 1024;
const unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;
const int sceUserMainThreadPriority = 0x60;

#define GAME_TITLE "The Simpsons Arcade"
#define SIMPSONS_THEME_RGB 0xFFD90Fu

static char bundle_dir[256];
static int gl_ready, fonts_ok;

static int file_exists(const char *path)
{
	SceIoStat st;
	return sceIoGetstat(path, &st) >= 0;
}

static const char *find_shacccg_path(void)
{
	if (file_exists("ur0:data/libshacccg.suprx"))
		return "ur0:data/libshacccg.suprx";
	if (file_exists("ur0:data/external/libshacccg.suprx"))
		return "ur0:data/external/libshacccg.suprx";
	if (file_exists("ux0:data/libshacccg.suprx"))
		return "ux0:data/libshacccg.suprx";
	return NULL;
}

static int shader_compiler_present(void)
{
	return find_shacccg_path() != NULL;
}

static void init_vitarender(int for_game)
{
	if (gl_ready)
		return;
	VrenConfig cfg;
	vrenDefaultConfig(&cfg);
	cfg.width                  = SCREEN_W;
	cfg.height                 = SCREEN_H;
	cfg.display_buffers        = 3;
	cfg.msaa                   = VREN_MSAA_NONE;
	cfg.wait_vblank            = true;
	cfg.ram_pool_size          = for_game ? (24u << 20) : (16u << 20);
	cfg.cdram_pool_size        = for_game ? 0u : (16u << 20);
	cfg.scratch_size_per_frame = for_game ? (4u << 20) : (1u << 20);
	cfg.shacccg_path           = find_shacccg_path();
	cfg.log_path               = "";
	cfg.show_splash            = for_game != 0;
	cfg.enable_overlay         = for_game != 0;
	cfg.theme_color_rgb        = SIMPSONS_THEME_RGB;
	cfg.enable_shader_cache    = true;
	cfg.fbo_msaa               = false;
	vrenInit(&cfg);
	gl_ready = 1;
	if (for_game)
		simpsons_register_vren_menu();
}

/* ---- message screen ------------------------------------------------------ */

#define MSG_LINES 24
#define MSG_TEXT 12.0f
#define MSG_WIDTH 440.0f

static int wrap_lines(const char *msg, char lines[MSG_LINES][128])
{
	int n = 0;
	const char *p = msg;
	while (*p && n < MSG_LINES) {
		const char *end = strchr(p, '\n');
		if (!end)
			end = p + strlen(p);
		if (end == p)
			lines[n++][0] = 0;
		while (p < end && n < MSG_LINES) {
			const char *fit = NULL, *r = p;
			while (r < end) {
				const char *w = r;
				while (w < end && *w != ' ')
					w++;
				int len = (int)(w - p) < 127 ? (int)(w - p) : 127;
				memcpy(lines[n], p, len);
				lines[n][len] = 0;
				if (fit && font_width(lines[n], MSG_TEXT * 1.2f) > MSG_WIDTH)
					break;
				fit = w;
				r = w < end ? w + 1 : w;
			}
			int len = (int)(fit - p) < 127 ? (int)(fit - p) : 127;
			memcpy(lines[n], p, len);
			lines[n++][len] = 0;
			p = fit;
			while (p < end && *p == ' ')
				p++;
		}
		p = *end ? end + 1 : end;
	}
	return n;
}

/* Native system message dialog fallback when libshacccg.suprx is absent. */
static void dialog_and_quit(const char *title, const char *msg) __attribute__((noreturn));
static void dialog_and_quit(const char *title, const char *msg)
{
	static char text[1024];
	snprintf(text, sizeof(text), "%.100s\n\n%.900s", title, msg);
	init_vitarender(0);
	SceMsgDialogUserMessageParam user;
	memset(&user, 0, sizeof(user));
	user.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
	user.msg = (SceChar8 *)text;
	SceMsgDialogParam param;
	sceMsgDialogParamInit(&param);
	param.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
	param.userMsgParam = &user;
	if (sceMsgDialogInit(&param) >= 0) {
		while (sceMsgDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED) {
			glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
			glClear(GL_COLOR_BUFFER_BIT);
			vrenSwapBuffersEx(true, true);
		}
		sceMsgDialogTerm();
	}
	sceKernelExitProcess(0);
	for (;;)
		;
}

/* Show `msg` until a button or a touch, then quit. */
static void show_and_quit(const char *title, const char *fmt, ...) __attribute__((noreturn, format(printf, 2, 3)));
static void show_and_quit(const char *title, const char *fmt, ...)
{
	char msg[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	tlog("== %s: %s", title, msg);
	if (!shader_compiler_present())
		dialog_and_quit(title, msg);
	if (!gl_ready) {
		init_vitarender(0);
		gfx_init();
	}
	if (!fonts_ok)
		fonts_ok = font_init() == 0;
	input_init();
	static char lines[MSG_LINES][128];
	int n = fonts_ok ? wrap_lines(msg, lines) : 0, armed = 0;
	input_state in;
	for (;;) {
		input_poll(&in);
		if (!in.held && !in.ntouch)
			armed = 1;
		else if (armed && (in.pressed || in.down))
			break;
		gfx_begin();
		gfx_rect(36, 30, 461, 260, 0x101420ffu);
		gfx_frame(36, 30, 461, 260, 1, 0x3a6cc8ffu);
		if (fonts_ok) {
			font_draw(title, 46, 40, 16, 0x39c6ffffu, ALIGN_LEFT, 0);
			for (int i = 0; i < n; i++)
				font_draw(lines[i], 46, 66 + i * 15.0f, MSG_TEXT * 1.2f, 0xffffffffu, ALIGN_LEFT, MSG_WIDTH);
			font_draw("Press any button or touch the screen to quit.", 46, 268, 11, 0x999999ffu, ALIGN_LEFT, MSG_WIDTH);
		}
		gfx_present();
	}
	sceKernelExitProcess(0);
	for (;;)
		;
}

/* ---- first start from an .ipa: the unpacking screen ------------------------- */

static void gl_up(int for_game)
{
	if (!gl_ready) {
		init_vitarender(for_game);
		gfx_init();
		if (!for_game) {
			gfx_begin();
			gfx_present();
		}
	}
	if (!for_game && !fonts_ok)
		fonts_ok = font_init() == 0;
}

static void unpack_progress(const char *name, uint64_t done, uint64_t total)
{
	static SceUInt64 last;
	SceUInt64 now = sceKernelGetProcessTimeWide();
	if (name && now - last < 100000)
		return;
	last = now;
	gl_up(0);
	float frac = total ? (float)done / (float)total : 1.0f;
	char pct[64];
	snprintf(pct, sizeof(pct), "%d%%  (%u of %u MB)", (int)(frac * 100.0f), (unsigned)(done >> 20), (unsigned)(total >> 20));
	gfx_begin();
	gfx_rect(36, 30, 461, 260, 0x101420ffu);
	gfx_frame(36, 30, 461, 260, 1, 0x3a6cc8ffu);
	if (fonts_ok) {
		font_draw(GAME_TITLE, 46, 40, 16, 0x39c6ffffu, ALIGN_LEFT, 0);
		font_draw("Unpacking the game from your .ipa.", 46, 80, MSG_TEXT * 1.2f, 0xffffffffu, ALIGN_LEFT, MSG_WIDTH);
		font_draw("This happens only on the first start.", 46, 98, MSG_TEXT * 1.2f, 0xffffffffu, ALIGN_LEFT, MSG_WIDTH);
		font_draw(name ? name : "", 46, 150, MSG_TEXT, 0x999999ffu, ALIGN_LEFT, MSG_WIDTH);
		font_draw(pct, 46, 200, MSG_TEXT * 1.2f, 0xffffffffu, ALIGN_LEFT, MSG_WIDTH);
	}
	gfx_rect(46, 170, 441, 14, 0x303848ffu);
	gfx_rect(46, 170, 441 * frac, 14, 0x3a6cc8ffu);
	gfx_present();
}

static void restart_after_unpack(void) __attribute__((noreturn));
static void restart_after_unpack(void)
{
	tlog("ipa: unpacked; restarting cleanly for game boot");
	int r = sceAppMgrLoadExec("app0:eboot.bin", NULL, NULL);
	if (r == 0)
		for (int i = 0; i < 300; i++)
			unpack_progress(NULL, 1, 1);
	show_and_quit(GAME_TITLE ": the game is unpacked", "Start the game again. (sceAppMgrLoadExec: 0x%08X)", (unsigned)r);
}

/* ---- crashes: registers and the game's return addresses on the stack ---- */

static void on_abort(KuKernelAbortContext *ctx)
{
	char a[96], b[96];
	tlog("!! %s abort at pc %08x (%s), lr %08x (%s)", ctx->abortType == 1 ? "data" : "prefetch",
	     (unsigned)ctx->pc, macho_describe(ctx->pc, a, sizeof(a)), (unsigned)ctx->lr, macho_describe(ctx->lr, b, sizeof(b)));
	tlog("   FAR %08x FSR %08x sp %08x", (unsigned)ctx->FAR, (unsigned)ctx->FSR, (unsigned)ctx->sp);
	tlog("   r0 %08x r1 %08x r2 %08x r3 %08x r4 %08x r5 %08x r6 %08x", (unsigned)ctx->r0, (unsigned)ctx->r1,
	     (unsigned)ctx->r2, (unsigned)ctx->r3, (unsigned)ctx->r4, (unsigned)ctx->r5, (unsigned)ctx->r6);
	tlog("   r7 %08x r8 %08x r9 %08x r10 %08x r11 %08x r12 %08x", (unsigned)ctx->r7, (unsigned)ctx->r8,
	     (unsigned)ctx->r9, (unsigned)ctx->r10, (unsigned)ctx->r11, (unsigned)ctx->r12);
	const uint32_t *sp = (const uint32_t *)ctx->sp;
	int shown = 0;
	for (int i = 0; i < 256 && shown < 16; i++) {
		uint32_t v = sp[i];
		if (v >= g_image.text_start && v < g_image.text_end) {
			tlog("   [sp+%03x] %s", i * 4, macho_describe(v, a, sizeof(a)));
			shown++;
		}
	}
	import_report();
	sceKernelExitProcess(1);
}

static int ku_stub_resolved(const void *stub)
{
	const uint32_t *s = (const uint32_t *)((uintptr_t)stub & ~1u);
	const uint32_t *ref = (const uint32_t *)((uintptr_t)kuKernelFlushCaches & ~1u);
	return (s[0] & 0xfff0f000u) == (ref[0] & 0xfff0f000u) && (s[1] & 0xfff0f000u) == (ref[1] & 0xfff0f000u);
}

/* ---- requirements -------------------------------------------------------- */

static void check_requirements(void)
{
	int search_unk[2] = { 0, 0 };
	int no_kubridge = _vshKernelSearchModuleByName("kubridge", search_unk) < 0;
	if (!shader_compiler_present())
		show_and_quit(GAME_TITLE ": libshacccg.suprx is missing",
		              "ur0:data/libshacccg.suprx (Sony's runtime shader compiler) is missing. Place "
		              "libshacccg.suprx in ur0:data/ and start the game again.%s",
		              no_kubridge ? "\n\nkubridge is missing too: install kubridge.skprx (v0.3.1 or later) under "
		                            "*KERNEL in ur0:tai/config.txt and reboot." : "");
	if (no_kubridge)
		show_and_quit(GAME_TITLE ": kubridge is missing",
		              "Install kubridge.skprx (v0.3.1 or later) under *KERNEL in ur0:tai/config.txt and reboot.");
	static const char *const candidates[] = {
		DATA_DIR "/" BUNDLE_NAME, DATA_DIR "/Payload/" BUNDLE_NAME,
		"ur0:data/thesimpsonsarcade/" BUNDLE_NAME, "ur0:data/thesimpsonsarcade/Payload/" BUNDLE_NAME,
	};
	char path[300];
	for (unsigned i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		snprintf(path, sizeof(path), "%s/" APP_EXECUTABLE, candidates[i]);
		if (file_exists(path)) {
			snprintf(bundle_dir, sizeof(bundle_dir), "%s", candidates[i]);
			break;
		}
	}
	if (!bundle_dir[0]) {
		char err[256];
		int r = ipa_unpack(DATA_DIR "/" BUNDLE_NAME, unpack_progress, err, sizeof(err));
		if (r < 0)
			show_and_quit(GAME_TITLE ": cannot unpack the .ipa", "%s", err);
		if (r > 0 && gl_ready)
			restart_after_unpack();
		if (r > 0)
			snprintf(bundle_dir, sizeof(bundle_dir), "%s", DATA_DIR "/" BUNDLE_NAME);
	}
	if (!bundle_dir[0])
		show_and_quit(GAME_TITLE ": game files not found",
		              "Copy the .ipa of your THE SIMPSONS ARCADE (iOS 1.1.43) to " DATA_DIR "/ (any file name ending in "
		              ".ipa). It is unpacked there on the first start (it needs 80 MB free on ux0:).\n\nOr copy its "
		              "Payload/" BUNDLE_NAME " folder to " DATA_DIR "/" BUNDLE_NAME ".");
	snprintf(path, sizeof(path), "%s/Info.plist", bundle_dir);
	tlog("bundle: %s (Info.plist %s)", bundle_dir, file_exists(path) ? "found" : "MISSING");
}

/* ---- the game ------------------------------------------------------------ */

static const char *argv_[] = { IOS_EXECUTABLE, NULL };
static const char *envp_[] = { "HOME=" IOS_HOME, NULL };
static const char *apple_[] = { "executable_path=" IOS_EXECUTABLE, NULL };
static int argc_ = 1;
static const char **argvp = argv_, **envpp = envp_;
static const char *progname = APP_EXECUTABLE;
static struct { const void *mh; int *argc; const char ***argv; const char ***environ; const char **progname; } progvars;

int main(void)
{
	log_init();
	tlog(GAME_TITLE " Vita: start (built " __DATE__ " " __TIME__ ")");
	hle_lock_init();
	threads_init();

	SceAppUtilInitParam init_param;
	SceAppUtilBootParam boot_param;
	memset(&init_param, 0, sizeof(init_param));
	memset(&boot_param, 0, sizeof(boot_param));
	sceAppUtilInit(&init_param, &boot_param);
	scePowerSetArmClockFrequency(444);
	scePowerSetBusClockFrequency(222);
	scePowerSetGpuClockFrequency(222);
	scePowerSetGpuXbarClockFrequency(166);

	check_requirements();

	if (ku_stub_resolved((const void *)kuKernelRegisterAbortHandler)) {
		KuKernelAbortHandlerOpt aopt = { .size = sizeof(aopt) };
		int ar = kuKernelRegisterAbortHandler(on_abort, NULL, &aopt);
		tlog("abort handler: %s (0x%08x)", ar < 0 ? "not available" : "on", (unsigned)ar);
	} else {
		const uint32_t *s = (const uint32_t *)((uintptr_t)kuKernelRegisterAbortHandler & ~1u);
		tlog("abort handler: not available (kubridge older than v0.3; stub %08x %08x %08x)",
		     (unsigned)s[0], (unsigned)s[1], (unsigned)s[2]);
	}

	imports_init();
	libsystem_init();
	libstdcxx_init();
	vfs_init(bundle_dir, DATA_DIR "/home");
	objc_init();
	char err[256], path[300];
	snprintf(path, sizeof(path), "%s/" APP_EXECUTABLE, bundle_dir);
	macho_image img;
	if (macho_load(path, &img, err, sizeof(err)) < 0)
		show_and_quit(GAME_TITLE ": cannot load " APP_EXECUTABLE, "%s", err);
	objc_load_image();
	services_image_loaded();

	/* Initialize VitaRender after kubridge image blocks are placed. */
	gl_up(1);
	progvars.mh = (const void *)img.text_start;
	progvars.argc = &argc_;
	progvars.argv = &argvp;
	progvars.environ = &envpp;
	progvars.progname = &progname;
	char where[96];
	for (int i = 0; i < img.ninit; i++) {
		uintptr_t fn = img.init_funcs[i];
		tlog("init %d/%d: %s", i + 1, img.ninit, macho_describe(fn, where, sizeof(where)));
		GUEST_CALL(fn, (uint32_t)argc_, (uint32_t)(uintptr_t)argv_, (uint32_t)(uintptr_t)envp_, (uint32_t)(uintptr_t)apple_,
		           (uint32_t)(uintptr_t)&progvars);
	}
	tlog("static initializers done; calling main");
	int ret = (int)GUEST_CALL(img.main_addr, (uint32_t)argc_, (uint32_t)(uintptr_t)argv_, (uint32_t)(uintptr_t)envp_,
	                          (uint32_t)(uintptr_t)apple_);
	tlog("main returned %d", ret);
	import_report();

	show_and_quit(GAME_TITLE ": the game stopped",
	              "The game exited (main returned %d).\n"
	              "UIApplicationMain: %s.\n\n"
	              "%d relocations, %d binds (%d unresolved), %d C++ initializers.",
	              ret, uikit_main_reached ? "reached" : "NOT reached", img.relocs,
	              img.binds + img.lazy_binds + img.weak_binds, img.unresolved, img.ninit);
}
