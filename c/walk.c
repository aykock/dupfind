#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

struct linux_dirent64 {
    uint64_t d_ino; int64_t d_off;
    unsigned short d_reclen; unsigned char d_type; char d_name[];
};

static void walk(int dirfd, const char *path) {
    char buf[32768] __attribute__((aligned(8)));
    long n;
    while ((n = syscall(SYS_getdents64, dirfd, buf, sizeof buf)) > 0) {
        for (long off = 0; off < n;) {
            struct linux_dirent64 *d = (void *)(buf + off);
            off += d->d_reclen;
            if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..")) continue;
            if (d->d_type == DT_DIR) {
                int fd = openat(dirfd, d->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
                if (fd < 0) continue;
                char sub[4096];
                snprintf(sub, sizeof sub, "%s/%s", path, d->d_name);
                walk(fd, sub);
                close(fd);
            } else if (d->d_type == DT_REG) {
                struct stat st;
                if (fstatat(dirfd, d->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0)
                    printf("%10lld  %s/%s\n", (long long)st.st_size, path, d->d_name);
            }
        }
    }
}

int main(int argc, char **argv) {
    const char *root = argc > 1 ? argv[1] : ".";
    int fd = open(root, O_RDONLY | O_DIRECTORY);
    if (fd < 0) { perror(root); return 1; }
    walk(fd, root);
    close(fd);
    return 0;
}
