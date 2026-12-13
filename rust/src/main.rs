// dupfind in Rust: the same tool as c/dupfind.c, with the same options and output.
// Directory walking, stat and mmap go through the libc crate, so the program makes
// the same system calls as the C version (getdents64, fstatat, openat, read, mmap).

use std::ffi::CString;
use std::fs::File;
use std::io::{self, Read, Write};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::OpenOptionsExt;
use std::process::exit;
use std::sync::Mutex;
use std::thread;

struct FileInfo {
    path: Vec<u8>,
    size: i64,
    dev: u64,
    ino: u64,
    hash: u64,
    ok: bool,
    sig: Vec<u64>,
}

fn warn(what: &str, path: &[u8]) {
    eprintln!("warning: {} {}", what, String::from_utf8_lossy(path));
}

// ---------- directory walk with raw getdents64 ----------

fn walk(dir: &OwnedFd, path: &[u8], files: &mut Vec<FileInfo>) {
    let mut buf = vec![0u8; 32768];
    let mut n;
    loop {
        // SAFETY: buf is valid for buf.len() bytes and dir is an open directory.
        n = unsafe {
            libc::syscall(libc::SYS_getdents64, dir.as_raw_fd(), buf.as_mut_ptr(), buf.len())
        };
        if n <= 0 {
            break;
        }
        let mut off = 0usize;
        while off < n as usize {
            // struct linux_dirent64: d_ino (8), d_off (8), d_reclen (2), d_type (1), d_name
            let reclen = u16::from_ne_bytes([buf[off + 16], buf[off + 17]]) as usize;
            let name_area = &buf[off + 19..off + reclen];
            let len = name_area.iter().position(|&b| b == 0).unwrap_or(name_area.len());
            let name = &name_area[..len];
            off += reclen;

            if name == b"." || name == b".." {
                continue;
            }
            let mut child = path.to_vec();
            child.push(b'/');
            child.extend_from_slice(name);

            let cname = CString::new(name).unwrap();
            let st = match fstatat(dir.as_raw_fd(), &cname) {
                Some(st) => st,
                None => {
                    warn("cannot stat", &child);
                    continue;
                }
            };

            let kind = st.st_mode & libc::S_IFMT;
            if kind == libc::S_IFDIR {
                match openat_dir(dir.as_raw_fd(), &cname) {
                    Some(sub) => walk(&sub, &child, files),
                    None => warn("cannot open", &child),
                }
            } else if kind == libc::S_IFREG && st.st_size > 0 {
                files.push(FileInfo {
                    path: child,
                    size: st.st_size,
                    dev: st.st_dev,
                    ino: st.st_ino,
                    hash: 0,
                    ok: true,
                    sig: Vec::new(),
                });
            }
        }
    }
    if n < 0 {
        warn("cannot read directory", path);
    }
}

fn fstatat(dirfd: RawFd, name: &CString) -> Option<libc::stat> {
    // SAFETY: an all-zero stat is a valid value; fstatat fills it in.
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    // SAFETY: name is NUL-terminated and st is a valid out pointer.
    let r = unsafe { libc::fstatat(dirfd, name.as_ptr(), &mut st, libc::AT_SYMLINK_NOFOLLOW) };
    if r == 0 { Some(st) } else { None }
}

fn openat_dir(dirfd: RawFd, name: &CString) -> Option<OwnedFd> {
    let flags = libc::O_RDONLY | libc::O_DIRECTORY | libc::O_NOFOLLOW | libc::O_CLOEXEC;
    // SAFETY: name is NUL-terminated.
    let fd = unsafe { libc::openat(dirfd, name.as_ptr(), flags) };
    if fd < 0 {
        return None;
    }
    // SAFETY: fd was just opened and is owned only here; OwnedFd closes it.
    Some(unsafe { OwnedFd::from_raw_fd(fd) })
}

fn remove_hard_links(files: &mut Vec<FileInfo>) {
    files.sort_unstable_by_key(|f| (f.dev, f.ino));
    files.dedup_by(|b, a| a.dev == b.dev && a.ino == b.ino);
}

// ---------- hashing: read() into a 64 KB buffer, or mmap() ----------

const FNV_START: u64 = 14695981039346656037;

fn fnv1a(mut h: u64, p: &[u8]) -> u64 {
    for &b in p {
        h ^= b as u64;
        h = h.wrapping_mul(1099511628211);
    }
    h
}

fn path_of(p: &[u8]) -> &std::path::Path {
    std::path::Path::new(std::ffi::OsStr::from_bytes(p))
}

