#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    unsetenv("LD_LIBRARY_PATH");

    const char *sd = getenv("Y1_EMU_SDCARD");
    if (!sd || !sd[0])
        sd = "/mnt/sdcard";

    char ld_path[256], compat_path[256], lib_dir[256], bin_path[256];
    snprintf(ld_path, sizeof(ld_path), "%s/.applet/browser/lib/ld-linux-armhf.so.3", sd);
    snprintf(compat_path, sizeof(compat_path), "%s/.applet/browser/lib/liby1_compat.so", sd);
    snprintf(lib_dir, sizeof(lib_dir), "%s/.applet/browser/lib", sd);
    snprintf(bin_path, sizeof(bin_path), "%s/.applet/browser/browser", sd);

    char *args[64];
    int n = 0;
    args[n++] = ld_path;
    args[n++] = "--preload";
    args[n++] = compat_path;
    args[n++] = "--library-path";
    args[n++] = lib_dir;
    args[n++] = bin_path;
    for (int i = 1; i < argc && n < 63; i++)
        args[n++] = argv[i];
    args[n] = NULL;

    execv(args[0], args);
    return 127;
}
