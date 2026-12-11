#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

struct linux_dirent64 {
    uint64_t       d_ino;
    int64_t        d_off;
    unsigned short d_reclen;
    unsigned char  d_type;
    char           d_name[];
};

struct file {
    char    *path;
    off_t    size;
    dev_t    dev;
    ino_t    ino;
    uint64_t hash;
    int      ok;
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

static void walk(int dirfd, const char *path)
{
    char *buf = malloc(32768);
    long n;

    while ((n = syscall(SYS_getdents64, dirfd, buf, 32768)) > 0) {
        for (long off = 0; off < n; ) {
            struct linux_dirent64 *d = (struct linux_dirent64 *)(buf + off);
            off += d->d_reclen;

            if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0)
                continue;

            char child[4096];
            snprintf(child, sizeof child, "%s/%s", path, d->d_name);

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

        }
    }
    if (n < 0)
        fprintf(stderr, "warning: cannot read directory %s\n", path);
    free(buf);
}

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
            free(files[i].path);
            continue;
        }
        files[kept++] = files[i];
    }
    nfiles = kept;
}

#define FNV_START 14695981039346656037ULL

static uint64_t fnv1a(uint64_t h, const unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static int hash_with_read(struct file *f)
{
    int fd = open(f->path, O_RDONLY);
    if (fd < 0) return -1;

    uint64_t h = FNV_START;
    unsigned char buf[65536];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0)
        h = fnv1a(h, buf, n);
    close(fd);
    if (n < 0) return -1;
    f->hash = h;
    return 0;
}

static int hash_with_mmap(struct file *f)
{
    int fd = open(f->path, O_RDONLY);
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size == 0) { close(fd); return -1; }

    unsigned char *p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;

    madvise(p, st.st_size, MADV_SEQUENTIAL);
    f->hash = fnv1a(FNV_START, p, st.st_size);
    munmap(p, st.st_size);
    return 0;
}

static int use_mmap = 0;

static int hash_file(struct file *f)
{
    return use_mmap ? hash_with_mmap(f) : hash_with_read(f);
}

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

#define WINDOW     48
#define BASE       257ULL
#define MIN_CHUNK  256
#define MAX_CHUNK  16384
#define CUT_BITS   10
#define FIXED_SIZE 1024

struct chunk {
    size_t   off;
    size_t   len;
    uint64_t hash;
};

static int fixed_chunks = 0;

static size_t make_chunks(const unsigned char *p, size_t n, struct chunk **out)
{
    size_t cap = 64, count = 0;
    struct chunk *c = malloc(cap * sizeof *c);

    uint64_t out_factor = 1;
    for (int i = 0; i < WINDOW; i++)
        out_factor *= BASE;

    uint64_t h = 0;
    size_t start = 0;
    for (size_t i = 0; i < n; i++) {
        h = h * BASE + p[i] + 1;
        if (i >= WINDOW)
            h -= (p[i - WINDOW] + 1) * out_factor;

        size_t len = i - start + 1;
        int cut;
        if (fixed_chunks)
            cut = (len == FIXED_SIZE);
        else
            cut = (len >= MIN_CHUNK && (h >> (64 - CUT_BITS)) == 0) || len >= MAX_CHUNK;

        if (cut || i == n - 1) {
            if (count == cap) {
                cap *= 2;
                c = realloc(c, cap * sizeof *c);
            }
            c[count].off  = start;
            c[count].len  = len;
            c[count].hash = fnv1a(FNV_START, p + start, len);
            count++;
            start = i + 1;
        }
    }
    *out = c;
    return count;
}

static unsigned char *map_file(const char *path, size_t *size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size == 0) { close(fd); return NULL; }
    unsigned char *p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    *size = st.st_size;
    return p;
}

static int show_chunks(const char *path)
{
    size_t size;
    unsigned char *p = map_file(path, &size);
    if (!p) { fprintf(stderr, "cannot read %s\n", path); return 1; }

    struct chunk *c;
    size_t n = make_chunks(p, size, &c);
    for (size_t i = 0; i < n; i++)
        printf("%8zu %6zu %016llx\n", c[i].off, c[i].len, (unsigned long long)c[i].hash);
    printf("%zu chunks, average %.0f bytes\n", n, (double)size / n);

    free(c);
    munmap(p, size);
    return 0;
}

static struct file **todo;
static size_t ntodo;
static size_t next_job;
static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;

static void *worker(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&job_lock);
        size_t k = next_job++;
        pthread_mutex_unlock(&job_lock);

        if (k >= ntodo) break;
        struct file *f = todo[k];
        if (hash_file(f) != 0) {
            fprintf(stderr, "warning: cannot read %s\n", f->path);
            f->ok = 0;
        }
    }
    return NULL;
}

static void hash_all(int nthreads)
{
    pthread_t tid[64];
    next_job = 0;
    for (int t = 0; t < nthreads; t++)
        pthread_create(&tid[t], NULL, worker, NULL);
    for (int t = 0; t < nthreads; t++)
        pthread_join(tid[t], NULL);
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
    const char *usage =
        "usage: %s [-m read|mmap] [-t threads] <directory>\n"
        "       %s -C <file> [-f]   show the chunks of one file\n";
    int nthreads = 1;
    const char *chunk_path = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "m:t:C:f")) != -1) {
        if (opt == 'm' && strcmp(optarg, "read") == 0)      use_mmap = 0;
        else if (opt == 'm' && strcmp(optarg, "mmap") == 0) use_mmap = 1;
        else if (opt == 't') nthreads = atoi(optarg);
        else if (opt == 'C') chunk_path = optarg;
        else if (opt == 'f') fixed_chunks = 1;
        else { fprintf(stderr, usage, argv[0], argv[0]); return 1; }
    }
    if (chunk_path)
        return show_chunks(chunk_path);
    if (nthreads < 1 || nthreads > 64) {
        fprintf(stderr, "threads must be between 1 and 64\n");
        return 1;
    }
    if (optind != argc - 1) {
        fprintf(stderr, usage, argv[0], argv[0]);
        return 1;
    }
    const char *root = argv[optind];

    int fd = open(root, O_RDONLY | O_DIRECTORY);
    if (fd < 0) { perror(root); return 1; }
    walk(fd, root);
    close(fd);

    remove_hard_links();
    qsort(files, nfiles, sizeof *files, cmp_size);

    todo = malloc((nfiles + 1) * sizeof *todo);
    for (size_t i = 0; i < nfiles; ) {
        size_t j = i;
        while (j < nfiles && files[j].size == files[i].size) j++;
        if (j - i >= 2)
            for (size_t k = i; k < j; k++)
                todo[ntodo++] = &files[k];
        i = j;
    }

    hash_all(nthreads);

    size_t groups = 0, copies = 0;
    unsigned long long wasted = 0;

    for (size_t i = 0; i < nfiles; ) {
        size_t j = i;
        while (j < nfiles && files[j].size == files[i].size) j++;

        if (j - i >= 2) {
            qsort(files + i, j - i, sizeof *files, cmp_hash);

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
    printf("Scanned %zu files, hashed %zu.\n", nfiles, ntodo);
    printf("Found %zu duplicate groups, %zu extra copies, %s wasted.\n", groups, copies, w);

    for (size_t i = 0; i < nfiles; i++) free(files[i].path);
    free(todo);
    free(files);
    return 0;
}