fn hash_with_read(path: &[u8]) -> Option<u64> {
    let mut f = File::open(path_of(path)).ok()?;
    let mut buf = vec![0u8; 65536];
    let mut h = FNV_START;
    loop {
        match f.read(&mut buf) {
            Ok(0) => return Some(h),
            Ok(n) => h = fnv1a(h, &buf[..n]),
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(_) => return None,
        }
    }
}

/// A read-only memory mapping of a whole file, unmapped on drop.
struct Mapping {
    ptr: *mut libc::c_void,
    len: usize,
}

impl Mapping {
    fn open(path: &[u8], sequential: bool) -> Option<Mapping> {
        let f = File::open(path_of(path)).ok()?;
        let len = f.metadata().ok()?.len() as usize;
        if len == 0 {
            return None;
        }
        // SAFETY: f is open for reading and len is its size; the result is checked.
        let ptr = unsafe {
            libc::mmap(std::ptr::null_mut(), len, libc::PROT_READ, libc::MAP_PRIVATE, f.as_raw_fd(), 0)
        };
        if ptr == libc::MAP_FAILED {
            return None;
        }
        if sequential {
            // SAFETY: ptr and len describe the mapping made above.
            unsafe { libc::madvise(ptr, len, libc::MADV_SEQUENTIAL) };
        }
        Some(Mapping { ptr, len })
    }

    fn bytes(&self) -> &[u8] {
        // SAFETY: the mapping is len bytes long, readable, and lives as long as self.
        unsafe { std::slice::from_raw_parts(self.ptr as *const u8, self.len) }
    }
}

impl Drop for Mapping {
    fn drop(&mut self) {
        // SAFETY: ptr and len describe a mapping owned by this value.
        unsafe { libc::munmap(self.ptr, self.len) };
    }
}

fn hash_with_mmap(path: &[u8]) -> Option<u64> {
    let m = Mapping::open(path, true)?;
    Some(fnv1a(FNV_START, m.bytes()))
}

// ---------- content-defined chunking (Rabin-Karp rolling hash) ----------

const WINDOW: usize = 48;
const BASE: u64 = 257;
const MIN_CHUNK: usize = 256;
const MAX_CHUNK: usize = 16384;
const CUT_BITS: u32 = 10;
const FIXED_SIZE: usize = 1024;

#[derive(Clone, Copy)]
struct Chunk {
    off: usize,
    len: usize,
    hash: u64,
}

fn make_chunks(p: &[u8], fixed: bool) -> Vec<Chunk> {
    let mut chunks = Vec::with_capacity(64);
    let out_factor = (0..WINDOW).fold(1u64, |f, _| f.wrapping_mul(BASE));
    let n = p.len();
    let mut h = 0u64;
    let mut start = 0;
    for i in 0..n {
        h = h.wrapping_mul(BASE).wrapping_add(p[i] as u64 + 1);
        if i >= WINDOW {
            h = h.wrapping_sub((p[i - WINDOW] as u64 + 1).wrapping_mul(out_factor));
        }
        let len = i - start + 1;
        let cut = if fixed {
            len == FIXED_SIZE
        } else {
            (len >= MIN_CHUNK && h >> (64 - CUT_BITS) == 0) || len >= MAX_CHUNK
        };
        if cut || i == n - 1 {
            chunks.push(Chunk { off: start, len, hash: fnv1a(FNV_START, &p[start..start + len]) });
            start = i + 1;
        }
    }
    chunks
}

fn show_chunks(path: &[u8], fixed: bool) -> i32 {
    let Some(m) = Mapping::open(path, false) else {
        eprintln!("cannot read {}", String::from_utf8_lossy(path));
        return 1;
    };
    let c = make_chunks(m.bytes(), fixed);
    let mut out = io::BufWriter::new(io::stdout().lock());
    for ch in &c {
        writeln!(out, "{:8} {:6} {:016x}", ch.off, ch.len, ch.hash).unwrap();
    }
    writeln!(out, "{} chunks, average {:.0} bytes", c.len(), m.len as f64 / c.len() as f64).unwrap();
    0
}

// ---------- MinHash ----------

const K: usize = 128;

