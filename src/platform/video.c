/*
 * Movie playback with SceAvPlayer (see video.h).
 *
 * Decoded frames (YVU420P2, in GPU-mapped memory requested by SceAvPlayer) are
 * bound directly to a VitaRender texture's underlying SceGxmTexture via
 * vrenGetGxmTexture(). The audio track plays on its own 48 kHz port from a
 * dedicated thread.
 *
 * Threads: the main thread starts, stops and polls the movie; the game's
 * render thread fetches frames (video_texture) while composing UIKit views.
 * A lightweight mutex guards shared state, and retired frame buffers are freed
 * on the render thread after glFinish().
 *
 * Memory: frames allocate from CDRAM first, then physically contiguous RAM,
 * then uncached main RAM.
 */
#include <psp2/audioout.h>
#include <psp2/avplayer.h>
#include <psp2/gxm.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>

#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include "log.h"
#include "video.h"

#define FRAME_TEXTURES 4
#define MAX_DEAD 16
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

static SceAvPlayerHandle player;
static int open_player;
static volatile int state;   /* 0 stopped, 1 playing, 2 paused */
static int looping;
static char path_now[320];
static GLuint textures[FRAME_TEXTURES];
static SceGxmTexture *gxm[FRAME_TEXTURES];
static int frame_idx, have_frame, frame_w, frame_h;
static volatile int audio_run;
static SceKernelLwMutexWork lock;
static int inited;
static int active_seen;      /* the player has started since the source was added */
static SceUInt64 open_time;  /* when the source was added */
static void *dead[MAX_DEAD]; /* frame memory to free on the render thread */
static int ndead;

/* -------------------------------------------------------------- memory */
static void *mem_alloc(void *p, uint32_t align, uint32_t size)
{
	(void)p;
	return memalign(align < 16 ? 16 : align, size);
}

static void mem_free(void *p, void *ptr)
{
	(void)p;
	free(ptr);
}

static void *gpu_alloc(void *p, uint32_t align, uint32_t size)
{
	(void)p;
	(void)align;
	void *base = NULL;
	SceUID block = sceKernelAllocMemBlock("video frame", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
	                                      ALIGN(size, 256 * 1024), NULL);
	if (block < 0)
		block = sceKernelAllocMemBlock("video frame", SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
		                               ALIGN(size, 1024 * 1024), NULL);
	if (block < 0)
		block = sceKernelAllocMemBlock("video frame", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE,
		                               ALIGN(size, 4 * 1024), NULL);
	if (block < 0) {
		tlog("!! video: no memory for a %u-byte frame (0x%08X)", (unsigned)size, block);
		return NULL;
	}
	sceKernelGetMemBlockBase(block, &base);
	SceKernelMemBlockInfo info;
	memset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	sceKernelGetMemBlockInfoByAddr(base, &info);
	sceGxmMapMemory(base, info.mappedSize, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE);
	return base;
}

static void free_frame(void *ptr)
{
	SceUID block = sceKernelFindMemBlockByAddr(ptr, 0);
	sceGxmUnmapMemory(ptr);
	if (block >= 0)
		sceKernelFreeMemBlock(block);
}

/* called by the player (under `lock`): freed later by the render thread */
static void gpu_free(void *p, void *ptr)
{
	(void)p;
	if (!ptr)
		return;
	if (ndead < MAX_DEAD)
		dead[ndead++] = ptr;
	else
		free_frame(ptr);     /* should not happen: a few frames per movie */
}

/* --------------------------------------------------------------- audio */
static int audio_main(SceSize args, void *argp)
{
	(void)args;
	(void)argp;
	int port = -1, grain = 0, rate = 0, mode = -1;
	while (audio_run) {
		SceAvPlayerFrameInfo f;
		int got = 0;
		sceKernelLockLwMutex(&lock, 1, NULL);
		if (state == 1 && open_player && sceAvPlayerIsActive(player) && sceAvPlayerGetAudioData(player, &f))
			got = 1;
		sceKernelUnlockLwMutex(&lock, 1);
		if (!got) {
			sceKernelDelayThread(2000);
			continue;
		}
		int ch = f.details.audio.channelCount == 1 ? 1 : 2;
		int g = f.details.audio.size / (2 * ch);
		int m = ch == 1 ? SCE_AUDIO_OUT_MODE_MONO : SCE_AUDIO_OUT_MODE_STEREO;
		if (port < 0) {
			port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, g, 48000, m);
			grain = g;
			rate = 48000;
			mode = m;
		}
		if (port >= 0 && (g != grain || (int)f.details.audio.sampleRate != rate || m != mode)) {
			sceAudioOutSetConfig(port, g, f.details.audio.sampleRate, m);
			grain = g;
			rate = f.details.audio.sampleRate;
			mode = m;
		}
		if (port >= 0)
			sceAudioOutOutput(port, f.pData);
	}
	if (port >= 0)
		sceAudioOutReleasePort(port);
	return 0;
}

/* -------------------------------------------------------------- player */
static int open_source(const char *path)
{
	SceAvPlayerInitData init;
	memset(&init, 0, sizeof(init));
	init.memoryReplacement.allocate = mem_alloc;
	init.memoryReplacement.deallocate = mem_free;
	init.memoryReplacement.allocateTexture = gpu_alloc;
	init.memoryReplacement.deallocateTexture = gpu_free;
	init.basePriority = 0xa0;
	init.numOutputVideoFrameBuffers = FRAME_TEXTURES;
	init.autoStart = SCE_TRUE;
	player = sceAvPlayerInit(&init);
	/* the handle is an address; errors are SCE_AVPLAYER_ERROR_* (0x806Axxxx) or 0 */
	if (!player || ((uint32_t)player >> 16) == 0x806a) {
		tlog("!! video: sceAvPlayerInit 0x%08X", (unsigned)player);
		return -1;
	}
	int r = sceAvPlayerAddSource(player, path);
	if (r < 0) {
		tlog("!! video: sceAvPlayerAddSource(%s) 0x%08X", path, (unsigned)r);
		sceAvPlayerClose(player);
		return -1;
	}
	open_player = 1;
	have_frame = 0;
	active_seen = 0;
	open_time = sceKernelGetProcessTimeWide();
	return 0;
}

