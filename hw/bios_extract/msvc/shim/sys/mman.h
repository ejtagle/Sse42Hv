/* Minimal POSIX mmap() shim for building hw/bios_extract on Windows.
 *
 * This header is NOT part of upstream bios_extract; it exists only because
 * the upstream sources under src/ target POSIX.  The extractor / decompressor
 * sources are compiled as cloned plus the committed patch series.
 */
#ifndef WIN_SYS_MMAN_H
#define WIN_SYS_MMAN_H

#include <stddef.h>

#define PROT_NONE  0
#define PROT_READ  1
#define PROT_WRITE 2

#define MAP_SHARED  1
#define MAP_PRIVATE 2

#define MAP_FAILED ((void *)-1)

void *mmap(void *addr, size_t length, int prot, int flags, int fd,
	   long long offset);
int munmap(void *addr, size_t length);

#endif
