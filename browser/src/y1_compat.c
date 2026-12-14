/*
 * liby1_compat.so - Linux 3.4.5 compatibility shim for Buildroot glibc 2.38 + Mesa 24
 *
 * Linux 3.4.5 lacks memfd_create() (added in 3.17). Mesa 24's os_create_anonymous_file()
 * calls glibc's memfd_create() directly when HAVE_MEMFD_CREATE is set, returning -1/ENOSYS
 * and causing dri2_wl_swrast_put_image2() to memcpy() to NULL (SIGSEGV).
 *
 * This preload intercepts memfd_create() and falls back to an unlinked anonymous file
 * in /dev/shm (tmpfs) when the kernel returns ENOSYS.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

int memfd_create(const char *name, unsigned int flags)
{
    (void)name;
#ifdef __NR_memfd_create
    int fd = (int)syscall(__NR_memfd_create, name ? name : "y1", flags);
    if (fd >= 0 || errno != ENOSYS)
        return fd;
#endif
    mkdir("/dev/shm", 01777);
    char tmpl[] = "/dev/shm/y1-memfd-XXXXXX";
    int oflags = (flags & 1u /* MFD_CLOEXEC */) ? O_CLOEXEC : 0;
    int fd2 = mkostemp(tmpl, oflags);
    if (fd2 < 0) {
        char tmpl2[] = "/tmp/y1-memfd-XXXXXX";
        fd2 = mkostemp(tmpl2, oflags);
        if (fd2 >= 0)
            unlink(tmpl2);
        return fd2;
    }
    unlink(tmpl);
    return fd2;
}
