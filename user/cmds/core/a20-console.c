/*
 * a20-console — choose the console policy for this image.
 *
 * Development RAMFS images deliberately carry /etc/a20/console-dev and keep
 * the historic single-user root shell for automated gates.  Production
 * images omit that marker, so the same inittab starts the authenticated
 * a20-login path.  The marker is root-owned and lives on the rootfs; a
 * non-root user cannot create it.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    struct stat marker;
    if (lstat("/etc/a20/console-dev", &marker) == 0 &&
        S_ISREG(marker.st_mode) && marker.st_uid == 0 && !(marker.st_mode & 0022)) {
        execl("/bin/sh", "-sh", NULL);
        fprintf(stderr, "a20-console: cannot exec /bin/sh: %s\n",
                strerror(errno));
        return 1;
    }
    execl("/bin/a20-login", "a20-login", NULL);
    fprintf(stderr, "a20-console: cannot exec /bin/a20-login: %s\n",
            strerror(errno));
    return 1;
}
