/* Forced-include prelude for the MSVC build of hw/bios_extract.
 *
 * The upstream sources are POSIX and call a few libc entry points MSVC does
 * not have; shim/winposix.c provides them.  This file also renames upstream's
 * main() so shim/runner.c can disable stdio buffering first: a part that fails
 * to decode must still leave its diagnostic in a redirected log.
 */
#ifndef WIN_PRELUDE_H
#define WIN_PRELUDE_H

#include <stddef.h>

void *memmem(const void *haystack, size_t haystacklen,
	     const void *needle, size_t needlelen);
char *strndup(const char *s, size_t n);
unsigned short be16toh(unsigned short x);
unsigned int be32toh(unsigned int x);

/* unistd.h replacement (see shim/unistd.h) */
int shim_open(const char *path, int flags, ...);

int bios_extract_orig_main(int argc, char **argv);
#define main bios_extract_orig_main

#endif
