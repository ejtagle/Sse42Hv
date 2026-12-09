/* Windows shim for the POSIX calls used by hw/bios_extract.
 *
 * Only file-mapping and two libc helpers are reimplemented here; every byte of
 * parsing / LH5 decompression logic stays in upstream src/*.c.
 *
 * mmap() semantics implemented:
 *   - read-only mapping (used for the input ROM): the whole file is read into
 *     a heap buffer, so the returned pointer behaves like a read-only view.
 *   - PROT_WRITE|MAP_SHARED mapping (used by MMapOutputFile): a zeroed heap
 *     buffer is returned; munmap() writes it back to the file.
 *   - allocations above SHIM_MMAP_MAX are refused (MAP_FAILED) rather than
 *     risking a multi-GB commit on a malformed ROM field.  This is the only
 *     deliberate behavioural difference from Linux mmap(), and it is why the
 *     51 MiB over-read in ami.c survived on Windows while it would fault on
 *     Linux: the heap happened to supply the bytes.
 */
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

#include "sys/mman.h"

#define SHIM_MMAP_MAX (256u * 1024u * 1024u)
#define SHIM_MAX_MAPS 64

struct shim_map {
	void *base;
	size_t len;
	int fd;
	int writable;
};

static struct shim_map maps[SHIM_MAX_MAPS];

void *mmap(void *addr, size_t length, int prot, int flags, int fd,
	   long long offset)
{
	void *base;
	int slot;

	(void)addr;
	(void)flags;
	(void)offset;

	if (length == 0 || length > SHIM_MMAP_MAX)
		return MAP_FAILED;

	for (slot = 0; slot < SHIM_MAX_MAPS; slot++)
		if (!maps[slot].base)
			break;
	if (slot == SHIM_MAX_MAPS)
		return MAP_FAILED;

	base = malloc(length);
	if (!base)
		return MAP_FAILED;

	if (prot & PROT_WRITE) {
		memset(base, 0, length);
	} else {
		long long got;
		_lseeki64(fd, 0, SEEK_SET);
		got = _read(fd, base, (unsigned int)length);
		if (got < 0) {
			free(base);
			return MAP_FAILED;
		}
		if ((size_t)got < length)
			memset((char *)base + got, 0, length - (size_t)got);
	}

	maps[slot].base = base;
	maps[slot].len = length;
	/* MMapOutputFile() closes its fd right after mmap(); keep a duplicate so
	 * the write-back in munmap() still has a live handle. */
	maps[slot].fd = (prot & PROT_WRITE) ? _dup(fd) : fd;
	maps[slot].writable = (prot & PROT_WRITE) ? 1 : 0;
	return base;
}

int munmap(void *addr, size_t length)
{
	int slot;

	for (slot = 0; slot < SHIM_MAX_MAPS; slot++) {
		if (maps[slot].base != addr)
			continue;
		if (maps[slot].writable) {
			_lseeki64(maps[slot].fd, 0, SEEK_SET);
			_write(maps[slot].fd, addr, (unsigned int)length);
			_close(maps[slot].fd);
		}
		free(maps[slot].base);
		maps[slot].base = NULL;
		maps[slot].len = 0;
		maps[slot].fd = -1;
		return 0;
	}
	return -1;
}

void *memmem(const void *haystack, size_t haystacklen,
	     const void *needle, size_t needlelen)
{
	const unsigned char *h = haystack;
	const unsigned char *n = needle;

	if (!haystack || !needle || !needlelen || haystacklen < needlelen)
		return NULL;

	while (haystacklen >= needlelen) {
		if (*h == *n && memcmp(h, n, needlelen) == 0)
			return (void *)h;
		h++;
		haystacklen--;
	}
	return NULL;
}

char *strndup(const char *s, size_t n)
{
	size_t len = 0;
	char *out;

	while (len < n && s[len])
		len++;
	out = malloc(len + 1);
	if (!out)
		return NULL;
	memcpy(out, s, len);
	out[len] = '\0';
	return out;
}

unsigned short be16toh(unsigned short x)
{
	return (unsigned short)((x >> 8) | (x << 8));
}

unsigned int be32toh(unsigned int x)
{
	return ((x & 0xFFu) << 24) | ((x & 0xFF00u) << 8) |
	       ((x >> 8) & 0xFF00u) | ((x >> 24) & 0xFFu);
}

int shim_open(const char *path, int flags, ...)
{
	va_list ap;
	int mode = 0;

	va_start(ap, flags);
	mode = va_arg(ap, int);
	va_end(ap);

	flags |= _O_BINARY;
	if (flags & _O_CREAT)
		return _open(path, flags, mode);
	return _open(path, flags);
}
