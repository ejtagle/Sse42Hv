/* Minimal POSIX unistd/fcntl shim for building hw/bios_extract on Windows.
 * Not part of upstream; see shim/sys/mman.h for why this directory exists.
 */
#ifndef WIN_UNISTD_H
#define WIN_UNISTD_H

#include <io.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>

#ifndef O_BINARY
#define O_BINARY 0x8000
#endif

/* ROM images are binary; plain _open() would open them in text mode and lose
 * bytes at 0x1A / 0x0D 0x0A.  Force binary mode on every open. */
int shim_open(const char *path, int flags, ...);
#define open  shim_open
#define close _close
#define read  _read
#define write _write
#define lseek _lseeki64

#ifndef S_IRUSR
#define S_IRUSR _S_IREAD
#endif
#ifndef S_IWUSR
#define S_IWUSR _S_IWRITE
#endif

#endif