static void close_player(void)
{
	if (open_player) {
		open_player = 0;
		sceAvPlayerStop(player);
		sceAvPlayerClose(player);
	}
	have_frame = 0;
}

static void init_once(void)
{
	if (inited)
		return;
	inited = 1;
	sceKernelCreateLwMutex(&lock, "video", SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, NULL);
	int r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
	if (r < 0)
		tlog("!! video: SceAvPlayer module 0x%08X", (unsigned)r);
}

int video_play(const char *path, int loop)
{
	init_once();
	sceKernelLockLwMutex(&lock, 1, NULL);
	close_player();
	state = 0;
	snprintf(path_now, sizeof(path_now), "%s", path);
	int r = open_source(path);
	if (r == 0) {
		looping = loop;
		state = 1;
		if (!audio_run) {
			audio_run = 1;
			SceUID t = sceKernelCreateThread("video audio", audio_main, 0x40, 64 * 1024, 0, 0, NULL);
			if (t >= 0)
				sceKernelStartThread(t, 0, NULL);
		}
		tlog("video: playing %s%s", path, loop ? " (looping)" : "");
	}
	sceKernelUnlockLwMutex(&lock, 1);
	return r;
}

void video_stop(void)
{
	if (!inited)
		return;
	sceKernelLockLwMutex(&lock, 1, NULL);
	if (state)
		tlog("video: %s stopped", path_now);
	state = 0;
	close_player();
	sceKernelUnlockLwMutex(&lock, 1);
}

void video_pause(void)
{
	if (!inited)
		return;
	sceKernelLockLwMutex(&lock, 1, NULL);
	if (state == 1 && open_player) {
		sceAvPlayerPause(player);
		state = 2;
	}
	sceKernelUnlockLwMutex(&lock, 1);
}

void video_resume(void)
{
	if (!inited)
		return;
	sceKernelLockLwMutex(&lock, 1, NULL);
	if (state == 2 && open_player) {
		sceAvPlayerResume(player);
		state = 1;
	}
	sceKernelUnlockLwMutex(&lock, 1);
}

void video_set_loop(int loop) { looping = loop; }

int video_state(void) { return state; }

double video_position(void)
{
	if (!inited)
		return 0;
	sceKernelLockLwMutex(&lock, 1, NULL);
	double t = open_player ? sceAvPlayerCurrentTime(player) / 1000.0 : 0;
	sceKernelUnlockLwMutex(&lock, 1);
	return t;
}

int video_poll(void)
{
	if (!inited || state == 0)
		return 0;
	int ended = 0;
	sceKernelLockLwMutex(&lock, 1, NULL);
	int active = open_player && sceAvPlayerIsActive(player);
	if (active)
		active_seen = 1;
	/* not active before it starts (give it 3 s) and after the last frame */
	if (open_player && !active && (active_seen || sceKernelGetProcessTimeWide() - open_time > 3000000)) {
		if (!active_seen)
			tlog("!! video: %s never started", path_now);
		if (active_seen && looping) {
			close_player();
			if (open_source(path_now) < 0)
				state = 0;
		} else {
			tlog("video: %s ended after %u ms", path_now,
			     (unsigned)((sceKernelGetProcessTimeWide() - open_time) / 1000));
			close_player();
			state = 0;
			ended = 1;
		}
	}
	sceKernelUnlockLwMutex(&lock, 1);
	return ended;
}

GLuint video_texture(int *w, int *h)
{
	if (!inited)
		return 0;
	if (!textures[0]) {
		glGenTextures(FRAME_TEXTURES, textures);
		for (int i = 0; i < FRAME_TEXTURES; i++) {
			glBindTexture(GL_TEXTURE_2D, textures[i]);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			gxm[i] = vrenGetGxmTexture(GL_TEXTURE_2D);
		}
	}
	GLuint t = 0;
	sceKernelLockLwMutex(&lock, 1, NULL);
	if (ndead) {
		glFinish();
		for (int i = 0; i < ndead; i++)
			free_frame(dead[i]);
		ndead = 0;
	}
	SceAvPlayerFrameInfo f;
	if (state == 1 && open_player && sceAvPlayerGetVideoData(player, &f)) {
		frame_idx = (frame_idx + 1) % FRAME_TEXTURES;
		frame_w = f.details.video.width;
		frame_h = f.details.video.height;
		sceGxmTextureInitLinear(gxm[frame_idx], f.pData, SCE_GXM_TEXTURE_FORMAT_YVU420P2_CSC1, frame_w, frame_h, 0);
		sceGxmTextureSetMinFilter(gxm[frame_idx], SCE_GXM_TEXTURE_FILTER_LINEAR);
		sceGxmTextureSetMagFilter(gxm[frame_idx], SCE_GXM_TEXTURE_FILTER_LINEAR);
		have_frame = 1;
	}
	if (state && have_frame) {
		t = textures[frame_idx];
		*w = frame_w;
		*h = frame_h;
	}
	sceKernelUnlockLwMutex(&lock, 1);
	return t;
}
