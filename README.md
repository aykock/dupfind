# dupfind

CS350 Operating Systems project, Özyeğin University, Fall 2026.

Arda Sadıkoğlu, Aykoç Kadir Kardeş, Ata Toygar Arı

dupfind is a Linux command written in C that finds duplicate and near-duplicate files in a directory tree and shows how much disk space they waste. It uses Linux system calls directly (`getdents64`, `fstatat`, `mmap`, `io_uring`) and runs the hashing work on several threads with pthreads.

## Building

Needs Linux, gcc and make. `-m uring` also needs liburing (`sudo apt install liburing-dev`). Without it the program still builds, but this option is not available.

```bash
make
```

This builds three programs:

- `c/dupfind`: the tool itself
- `c/walk`: the first prototype (directory walk with `getdents64`)
- `tests/gen`: the test data generator

## Rust version

`rust/` holds a second implementation of the same tool in Rust, written to compare the two languages. It finds the same files as the C version and has the same options, except `-p` and `-m uring`, which exist only in C. It makes the same system calls through the `libc` crate (`getdents64`, `fstatat`, `openat`, `mmap`); file reading with `read()` uses Rust's standard library, which calls the same system call.

Needs Rust 1.85 or newer (`curl https://sh.rustup.rs -sSf | sh`).

```bash
make rust                                     # or: cd rust && cargo build --release
./rust/target/release/dupfind -t 4 ~/Documents
```

The unsafe code is limited to 9 `unsafe` blocks, each with a `SAFETY` comment: the raw `getdents64`, `fstatat` and `openat` calls, and creating, reading and removing a memory mapping. The rest, including the thread pool, is safe Rust.

## Usage

```
./c/dupfind [-m read|mmap|uring] [-p] [-t threads] <directory>   find exact duplicates
./c/dupfind -s <percent> [-a] [-t threads] <directory>     find similar files
./c/dupfind -S <file1> <file2>                             compare two files
./c/dupfind -C <file> [-f]                                 show the chunks of a file
```

| Option | Meaning |
|---|---|
| `-m read` | read files with `read()` into a 64 KB buffer (default) |
| `-m mmap` | map files into memory with `mmap()` |
| `-m uring` | read files with `io_uring`, up to 8 blocks of 64 KB in one system call |
| `-p` | compare the first 4 KB of files with the same size before hashing them completely |
| `-t N` | use N worker threads (1 to 64, default 1) |
| `-s P` | report pairs of files that are at least P% similar |
| `-a` | with `-s`: compare all pairs instead of using LSH |
| `-S a b` | show the exact similarity, the MinHash estimate and the shared bytes of two files |
| `-C f` | print the chunks of a file (offset, length, hash) |
| `-f` | with `-C`: use fixed 1 KB blocks instead of content-defined chunks |

Examples:

```bash
./c/dupfind -p -t 4 ~/Documents
./c/dupfind -s 70 -t 4 ~/projects
./c/dupfind -S report_v1.txt report_v2.txt
```

## How it works

Exact duplicates:

1. Walk the directory tree with `getdents64` and get each file's size and inode with `fstatat`. Symbolic links are not followed and empty files are skipped.
2. Remove hard links (same device and inode), since they are the same file on disk.
3. Group files by size. A file with a unique size cannot have a copy, so it is never read.
4. With `-p`, hash the first 4 KB of each remaining file and drop the files that do not match any other.
5. Hash the remaining files with FNV-1a (64 bit), in parallel on a pthreads worker pool.
6. Files with the same size and hash are reported as duplicates.

Similar files:

1. Split each file into chunks with a Rabin-Karp rolling hash over a 48-byte window. A chunk ends when the top 10 bits of the hash are zero (about 1 KB on average, 256 B minimum, 16 KB maximum). Because the cut points depend on the content, an insertion only changes the chunks around it.
2. Build a MinHash signature of 128 values from the set of chunk hashes. The fraction of equal values in two signatures estimates the Jaccard similarity of the two files.
3. Use LSH (32 bands of 4 values) to find candidate pairs, so that not every pair of files has to be compared.

## Tests

```bash
./tests/make_test_dir.sh /tmp/dtest     # small folder with copies, a hard link, a symlink and empty files
./c/dupfind /tmp/dtest

./tests/chunk_demo.sh                   # content-defined chunks vs fixed blocks
./tests/sim_demo.sh                     # files with different kinds of edits
./c/dupfind -s 50 /tmp/simdemo

./tests/gen /tmp/g 200 64 1             # 200 families x 5 files, 64 KB each, seed 1
```

`tests/gen` writes `/tmp/g.truth`, the list of pairs that really belong together. Each family has a base file, an exact copy, and versions with 1, 5 and 20 line edits.

## Benchmarks

Run from the repository root. Needs hyperfine, gnuplot, fdupes, rdfind, jdupes and ssdeep.

```bash
./bench/accuracy.sh /tmp/g 50   # recall and precision of dupfind and ssdeep
./bench/speed.sh                # all timing experiments (about 10 minutes, asks for sudo once)
./bench/extra.sh                # -p and io_uring (about 1 minute, asks for sudo once)
./bench/plot.sh                 # draws the graphs into results/
./bench/rust_vs_c.sh            # C vs Rust: speed, thread scaling, peak memory, lines of code, unsafe blocks
```

Results on our VM (Ubuntu, kernel 7.0, 4 vCPUs, 8 GB RAM, VMware Workstation):

| Experiment | Result |
|---|---|
| Exact duplicates, 2,000 files, 250 MB | dupfind (4 threads) 75 ms, jdupes 51 ms, rdfind 97 ms, fdupes 196 ms |
| Same test with `-p` (4 threads) | dupfind 37 ms, jdupes 52 ms |
| Threads 1 → 4 | 3.35x faster (exact), 3.17x faster (similarity) |
| `read` / `mmap` / `io_uring`, warm cache | 263 / 281 / 260 ms |
| `read` / `mmap` / `io_uring`, cold cache (files on disk) | 645 / 687 / 677 ms |
| C vs Rust, 4 threads | 73 ms vs 74 ms (exact), 207 ms vs 207 ms (similarity) |
| LSH vs all pairs, 20,000 files | 0.34 s vs 11.2 s |
| Recall with 1 / 5 / 20 edits | dupfind 100% / 100% / 65.5%, ssdeep 100% / 100% / 59% |

Graphs are in `results/` and screenshots in `docs/figures/`.

## Known limitations

- Hashing uses FNV-1a one byte at a time, which is slow. With 1 thread jdupes is faster, even when dupfind uses `-p`.
- Similarity is measured in chunks of about 1 KB, so small edits spread over the whole file (for example, a change in every 10th line) give a low score even when few bytes changed.
- Compressed files (JPEG, MP4, ZIP) are only found as exact duplicates, since a small edit changes most of their bytes.
- LSH is tuned for pairs above about 50% similarity and can miss pairs below that.
- Hardware performance counters are not available in our VM, so profiling uses software events.
