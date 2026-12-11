#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t rng_state = 88172645463325252ULL;

static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

struct buf {
    char  *data;
    size_t len, cap;
};

static void reserve(struct buf *b, size_t need)
{
    if (need <= b->cap) return;
    while (b->cap < need) b->cap = b->cap ? b->cap * 2 : 4096;
    b->data = realloc(b->data, b->cap);
    if (!b->data) { perror("realloc"); exit(1); }
}

static size_t random_line(char *out)
{
    size_t words = 3 + rnd() % 10, n = 0;
    for (size_t w = 0; w < words; w++) {
        size_t len = 2 + rnd() % 8;
        for (size_t i = 0; i < len; i++)
            out[n++] = 'a' + rnd() % 26;
        out[n++] = (w + 1 == words) ? '\n' : ' ';
    }
    return n;
}

static void make_base(struct buf *b, size_t size)
{
    char line[256];
    b->len = 0;
    while (b->len < size) {
        size_t n = random_line(line);
        reserve(b, b->len + n);
        memcpy(b->data + b->len, line, n);
        b->len += n;
    }
}

static size_t line_start(const struct buf *b)
{
    size_t pos = rnd() % b->len;
    while (pos > 0 && b->data[pos - 1] != '\n') pos--;
    return pos;
}

static size_t line_length(const struct buf *b, size_t pos)
{
    size_t end = pos;
    while (end < b->len && b->data[end] != '\n') end++;
    return end < b->len ? end - pos + 1 : end - pos;
}

static void insert_line(struct buf *b, size_t pos)
{
    char line[256];
    size_t n = random_line(line);
    reserve(b, b->len + n);
    memmove(b->data + pos + n, b->data + pos, b->len - pos);
    memcpy(b->data + pos, line, n);
    b->len += n;
}

static void delete_line(struct buf *b, size_t pos)
{
    size_t n = line_length(b, pos);
    if (n == 0 || n >= b->len) return;
    memmove(b->data + pos, b->data + pos + n, b->len - pos - n);
    b->len -= n;
}

static void edit(struct buf *b, int edits)
{
    for (int e = 0; e < edits; e++) {
        size_t pos = line_start(b);
        switch (rnd() % 3) {
        case 0: insert_line(b, pos); break;
        case 1: delete_line(b, pos); break;
        default: delete_line(b, pos); insert_line(b, pos); break;
        }
    }
}

static void write_file(const char *path, const struct buf *b)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror(path); exit(1); }
    size_t done = 0;
    while (done < b->len) {
        ssize_t n = write(fd, b->data + done, b->len - done);
        if (n < 0) { perror(path); exit(1); }
        done += n;
    }
    close(fd);
}

static void make_dir(const char *path)
{
    if (mkdir(path, 0755) != 0 && errno != EEXIST) { perror(path); exit(1); }
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <directory> <families> <size_kb> [seed]\n", argv[0]);
        fprintf(stderr, "each family: base, copy, and versions with 1, 5 and 20 edits\n");
        return 1;
    }
    const char *root = argv[1];
    int families = atoi(argv[2]);
    size_t size = (size_t)atol(argv[3]) * 1024;
    if (argc > 4) rng_state ^= strtoull(argv[4], NULL, 10) * 0x9e3779b97f4a7c15ULL;
    if (families < 1 || size == 0) { fprintf(stderr, "families and size must be positive\n"); return 1; }

    make_dir(root);

    char truth_path[4096];
    snprintf(truth_path, sizeof truth_path, "%s.truth", root);
    FILE *truth = fopen(truth_path, "w");
    if (!truth) { perror(truth_path); return 1; }

    const int variants[] = { 1, 5, 20 };
    struct buf base = { 0 }, copy = { 0 };
    char dir[4096], path[4096 + 64], bpath[4096 + 64];
    unsigned long long total = 0;
    int nfiles = 0;

    for (int f = 0; f < families; f++) {
        snprintf(dir, sizeof dir, "%s/d%03d", root, f / 100);
        make_dir(dir);

        make_base(&base, size);
        snprintf(bpath, sizeof bpath, "%s/f%05d_base.txt", dir, f);
        write_file(bpath, &base);

        snprintf(path, sizeof path, "%s/f%05d_copy.txt", dir, f);
        write_file(path, &base);
        fprintf(truth, "%s %s copy 0\n", bpath, path);
        total += 2 * base.len;
        nfiles += 2;

        for (int v = 0; v < 3; v++) {
            copy.len = 0;
            reserve(&copy, base.len);
            memcpy(copy.data, base.data, base.len);
            copy.len = base.len;
            edit(&copy, variants[v]);

            snprintf(path, sizeof path, "%s/f%05d_edit%02d.txt", dir, f, variants[v]);
            write_file(path, &copy);
            fprintf(truth, "%s %s edit %d\n", bpath, path, variants[v]);
            total += copy.len;
            nfiles++;
        }
    }
    fclose(truth);
    free(base.data);
    free(copy.data);

    printf("Created %d files (%.1f MB) in %s\n", nfiles, total / 1048576.0, root);
    printf("Known pairs written to %s\n", truth_path);
    return 0;
}
