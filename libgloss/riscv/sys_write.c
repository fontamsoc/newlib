// SPDX-License-Identifier: GPL-2.0-only
// 20250907 (c) William Fonkou Tambe

#include <sys/types.h>
#include <errno.h>

#include "_os_params.h"

static void __printstrn (const char *s, size_t sz) {
	for (; sz > 0; --sz, ++s)
		*(volatile char *)SERIAL0_ADDR = *s;
}

static ssize_t __write_stdout (int fd, const void *ptr, size_t len) {
	__printstrn((const char *)ptr, len);
	return len;
}

// The descriptor fd is written by the function _write_fdtbl[fd], which
// _write() calls as itself, with fd, ptr and len, len being possibly null;
// it returns the count of bytes written, else -1 with errno set. A
// descriptor which is negative, not below _write_fdtblcnt, or whose function
// is null, fails with EBADF. The table, which is weak, is replaced by
// defining _write_fdtbl and _write_fdtblcnt, or extended at run time, ie: by
// a filesystem adding the descriptors of its files after those of the
// console.
typedef ssize_t (*_write_fdtbl_fn_t) (int fd, const void *ptr, size_t len);
__attribute__((weak)) _write_fdtbl_fn_t *_write_fdtbl =
	(_write_fdtbl_fn_t[]){0, __write_stdout, __write_stdout};
__attribute__((weak)) int _write_fdtblcnt = 3;

// Write to a file.
__attribute__((weak)) ssize_t _write (int fd, const void *ptr, size_t len) {
	_write_fdtbl_fn_t fn;
	if (fd < 0 || fd >= _write_fdtblcnt || !(fn = _write_fdtbl[fd])) {
		errno = EBADF;
		return -1;
	}
	return fn(fd, ptr, len);
}
