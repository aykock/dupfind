/*
 * dupfind - step 1: find exact duplicate files
 *
 * How it works:
 *   1. Walk the directory tree with the getdents64 system call.
 *   2. Skip hard links (same device + inode = same file on disk).
 *   3. Group files by size. A file with a unique size has no copy.
 *   4. Hash only the files that share a size (FNV-1a, 64 bit).
 *   5. Files with the same size and the same hash are duplicates.
 *
 * Build:  make
 * Run:    ./c/dupfind <directory>
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* glibc has no wrapper for getdents64, so we define the record ourselves */
struct linux_dirent64 {
    uint64_t       d_ino;
    int64_t        d_off;
    unsigned short d_reclen;   /* length of this record */
    unsigned char  d_type;
    char           d_name[];
};

struct file {
    char    *path;
    off_t    size;
    dev_t    dev;
    ino_t    ino;
    uint64_t hash;
    int      ok;               /* 0 if we could not read the file */
};

static struct file *files;
static size_t nfiles, cap;

static void add_file(const char *path, const struct stat *st)
{
    if (nfiles == cap) {
        cap = cap ? cap * 2 : 1024;
        files = realloc(files, cap * sizeof *files);
        if (!files) { perror("realloc"); exit(1); }
    }
    files[nfiles].path = strdup(path);
    files[nfiles].size = st->st_size;
    files[nfiles].dev  = st->st_dev;
    files[nfiles].ino  = st->st_ino;
    files[nfiles].hash = 0;
    files[nfiles].ok   = 1;
    nfiles++;
}

/* ---------- Step 1: walk the directory tree ---------- */

static void walk(int dirfd, const char *path)
{
    char *buf = malloc(32768);
    long n;

    /* each getdents64 call fills buf with many directory entries */
    while ((n = syscall(SYS_getdents64, dirfd, buf, 32768)) > 0) {
        for (long off = 0; off < n; ) {
            struct linux_dirent64 *d = (struct linux_dirent64 *)(buf + off);
            off += d->d_reclen;

            if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0)
                continue;

            char child[4096];
            snprintf(child, sizeof child, "%s/%s", path, d->d_name);

            /* AT_SYMLINK_NOFOLLOW: a symlink is reported as a link, not followed */
            struct stat st;
            if (fstatat(dirfd, d->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                fprintf(stderr, "warning: cannot stat %s\n", child);
                continue;
            }

            if (S_ISDIR(st.st_mode)) {
                int fd = openat(dirfd, d->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
                if (fd < 0) {
                    fprintf(stderr, "warning: cannot open %s\n", child);
                    continue;
                }
                walk(fd, child);
                close(fd);
            } else if (S_ISREG(st.st_mode) && st.st_size > 0) {
                add_file(child, &st);
            }
            /* symlinks, devices, sockets and empty files are ignored */
        }
    }
    if (n < 0)
        fprintf(stderr, "warning: cannot read directory %s\n", path);
    free(buf);
}

/* ---------- Step 2: remove hard links ---------- */

static int cmp_inode(const void *a, const void *b)
{
    const struct file *x = a, *y = b;
    if (x->dev != y->dev) return x->dev < y->dev ? -1 : 1;
    if (x->ino != y->ino) return x->ino < y->ino ? -1 : 1;
    return 0;
}

static void remove_hard_links(void)
{
    qsort(files, nfiles, sizeof *files, cmp_inode);
    size_t kept = 0;
    for (size_t i = 0; i < nfiles; i++) {
        if (kept > 0 && cmp_inode(&files[kept - 1], &files[i]) == 0) {
            free(files[i].path);           /* same inode: not a real copy */
            continue;
        }
        files[kept++] = files[i];
    }
    nfiles = kept;
}

/* ---------- Step 4: hash a file (FNV-1a, 64 bit) ---------- */

static int hash_file(struct file *f)
{
    int fd = open(f->path, O_RDONLY);
    if (fd < 0) return -1;

    uint64_t h = 14695981039346656037ULL;      /* FNV offset basis */
    unsigned char buf[65536];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            h ^= buf[i];
            h *= 1099511628211ULL;               /* FNV prime */
        }
    }
    close(fd);
    if (n < 0) return -1;
    f->hash = h;
    return 0;
}

/* ---------- Steps 3 and 5: group by size, then by hash ---------- */

static int cmp_size(const void *a, const void *b)
{
    const struct file *x = a, *y = b;
    if (x->size != y->size) return x->size < y->size ? -1 : 1;
    return 0;
}

static int cmp_hash(const void *a, const void *b)
{
    const struct file *x = a, *y = b;
    if (x->ok != y->ok) return x->ok < y->ok ? -1 : 1;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    return 0;
}

static void human(double bytes, char *out, size_t len)
{
    const char *unit[] = { "B", "KB", "MB", "GB", "TB" };
    int u = 0;
    while (bytes >= 1024 && u < 4) { bytes /= 1024; u++; }
    snprintf(out, len, "%.1f %s", bytes, unit[u]);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <directory>\n", argv[0]);
        return 1;
    }

    int fd = open(argv[1], O_RDONLY | O_DIRECTORY);
    if (fd < 0) { perror(argv[1]); return 1; }
    walk(fd, argv[1]);
    close(fd);

    remove_hard_links();
    qsort(files, nfiles, sizeof *files, cmp_size);

    size_t groups = 0, copies = 0, hashed = 0;
    unsigned long long wasted = 0;

    /* go through runs of files that have the same size */
    for (size_t i = 0; i < nfiles; ) {
        size_t j = i;
        while (j < nfiles && files[j].size == files[i].size) j++;

        if (j - i >= 2) {                       /* only these need hashing */
            for (size_t k = i; k < j; k++) {
                hashed++;
                if (hash_file(&files[k]) != 0) {
                    fprintf(stderr, "warning: cannot read %s\n", files[k].path);
                    files[k].ok = 0;
                }
            }
            qsort(files + i, j - i, sizeof *files, cmp_hash);

            /* inside the size run, find runs with the same hash */
            for (size_t a = i; a < j; ) {
                size_t b = a;
                while (b < j && files[b].ok == files[a].ok && files[b].hash == files[a].hash) b++;
                if (files[a].ok && b - a >= 2) {
                    groups++;
                    copies += b - a - 1;
                    wasted += (unsigned long long)files[a].size * (b - a - 1);
                    for (size_t k = a; k < b; k++)
                        printf("%s\n", files[k].path);
                    printf("\n");
                }
                a = b;
            }
        }
        i = j;
    }

    char w[32];
    human((double)wasted, w, sizeof w);
    printf("Scanned %zu files, hashed %zu.\n", nfiles, hashed);
    printf("Found %zu duplicate groups, %zu extra copies, %s wasted.\n", groups, copies, w);

    for (size_t i = 0; i < nfiles; i++) free(files[i].path);
    free(files);
    return 0;
}
