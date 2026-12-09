/* Wrapper entry point for the MSVC build.
 *
 * Upstream bios_extract writes its report with printf(); a redirected stdout
 * is block-buffered and would lose the report if a later part dereferenced a
 * bad size and killed the process.  This wrapper only disables stdio
 * buffering and then calls the upstream main(), which the build renames to
 * bios_extract_orig_main via /FI prelude.h.
 */
#include <stdio.h>

int bios_extract_orig_main(int argc, char **argv);

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	return bios_extract_orig_main(argc, argv);
}
