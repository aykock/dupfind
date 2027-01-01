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
#ifdef USE_URING
#include <liburing.h>
#endif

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
    uint64_t *sig;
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
    files[nfiles].sig  = NULL;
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

#define PREFIX 4096

static int hash_prefix(struct file *f)
{
    int fd = open(f->path, O_RDONLY);
    if (fd < 0) return -1;

    unsigned char buf[PREFIX];
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    if (n < 0) return -1;
    f->hash = fnv1a(FNV_START, buf, n);
    return 0;
}

enum { M_READ, M_MMAP, M_URING };

static int method = M_READ;
static int prefix_mode = 0;

#ifdef USE_URING
#define BLOCK 65536
#define DEPTH 8

static __thread struct io_uring ring;
static __thread unsigned char *ring_buf;

static void ring_start(void)
{
    int err = io_uring_queue_init(DEPTH, &ring, 0);
    if (err < 0) {
        fprintf(stderr, "io_uring: %s\n", strerror(-err));
        exit(1);
    }
    ring_buf = malloc(DEPTH * BLOCK);
}

static void ring_stop(void)
{
    io_uring_queue_exit(&ring);
    free(ring_buf);
}

static int hash_with_uring(struct file *f)
{
    int fd = open(f->path, O_RDONLY);
    if (fd < 0) return -1;

    uint64_t h = FNV_START;
    off_t off = 0;
    while (off < f->size) {
        off_t start = off;
        int n = 0;
        while (n < DEPTH && off < f->size) {
            size_t len = f->size - off < BLOCK ? f->size - off : BLOCK;
            struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
            io_uring_prep_read(sqe, fd, ring_buf + n * BLOCK, len, off);
            io_uring_sqe_set_data64(sqe, len);
            off += len;
            n++;
        }
        io_uring_submit_and_wait(&ring, n);

        int bad = 0;
        for (int i = 0; i < n; i++) {
            struct io_uring_cqe *cqe;
            if (io_uring_wait_cqe(&ring, &cqe) < 0) { close(fd); return -1; }
            if (cqe->res < 0 || (uint64_t)cqe->res != io_uring_cqe_get_data64(cqe)) bad = 1;
            io_uring_cqe_seen(&ring, cqe);
        }
        if (bad) { close(fd); return hash_with_read(f); }

        h = fnv1a(h, ring_buf, off - start);
    }
    close(fd);
    f->hash = h;
    return 0;
}
#endif

