/*
 * Movie playback with SceAvPlayer (video.c), for MPMoviePlayerController
 * (services/mediaplayer.c): one movie at a time, H.264 + AAC .m4v files of
 * the bundle. The sound track plays on its own audio port; decoded frames are
 * presented through a VitaRender texture.
 */
#ifndef VIDEO_H
#define VIDEO_H

#include <vitarender.h>
#include <vren_gl.h>

/* Start the Vita file `path` (stops the movie before). loop: start again at
 * the end until video_stop. Returns 0, or -1 if it cannot be played.
 * video_play, video_stop, video_pause, video_resume and video_poll: main thread. */
int video_play(const char *path, int loop);
void video_stop(void);
void video_pause(void);
void video_resume(void);
/* Once per frame: notices the end (loops or stops). Returns 1 once when a
 * movie that does not loop has ended by itself. */
int video_poll(void);
void video_set_loop(int loop);
int video_state(void);       /* 0 stopped, 1 playing, 2 paused */
double video_position(void); /* seconds */
/* The GL thread, while drawing: the latest picture (a texture of w x h
 * pixels), or 0 when there is none yet. */
GLuint video_texture(int *w, int *h);

#endif
