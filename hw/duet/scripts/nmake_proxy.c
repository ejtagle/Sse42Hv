#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <process.h>

int main(int argc, char **argv)
{
    FILE *f = fopen("C:\\Users\\ejtagle\\Documents\\deepseek-harness\\default-workspace\\work\\duet\\nmake_env.txt", "w");
    if (f) {
        char **e = _environ;
        for (; e && *e; ++e) fprintf(f, "%s\n", *e);
        fclose(f);
    }
    f = fopen("C:\\Users\\ejtagle\\Documents\\deepseek-harness\\default-workspace\\work\\duet\\nmake_args.txt", "w");
    if (f) {
        int i;
        for (i = 0; i < argc; ++i) fprintf(f, "argv[%d]=%s\n", i, argv[i]);
        fclose(f);
    }
    argv[0] = "C:\\Users\\ejtagle\\Documents\\deepseek-harness\\default-workspace\\work\\duet\\msvc_x86\\nmake.exe";
    return _spawnv(_P_WAIT, argv[0], (const char * const *)argv);
}