static int hash_file(struct file *f)
{
    if (prefix_mode) return hash_prefix(f);
#ifdef USE_URING
    if (method == M_URING) return hash_with_uring(f);
#endif
    return method == M_MMAP ? hash_with_mmap(f) : hash_with_read(f);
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

#define K 128

static uint64_t mix(uint64_t x)
{
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

static void minhash(const struct chunk *c, size_t n, uint64_t *sig)
{
    for (int k = 0; k < K; k++)
        sig[k] = UINT64_MAX;
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < K; k++) {
            uint64_t v = mix(c[i].hash ^ ((k + 1) * 0x9e3779b97f4a7c15ULL));
            if (v < sig[k]) sig[k] = v;
        }
}

static double estimate(const uint64_t *a, const uint64_t *b)
{
    int same = 0;
    for (int k = 0; k < K; k++)
        if (a[k] == b[k]) same++;
    return (double)same / K;
}

static int file_signature(struct file *f)
{
    size_t size;
    unsigned char *p = map_file(f->path, &size);
    if (!p) return -1;
    struct chunk *c;
    size_t n = make_chunks(p, size, &c);
    f->sig = malloc(K * sizeof *f->sig);
    minhash(c, n, f->sig);
    free(c);
    munmap(p, size);
    return 0;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int cmp_chunk_hash(const void *a, const void *b)
{
    return cmp_u64(&((const struct chunk *)a)->hash, &((const struct chunk *)b)->hash);
}

static size_t unique_hashes(struct chunk *c, size_t n, uint64_t *out)
{
    for (size_t i = 0; i < n; i++) out[i] = c[i].hash;
    qsort(out, n, sizeof *out, cmp_u64);
    size_t u = 0;
    for (size_t i = 0; i < n; i++)
        if (u == 0 || out[u - 1] != out[i]) out[u++] = out[i];
    return u;
}

static int compare_two(const char *pa, const char *pb)
{
    size_t sa, sb;
    unsigned char *a = map_file(pa, &sa), *b = map_file(pb, &sb);
    if (!a || !b) { fprintf(stderr, "cannot read %s\n", a ? pb : pa); return 1; }

    struct chunk *ca, *cb;
    size_t na = make_chunks(a, sa, &ca), nb = make_chunks(b, sb, &cb);

    uint64_t *ua = malloc(na * sizeof *ua), *ub = malloc(nb * sizeof *ub);
    size_t una = unique_hashes(ca, na, ua), unb = unique_hashes(cb, nb, ub);
    size_t common = 0;
    for (size_t i = 0, j = 0; i < una && j < unb; ) {
        if (ua[i] == ub[j]) { common++; i++; j++; }
        else if (ua[i] < ub[j]) i++;
        else j++;
    }
    double jaccard = (double)common / (una + unb - common);

    qsort(ca, na, sizeof *ca, cmp_chunk_hash);
    unsigned long long shared = 0;
    for (size_t i = 0; i < nb; i++)
        if (bsearch(&cb[i], ca, na, sizeof *ca, cmp_chunk_hash))
            shared += cb[i].len;

    uint64_t siga[K], sigb[K];
    minhash(ca, na, siga);
    minhash(cb, nb, sigb);

    printf("%s: %zu chunks\n", pa, na);
    printf("%s: %zu chunks\n", pb, nb);
    printf("common chunks:        %zu\n", common);
    printf("exact similarity:     %.1f%%\n", jaccard * 100);
    printf("MinHash estimate:     %.1f%% (%d values)\n", estimate(siga, sigb) * 100, K);
    printf("shared bytes:         %llu of %zu\n", shared, sb);

    free(ca); free(cb); free(ua); free(ub);
    munmap(a, sa); munmap(b, sb);
    return 0;
}

static int sim_mode = 0;

static struct file **todo;
static size_t ntodo;
static size_t next_job;
static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;

static void *worker(void *arg)
{
    (void)arg;
#ifdef USE_URING
    if (method == M_URING) ring_start();
#endif
    for (;;) {
        pthread_mutex_lock(&job_lock);
        size_t k = next_job++;
        pthread_mutex_unlock(&job_lock);

        if (k >= ntodo) break;
        struct file *f = todo[k];
        int err = sim_mode ? file_signature(f) : hash_file(f);
        if (err != 0) {
            fprintf(stderr, "warning: cannot read %s\n", f->path);
            f->ok = 0;
        }
    }
#ifdef USE_URING
    if (method == M_URING) ring_stop();
#endif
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

struct pair {
    double sim;
    struct file *a, *b;
};

static int cmp_pair(const void *x, const void *y)
{
    double a = ((const struct pair *)x)->sim, b = ((const struct pair *)y)->sim;
    return a < b ? 1 : a > b ? -1 : 0;
}

#define BANDS 32
#define ROWS  (K / BANDS)

static int use_lsh = 1;

struct entry {
    uint64_t key;
    size_t   file;
};

struct cand {
    size_t i, j;
};

static int cmp_entry(const void *x, const void *y)
{
    return cmp_u64(&((const struct entry *)x)->key, &((const struct entry *)y)->key);
}

static int cmp_cand(const void *x, const void *y)
{
    const struct cand *a = x, *b = y;
    if (a->i != b->i) return a->i < b->i ? -1 : 1;
    if (a->j != b->j) return a->j < b->j ? -1 : 1;
    return 0;
}

static size_t lsh_candidates(struct cand **out)
{
    size_t cap = 64, n = 0;
    struct cand *c = malloc(cap * sizeof *c);
    struct entry *e = malloc((nfiles + 1) * sizeof *e);

    for (int band = 0; band < BANDS; band++) {
        size_t ne = 0;
        for (size_t f = 0; f < nfiles; f++) {
            if (!files[f].ok) continue;
            uint64_t key = fnv1a(FNV_START ^ band, (const unsigned char *)(files[f].sig + band * ROWS),
                                 ROWS * sizeof(uint64_t));
            e[ne++] = (struct entry){ key, f };
        }
        qsort(e, ne, sizeof *e, cmp_entry);

        for (size_t a = 0; a < ne; ) {
            size_t b = a;
            while (b < ne && e[b].key == e[a].key) b++;
            for (size_t x = a; x < b; x++)
                for (size_t y = x + 1; y < b; y++) {
                    if (n == cap) { cap *= 2; c = realloc(c, cap * sizeof *c); }
                    size_t i = e[x].file, j = e[y].file;
                    c[n++] = (struct cand){ i < j ? i : j, i < j ? j : i };
                }
            a = b;
        }
    }

    qsort(c, n, sizeof *c, cmp_cand);
    size_t u = 0;
    for (size_t k = 0; k < n; k++)
        if (u == 0 || cmp_cand(&c[u - 1], &c[k]) != 0) c[u++] = c[k];

    free(e);
    *out = c;
    return u;
}

static size_t all_pairs(struct cand **out)
{
    size_t cap = 64, n = 0;
    struct cand *c = malloc(cap * sizeof *c);
    for (size_t i = 0; i < nfiles; i++) {
        if (!files[i].ok) continue;
        for (size_t j = i + 1; j < nfiles; j++) {
            if (!files[j].ok) continue;
            if (n == cap) { cap *= 2; c = realloc(c, cap * sizeof *c); }
            c[n++] = (struct cand){ i, j };
        }
    }
    *out = c;
    return n;
}

static int find_similar(int nthreads, double threshold)
{
    todo = malloc((nfiles + 1) * sizeof *todo);
    for (size_t i = 0; i < nfiles; i++)
        todo[ntodo++] = &files[i];
    hash_all(nthreads);

    struct cand *c;
    size_t nc = use_lsh ? lsh_candidates(&c) : all_pairs(&c);

    size_t npairs = 0;
    struct pair *pairs = malloc((nc + 1) * sizeof *pairs);
    for (size_t k = 0; k < nc; k++) {
        struct file *a = &files[c[k].i], *b = &files[c[k].j];
        double s = estimate(a->sig, b->sig) * 100;
        if (s >= threshold)
            pairs[npairs++] = (struct pair){ s, a, b };
    }

    qsort(pairs, npairs, sizeof *pairs, cmp_pair);
    for (size_t i = 0; i < npairs; i++)
        printf("%5.1f%%  %s  %s\n", pairs[i].sim, pairs[i].a->path, pairs[i].b->path);

    double total = (double)nfiles * (nfiles - 1) / 2;
    printf("%s: compared %zu of %.0f possible pairs (%zu files), %zu pairs at least %.0f%% similar.\n",
           use_lsh ? "LSH" : "All pairs", nc, total, nfiles, npairs, threshold);

    for (size_t i = 0; i < nfiles; i++) { free(files[i].sig); free(files[i].path); }
    free(c);
    free(pairs);
    free(todo);
    free(files);
    return 0;
}

static void filter_by_prefix(int nthreads)
{
    prefix_mode = 1;
    hash_all(nthreads);
    prefix_mode = 0;

    ntodo = 0;
    for (size_t i = 0; i < nfiles; ) {
        size_t j = i;
        while (j < nfiles && files[j].size == files[i].size) j++;
        if (j - i >= 2) {
            qsort(files + i, j - i, sizeof *files, cmp_hash);
            for (size_t a = i; a < j; ) {
                size_t b = a;
                while (b < j && files[b].ok == files[a].ok && files[b].hash == files[a].hash) b++;
                for (size_t k = a; k < b; k++) {
                    if (files[k].ok && b - a >= 2) todo[ntodo++] = &files[k];
                    else files[k].ok = 0;
                }
                a = b;
            }
        }
        i = j;
    }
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
        "usage: %s [-m read|mmap|uring] [-p] [-t threads] <directory>   (-p: compare first 4 KB before hashing)\n"
        "       %s -s <percent> [-a] [-t threads] <directory>   find similar files (-a: compare all pairs, no LSH)\n"
        "       %s -C <file> [-f]          show the chunks of one file\n"
        "       %s -S <file1> <file2>      compare two files\n";
    int nthreads = 1;
    const char *chunk_path = NULL;
    int compare = 0;
    int use_prefix = 0;
    double threshold = 0;
    int opt;
    while ((opt = getopt(argc, argv, "m:t:C:fSs:ap")) != -1) {
        if (opt == 'm' && strcmp(optarg, "read") == 0)      method = M_READ;
        else if (opt == 'm' && strcmp(optarg, "mmap") == 0) method = M_MMAP;
#ifdef USE_URING
        else if (opt == 'm' && strcmp(optarg, "uring") == 0) method = M_URING;
#endif
        else if (opt == 'p') use_prefix = 1;
        else if (opt == 't') nthreads = atoi(optarg);
        else if (opt == 'C') chunk_path = optarg;
        else if (opt == 'f') fixed_chunks = 1;
        else if (opt == 'S') compare = 1;
        else if (opt == 'a') use_lsh = 0;
        else if (opt == 's') { sim_mode = 1; threshold = atof(optarg); }
        else { fprintf(stderr, usage, argv[0], argv[0], argv[0], argv[0]); return 1; }
    }
    if (chunk_path)
        return show_chunks(chunk_path);
    if (compare) {
        if (optind != argc - 2) { fprintf(stderr, usage, argv[0], argv[0], argv[0], argv[0]); return 1; }
        return compare_two(argv[optind], argv[optind + 1]);
    }
    if (nthreads < 1 || nthreads > 64) {
        fprintf(stderr, "threads must be between 1 and 64\n");
        return 1;
    }
    if (optind != argc - 1) {
        fprintf(stderr, usage, argv[0], argv[0], argv[0], argv[0]);
        return 1;
    }
    const char *root = argv[optind];

    int fd = open(root, O_RDONLY | O_DIRECTORY);
    if (fd < 0) { perror(root); return 1; }
    walk(fd, root);
    close(fd);

    remove_hard_links();

    if (sim_mode)
        return find_similar(nthreads, threshold);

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

    if (use_prefix)
        filter_by_prefix(nthreads);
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
