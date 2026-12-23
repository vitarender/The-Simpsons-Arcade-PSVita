/*
 * Virtual file system interface.
 */
#ifndef VFS_H
#define VFS_H

#include <stddef.h>
#include <stdint.h>

#define IOS_HOME "/var/mobile/Applications/5135B0A5-0000-4000-8000-00000000A5CA"
#define APP_EXECUTABLE "simpsons3_iphone_en"  /* CFBundleExecutable */
#define BUNDLE_NAME APP_EXECUTABLE ".app"
#define IOS_BUNDLE IOS_HOME "/" BUNDLE_NAME
#define IOS_EXECUTABLE IOS_BUNDLE "/" APP_EXECUTABLE

/* bundle_dir: the Vita folder of simpsons3_iphone_en.app; home_dir: the Vita folder of the
 * writable home (created with its subfolders when missing). */
void vfs_init(const char *bundle_dir, const char *home_dir);

/* Serve the bundle file `rel` (relative to the bundle, "res/en.lproj/x.bin")
 * from the Vita file `host` instead (services/simpsons_text.c). */
void vfs_override(const char *rel, const char *host);

/* Normalized absolute iOS path ('.', '..', '//' and a trailing '/' resolved), malloc'ed. */
char *vfs_normalize(const char *path);

/* Vita path of an iOS path into out (n bytes): 1 for a file or folder that
 * can exist there (bundle or home), 0 when the path is outside both (absent,
 * or one of HOME's parent directories: see vfs_stat). */
int vfs_host_path(const char *ios_path, char *out, size_t n);
/* A host file is about to be written, truncated, removed or renamed
 * (foundation/filehandle.c drops what it cached of it). */
void vfs_changed(const char *host) __attribute__((weak));

enum { VFS_NONE = 0, VFS_FILE = 1, VFS_DIR = 2 };
typedef struct {
	int type;            /* VFS_NONE, VFS_FILE, VFS_DIR */
	uint64_t size;
	int64_t mtime;       /* seconds since 1970 (bundle files: the 1.10.10 build date) */
	int writable;        /* inside the home */
} vfs_stat_t;
int vfs_stat(const char *ios_path, vfs_stat_t *st);   /* 0, or -1 when absent */

/* Whole-file helpers; the result of vfs_read_all is malloc'ed (+1 byte, NUL). */
uint8_t *vfs_read_all(const char *ios_path, uint32_t *size);
/* The same, letting the HLE lock go while the file is read (the path is
 * looked up under it): for big reads on a game thread, so the frame loop goes
 * on meanwhile (audiotoolbox.c's ExtAudioFileOpenURL). */
uint8_t *vfs_read_all_blocking(const char *ios_path, uint32_t *size);
int vfs_write_all(const char *ios_path, const void *data, uint32_t size, int atomic);   /* 0 or -1 */

/* Directory listing: malloc'ed array of malloc'ed names (without . and ..), *count entries. */
char **vfs_list(const char *ios_path, int *count);
void vfs_free_list(char **names, int count);

int vfs_mkdir(const char *ios_path, int intermediate);   /* 0 or -1 */
int vfs_remove(const char *ios_path);                    /* file or folder (recursive); 0 or -1 */
int vfs_rename(const char *from, const char *to);        /* 0 or -1 */

#endif