fn mix(mut x: u64) -> u64 {
    x ^= x >> 30;
    x = x.wrapping_mul(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x = x.wrapping_mul(0x94d049bb133111eb);
    x ^ (x >> 31)
}

fn minhash(chunks: &[Chunk]) -> Vec<u64> {
    let mut sig = vec![u64::MAX; K];
    for c in chunks {
        for (k, s) in sig.iter_mut().enumerate() {
            let v = mix(c.hash ^ ((k as u64 + 1).wrapping_mul(0x9e3779b97f4a7c15)));
            if v < *s {
                *s = v;
            }
        }
    }
    sig
}

fn estimate(a: &[u64], b: &[u64]) -> f64 {
    a.iter().zip(b).filter(|(x, y)| x == y).count() as f64 / K as f64
}

fn file_signature(path: &[u8]) -> Option<Vec<u64>> {
    let m = Mapping::open(path, false)?;
    Some(minhash(&make_chunks(m.bytes(), false)))
}

fn unique_hashes(c: &[Chunk]) -> Vec<u64> {
    let mut v: Vec<u64> = c.iter().map(|c| c.hash).collect();
    v.sort_unstable();
    v.dedup();
    v
}

fn compare_two(pa: &[u8], pb: &[u8]) -> i32 {
    let (Some(a), Some(b)) = (Mapping::open(pa, false), Mapping::open(pb, false)) else {
        let bad = if Mapping::open(pa, false).is_some() { pb } else { pa };
        eprintln!("cannot read {}", String::from_utf8_lossy(bad));
        return 1;
    };
    let mut ca = make_chunks(a.bytes(), false);
    let cb = make_chunks(b.bytes(), false);

    let (ua, ub) = (unique_hashes(&ca), unique_hashes(&cb));
    let (mut i, mut j, mut common) = (0, 0, 0usize);
    while i < ua.len() && j < ub.len() {
        if ua[i] == ub[j] {
            common += 1;
            i += 1;
            j += 1;
        } else if ua[i] < ub[j] {
            i += 1;
        } else {
            j += 1;
        }
    }
    let jaccard = common as f64 / (ua.len() + ub.len() - common) as f64;

    ca.sort_unstable_by_key(|c| c.hash);
    let shared: u64 = cb
        .iter()
        .filter(|c| ca.binary_search_by_key(&c.hash, |x| x.hash).is_ok())
        .map(|c| c.len as u64)
        .sum();

    let (siga, sigb) = (minhash(&ca), minhash(&cb));
    println!("{}: {} chunks", String::from_utf8_lossy(pa), ca.len());
    println!("{}: {} chunks", String::from_utf8_lossy(pb), cb.len());
    println!("common chunks:        {}", common);
    println!("exact similarity:     {:.1}%", jaccard * 100.0);
    println!("MinHash estimate:     {:.1}% ({} values)", estimate(&siga, &sigb) * 100.0, K);
    println!("shared bytes:         {} of {}", shared, b.len);
    0
}

// ---------- worker pool ----------

enum Work {
    Hash { mmap: bool },
    Signature,
}

enum Outcome {
    Hash(u64),
    Sig(Vec<u64>),
    Failed,
}

/// Runs the job on every path in `todo` with `nthreads` threads. Like the C version,
/// the threads take the next job index from a counter protected by a mutex.
fn run_pool(todo: &[&[u8]], nthreads: usize, work: &Work) -> Vec<Outcome> {
    let next = Mutex::new(0usize);
    let mut results: Vec<Option<Outcome>> = (0..todo.len()).map(|_| None).collect();

    let per_thread: Vec<Vec<(usize, Outcome)>> = thread::scope(|s| {
        let handles: Vec<_> = (0..nthreads)
            .map(|_| {
                s.spawn(|| {
                    let mut done = Vec::new();
                    loop {
                        let k = {
                            let mut n = next.lock().unwrap();
                            let k = *n;
                            *n += 1;
                            k
                        };
                        if k >= todo.len() {
                            break;
                        }
                        let path = todo[k];
                        let out = match work {
                            Work::Hash { mmap: false } => hash_with_read(path).map(Outcome::Hash),
                            Work::Hash { mmap: true } => hash_with_mmap(path).map(Outcome::Hash),
                            Work::Signature => file_signature(path).map(Outcome::Sig),
                        };
                        let out = out.unwrap_or_else(|| {
                            warn("cannot read", path);
                            Outcome::Failed
                        });
                        done.push((k, out));
                    }
                    done
                })
            })
            .collect();
        handles.into_iter().map(|h| h.join().unwrap()).collect()
    });

    for (k, out) in per_thread.into_iter().flatten() {
        results[k] = Some(out);
    }
    results.into_iter().map(|r| r.unwrap()).collect()
}

// ---------- similar files ----------

const BANDS: usize = 32;
const ROWS: usize = K / BANDS;

fn lsh_candidates(files: &[FileInfo]) -> Vec<(usize, usize)> {
    let mut cands = Vec::new();
    let mut entries: Vec<(u64, usize)> = Vec::with_capacity(files.len());
    for band in 0..BANDS {
        entries.clear();
        for (f, file) in files.iter().enumerate() {
            if !file.ok {
                continue;
            }
            let bytes: Vec<u8> =
                file.sig[band * ROWS..(band + 1) * ROWS].iter().flat_map(|v| v.to_ne_bytes()).collect();
            entries.push((fnv1a(FNV_START ^ band as u64, &bytes), f));
        }
        entries.sort_unstable_by_key(|e| e.0);
        let mut a = 0;
        while a < entries.len() {
            let mut b = a;
            while b < entries.len() && entries[b].0 == entries[a].0 {
                b += 1;
            }
            for x in a..b {
                for y in x + 1..b {
                    let (i, j) = (entries[x].1, entries[y].1);
                    cands.push((i.min(j), i.max(j)));
                }
            }
            a = b;
        }
    }
    cands.sort_unstable();
    cands.dedup();
    cands
}

fn all_pairs(files: &[FileInfo]) -> Vec<(usize, usize)> {
    let mut cands = Vec::new();
    for i in 0..files.len() {
        if !files[i].ok {
            continue;
        }
        for j in i + 1..files.len() {
            if files[j].ok {
                cands.push((i, j));
            }
        }
    }
    cands
}

fn find_similar(mut files: Vec<FileInfo>, nthreads: usize, threshold: f64, use_lsh: bool) -> i32 {
    let todo: Vec<&[u8]> = files.iter().map(|f| f.path.as_slice()).collect();
    let results = run_pool(&todo, nthreads, &Work::Signature);
    for (f, r) in files.iter_mut().zip(results) {
        match r {
            Outcome::Sig(s) => f.sig = s,
            _ => f.ok = false,
        }
    }

    let cands = if use_lsh { lsh_candidates(&files) } else { all_pairs(&files) };
    let mut pairs: Vec<(f64, usize, usize)> = cands
        .iter()
        .map(|&(i, j)| (estimate(&files[i].sig, &files[j].sig) * 100.0, i, j))
        .filter(|p| p.0 >= threshold)
        .collect();
    pairs.sort_by(|a, b| b.0.partial_cmp(&a.0).unwrap());

    let mut out = io::BufWriter::new(io::stdout().lock());
    for &(s, i, j) in &pairs {
        write!(out, "{:5.1}%  ", s).unwrap();
        out.write_all(&files[i].path).unwrap();
        out.write_all(b"  ").unwrap();
        out.write_all(&files[j].path).unwrap();
        out.write_all(b"\n").unwrap();
    }
    let n = files.len() as f64;
    writeln!(
        out,
        "{}: compared {} of {:.0} possible pairs ({} files), {} pairs at least {:.0}% similar.",
        if use_lsh { "LSH" } else { "All pairs" },
        cands.len(),
        n * (n - 1.0) / 2.0,
        files.len(),
        pairs.len(),
        threshold
    )
    .unwrap();
    0
}

// ---------- exact duplicates ----------

fn human(mut bytes: f64) -> String {
    let unit = ["B", "KB", "MB", "GB", "TB"];
    let mut u = 0;
    while bytes >= 1024.0 && u < 4 {
        bytes /= 1024.0;
        u += 1;
    }
    format!("{:.1} {}", bytes, unit[u])
}

fn find_exact(mut files: Vec<FileInfo>, nthreads: usize, use_mmap: bool) -> i32 {
    files.sort_unstable_by_key(|f| f.size);

    // Only files that share their size with another file need to be read.
    let mut todo_idx = Vec::new();
    let mut i = 0;
    while i < files.len() {
        let mut j = i;
        while j < files.len() && files[j].size == files[i].size {
            j += 1;
        }
        if j - i >= 2 {
            todo_idx.extend(i..j);
        }
        i = j;
    }

    let todo: Vec<&[u8]> = todo_idx.iter().map(|&k| files[k].path.as_slice()).collect();
    let results = run_pool(&todo, nthreads, &Work::Hash { mmap: use_mmap });
    for (&k, r) in todo_idx.iter().zip(results) {
        match r {
            Outcome::Hash(h) => files[k].hash = h,
            _ => files[k].ok = false,
        }
    }

    let (mut groups, mut copies, mut wasted) = (0usize, 0usize, 0u64);
    let mut out = io::BufWriter::new(io::stdout().lock());
    let mut i = 0;
    while i < files.len() {
        let mut j = i;
        while j < files.len() && files[j].size == files[i].size {
            j += 1;
        }
        if j - i >= 2 {
            files[i..j].sort_unstable_by_key(|f| (f.ok, f.hash));
            let mut a = i;
            while a < j {
                let mut b = a;
                while b < j && files[b].ok == files[a].ok && files[b].hash == files[a].hash {
                    b += 1;
                }
                if files[a].ok && b - a >= 2 {
                    groups += 1;
                    copies += b - a - 1;
                    wasted += files[a].size as u64 * (b - a - 1) as u64;
                    for f in &files[a..b] {
                        out.write_all(&f.path).unwrap();
                        out.write_all(b"\n").unwrap();
                    }
                    out.write_all(b"\n").unwrap();
                }
                a = b;
            }
        }
        i = j;
    }
    writeln!(out, "Scanned {} files, hashed {}.", files.len(), todo_idx.len()).unwrap();
    writeln!(out, "Found {} duplicate groups, {} extra copies, {} wasted.", groups, copies, human(wasted as f64))
        .unwrap();
    0
}

// ---------- command line ----------

fn usage(prog: &str) -> ! {
    eprintln!(
        "usage: {p} [-m read|mmap] [-t threads] <directory>\n       \
         {p} -s <percent> [-a] [-t threads] <directory>   find similar files (-a: compare all pairs, no LSH)\n       \
         {p} -C <file> [-f]          show the chunks of one file\n       \
         {p} -S <file1> <file2>      compare two files",
        p = prog
    );
    exit(1);
}

fn main() {
    let args: Vec<Vec<u8>> = std::env::args_os().map(|a| a.as_bytes().to_vec()).collect();
    let prog = String::from_utf8_lossy(&args[0]).into_owned();

    let (mut use_mmap, mut nthreads, mut fixed, mut compare, mut use_lsh) = (false, 1i64, false, false, true);
    let (mut sim_mode, mut threshold) = (false, 0.0f64);
    let mut chunk_path: Option<Vec<u8>> = None;
    let mut rest: Vec<Vec<u8>> = Vec::new();

    // Options with a value accept "-t 4" and "-t4", like getopt.
    let mut k = 1;
    while k < args.len() {
        let a = &args[k];
        if a.len() < 2 || a[0] != b'-' {
            rest.push(a.clone());
            k += 1;
            continue;
        }
        let opt = a[1];
        let mut value = || -> String {
            if a.len() > 2 {
                String::from_utf8_lossy(&a[2..]).into_owned()
            } else {
                k += 1;
                match args.get(k) {
                    Some(v) => String::from_utf8_lossy(v).into_owned(),
                    None => usage(&prog),
                }
            }
        };
        match opt {
            b'm' => match value().as_str() {
                "read" => use_mmap = false,
                "mmap" => use_mmap = true,
                _ => usage(&prog),
            },
            b't' => nthreads = value().trim().parse().unwrap_or(0),
            b'C' => chunk_path = Some(value().into_bytes()),
            b's' => {
                sim_mode = true;
                threshold = value().trim().parse().unwrap_or(0.0);
            }
            b'f' => fixed = true,
            b'S' => compare = true,
            b'a' => use_lsh = false,
            _ => usage(&prog),
        }
        k += 1;
    }

    if let Some(p) = chunk_path {
        exit(show_chunks(&p, fixed));
    }
    if compare {
        if rest.len() != 2 {
            usage(&prog);
        }
        exit(compare_two(&rest[0], &rest[1]));
    }
    if !(1..=64).contains(&nthreads) {
        eprintln!("threads must be between 1 and 64");
        exit(1);
    }
    if rest.len() != 1 {
        usage(&prog);
    }
    let root = &rest[0];

    let dir = match std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECTORY)
        .open(path_of(root))
    {
        Ok(f) => OwnedFd::from(f),
        Err(e) => {
            // Print the error like perror() does, without Rust's "(os error N)" suffix.
            let msg = e.to_string();
            let msg = msg.split(" (os error").next().unwrap_or(&msg);
            eprintln!("{}: {}", String::from_utf8_lossy(root), msg);
            exit(1);
        }
    };
    let mut files = Vec::new();
    walk(&dir, root, &mut files);
    drop(dir);

    remove_hard_links(&mut files);

    let code = if sim_mode {
        find_similar(files, nthreads as usize, threshold, use_lsh)
    } else {
        find_exact(files, nthreads as usize, use_mmap)
    };
    exit(code);
}
