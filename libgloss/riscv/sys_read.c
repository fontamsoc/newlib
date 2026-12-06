// SPDX-License-Identifier: GPL-2.0-only
// 20250907 (c) William Fonkou Tambe

#include <sys/types.h>
#include <errno.h>

#include "_os_params.h"

__attribute__((weak)) int _stdin_echo = 0; // Set non-null for echoing.
static char __getchar (void) {
	char c = *(volatile char *)SERIAL0_ADDR;
	if (_stdin_echo) {
		*(volatile char *)SERIAL0_ADDR = c;
		if (c == '\r')
			*(volatile char *)SERIAL0_ADDR = '\n';
	}
	return c;
}

static ssize_t __read_stdin (int fd, void *ptr, size_t len) {
	if (!len)
		return 0;
	*(char *)ptr = __getchar();
	return 1;
}

// The descriptor fd is read by the function _read_fdtbl[fd], which _read()
// calls as itself, with fd, ptr and len, len being possibly null; it returns
// the count of bytes read, else -1 with errno set. A descriptor which is
// negative, not below _read_fdtblcnt, or whose function is null, fails with
// EBADF. The table, which is weak, is replaced by defining _read_fdtbl and
// _read_fdtblcnt, or extended at run time, ie: by a filesystem adding the
// descriptors of its files after those of the console.
typedef ssize_t (*_read_fdtbl_fn_t) (int fd, void *ptr, size_t len);
__attribute__((weak)) _read_fdtbl_fn_t *_read_fdtbl =
	(_read_fdtbl_fn_t[]){__read_stdin};
__attribute__((weak)) int _read_fdtblcnt = 1;

// Read from a file.
__attribute__((weak)) ssize_t _read (int fd, void *ptr, size_t len) {
	_read_fdtbl_fn_t fn;
	if (fd < 0 || fd >= _read_fdtblcnt || !(fn = _read_fdtbl[fd])) {
		errno = EBADF;
		return -1;
	}
	return fn(fd, ptr, len);
}
