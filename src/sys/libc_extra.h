/*
 * libSystem part 2 (sys/libc_extra.c): the C API other modules use.
 *
 * errno: the game and its SDKs read errno through ___error(), which returns
 * the address of the calling thread's iOS errno cell. The values are
 * Darwin's (EAGAIN is 35, not newlib's 11), so host code that fails on the
 * game's behalf stores Darwin numbers with ios_set_errno (fs/files.c,
 * foundation/filehandle.c).
 */
#ifndef LIBC_EXTRA_H
#define LIBC_EXTRA_H

#include <stdint.h>

/* Darwin <sys/errno.h> */
enum {
	IOS_EPERM = 1, IOS_ENOENT = 2, IOS_EINTR = 4, IOS_EIO = 5, IOS_EBADF = 9, IOS_ENOMEM = 12, IOS_EACCES = 13,
	IOS_EFAULT = 14, IOS_EEXIST = 17, IOS_ENOTDIR = 20, IOS_EISDIR = 21, IOS_EINVAL = 22, IOS_EMFILE = 24,
	IOS_ENOTTY = 25, IOS_ENOSPC = 28, IOS_ESPIPE = 29, IOS_EROFS = 30, IOS_ERANGE = 34, IOS_EAGAIN = 35,
	IOS_ENOTSOCK = 38, IOS_ENOPROTOOPT = 42, IOS_ENOTSUP = 45, IOS_EAFNOSUPPORT = 47, IOS_ENETDOWN = 50,
	IOS_ENETUNREACH = 51, IOS_ENOTCONN = 57, IOS_ENAMETOOLONG = 63, IOS_ENOSYS = 78, IOS_EILSEQ = 92,
};

/* the calling thread's errno cell (___error) */
int *ios_errno_ptr(void);
static inline void ios_set_errno(int e) { *ios_errno_ptr() = e; }

/* nanoseconds since the port started, plus a fixed offset (mach_absolute_time
 * with the timebase 1/1) */
uint64_t ios_mach_absolute_time(void);

#endif
