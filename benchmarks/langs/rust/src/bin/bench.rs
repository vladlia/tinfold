// Cross-language CPU benchmark suite — Rust implementation.
// Usage: bench_rs <bench_name> <fixtures_dir>
use bumpalo::Bump;
use flate2::read::GzDecoder;
use p256::ecdsa::{signature::Verifier, DerSignature, VerifyingKey};
use rsa::{pkcs1v15, BigUint, RsaPublicKey};
use rustc_hash::FxHashMap;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256, Sha512};
use std::collections::HashMap;
use std::fmt::Write as FmtWrite;
use std::fs;
use std::hint::black_box;
use std::io::Read;
use std::path::Path;
use std::time::Instant;
use url::Url;

const FNV_OFFSET: u64 = 0xcbf29ce484222325;
const FNV_PRIME: u64 = 0x100000001b3;

#[inline]
fn fnv_byte(h: u64, b: u8) -> u64 {
    (h ^ (b as u64)).wrapping_mul(FNV_PRIME)
}

#[inline]
fn fnv_bytes(mut h: u64, data: &[u8]) -> u64 {
    for &b in data {
        h = (h ^ (b as u64)).wrapping_mul(FNV_PRIME);
    }
    h
}

#[inline]
fn fnv_u64(mut h: u64, v: u64) -> u64 {
    for b in v.to_le_bytes() {
        h = fnv_byte(h, b);
    }
    h
}

#[inline]
fn xorshift64(mut x: u64) -> u64 {
    x ^= x << 13;
    x ^= x >> 7;
    x ^ (x << 17)
}

fn read_fixture(dir: &str, name: &str) -> Vec<u8> {
    fs::read(Path::new(dir).join(name)).expect("failed to read fixture")
}

fn print_result(name: &str, elapsed_ns: u128, iters: usize, work_units: usize, unit: &str, cs: &str) {
    println!(
        "RESULT bench={} elapsed_ns={} iters={} work_units={} unit={} checksum={}",
        name, elapsed_ns, iters, work_units, unit, cs
    );
}

fn to_hex(bytes: &[u8]) -> String {
    let mut s = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        let _ = write!(&mut s, "{:02x}", b);
    }
    s
}

// --- 1.1 JSON ---

#[derive(Deserialize, Serialize)]
struct ApiItem<'a> {
    id: i64,
    name: &'a str,
    active: bool,
    score: f64,
    #[serde(borrow)]
    tags: Vec<&'a str>,
}

#[derive(Deserialize, Serialize)]
struct ApiDoc<'a> {
    version: i64,
    count: i64,
    #[serde(borrow)]
    items: Vec<ApiItem<'a>>,
}

#[derive(Deserialize, Serialize)]
struct Point4 {
    x: f64,
    y: f64,
    z: f64,
    w: f64,
}

fn hash_api_dom(root: &serde_json::Value) -> u64 {
    let mut h = FNV_OFFSET;
    if let Some(v) = root.get("version").and_then(|v| v.as_i64()) {
        h = fnv_u64(h, v as u64);
    }
    if let Some(items) = root.get("items").and_then(|v| v.as_array()) {
        h = fnv_u64(h, items.len() as u64);
        for item in items {
            if let Some(id) = item.get("id").and_then(|v| v.as_i64()) {
                h = fnv_u64(h, id as u64);
            }
            if let Some(s) = item.get("name").and_then(|v| v.as_str()) {
                h = fnv_bytes(h, s.as_bytes());
            }
            if let Some(b) = item.get("active").and_then(|v| v.as_bool()) {
                h = fnv_byte(h, if b { 1 } else { 0 });
            }
            if let Some(f) = item.get("score").and_then(|v| v.as_f64()) {
                h = fnv_u64(h, f.to_bits());
            }
            if let Some(tags) = item.get("tags").and_then(|v| v.as_array()) {
                for t in tags {
                    if let Some(ts) = t.as_str() {
                        h = fnv_bytes(h, ts.as_bytes());
                    }
                }
            }
        }
    }
    h
}

fn hash_api_typed(doc: &ApiDoc<'_>) -> u64 {
    let mut h = FNV_OFFSET;
    h = fnv_u64(h, doc.version as u64);
    h = fnv_u64(h, doc.items.len() as u64);
    for item in &doc.items {
        h = fnv_u64(h, item.id as u64);
        h = fnv_bytes(h, item.name.as_bytes());
        h = fnv_byte(h, if item.active { 1 } else { 0 });
        h = fnv_u64(h, item.score.to_bits());
        for t in &item.tags {
            h = fnv_bytes(h, t.as_bytes());
        }
    }
    h
}

fn bench_json_dom(dir: &str) {
    let raw = read_fixture(dir, "api.json");
    let (warmup, iters) = (5, 60);
    let mut last_h = 0u64;
    for _ in 0..warmup {
        let v: serde_json::Value = serde_json::from_slice(black_box(&raw)).unwrap();
        last_h = hash_api_dom(&v);
    }
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        let v: serde_json::Value = serde_json::from_slice(black_box(&raw)).unwrap();
        last_h = hash_api_dom(&v);
        acc ^= last_h;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("json_dom", dt, iters, raw.len(), "bytes", &(last_h ^ acc).to_string());
}

fn bench_json_typed(dir: &str) {
    let raw = read_fixture(dir, "api.json");
    let (warmup, iters) = (5, 60);
    let mut out = Vec::with_capacity(raw.len() + 1024);
    let mut last_h = 0u64;
    for _ in 0..warmup {
        let doc: ApiDoc = serde_json::from_slice(black_box(&raw)).unwrap();
        last_h = hash_api_typed(&doc);
        out.clear();
        serde_json::to_writer(&mut out, &doc).unwrap();
        assert!(out.len() >= 1000);
    }
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        let doc: ApiDoc = serde_json::from_slice(black_box(&raw)).unwrap();
        last_h = hash_api_typed(&doc);
        out.clear();
        serde_json::to_writer(&mut out, &doc).unwrap();
        acc ^= last_h;
    }
    let dt = t0.elapsed().as_nanos();
    // Verify serialized JSON round-trips to identical structural hash (outside timing)
    let rt: ApiDoc = serde_json::from_slice(&out).unwrap();
    assert_eq!(hash_api_typed(&rt), last_h, "json_typed roundtrip mismatch");
    print_result("json_typed", dt, iters, raw.len(), "bytes", &(last_h ^ acc).to_string());
}

fn bench_json_floats(dir: &str) {
    let raw = read_fixture(dir, "floats.json");
    let (warmup, iters) = (3, 40);
    let mut last_h = 0u64;
    for _ in 0..warmup {
        let pts: Vec<Point4> = serde_json::from_slice(black_box(&raw)).unwrap();
        let mut h = 0u64;
        for p in &pts {
            h ^= p.x.to_bits() ^ p.y.to_bits() ^ p.z.to_bits() ^ p.w.to_bits();
        }
        last_h = h ^ (pts.len() as u64);
    }
    let t0 = Instant::now();
    for _ in 0..iters {
        let pts: Vec<Point4> = serde_json::from_slice(black_box(&raw)).unwrap();
        let mut h = 0u64;
        for p in &pts {
            h ^= p.x.to_bits() ^ p.y.to_bits() ^ p.z.to_bits() ^ p.w.to_bits();
        }
        last_h = h ^ (pts.len() as u64);
    }
    let dt = t0.elapsed().as_nanos();
    print_result("json_floats", dt, iters, raw.len(), "bytes", &last_h.to_string());
}

fn bench_json_strings(dir: &str) {
    let raw = read_fixture(dir, "strings.json");
    let (warmup, iters) = (3, 40);
    let mut last_h = 0u64;
    for _ in 0..warmup {
        let arr: Vec<String> = serde_json::from_slice(black_box(&raw)).unwrap();
        let mut h = FNV_OFFSET;
        for s in &arr {
            h = fnv_bytes(h, s.as_bytes());
        }
        last_h = h;
    }
    let t0 = Instant::now();
    for _ in 0..iters {
        let arr: Vec<String> = serde_json::from_slice(black_box(&raw)).unwrap();
        let mut h = FNV_OFFSET;
        for s in &arr {
            h = fnv_bytes(h, s.as_bytes());
        }
        last_h = h;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("json_strings", dt, iters, raw.len(), "bytes", &last_h.to_string());
}

// --- 1.2 Sort ---

fn fill_sort_input(n: usize, kind: usize) -> Vec<u64> {
    let mut dst = vec![0u64; n];
    if kind == 0 {
        let mut s = 0x123456789abcdef0u64;
        for x in &mut dst {
            s = xorshift64(s);
            *x = s;
        }
    } else if kind == 1 {
        for (i, x) in dst.iter_mut().enumerate() {
            *x = i as u64;
        }
        let mut s = 0xfeedfacecafebeefu64;
        for _ in 0..(n / 100) {
            s = xorshift64(s);
            let a = (s as usize) % n;
            s = xorshift64(s);
            let b = (s as usize) % n;
            dst.swap(a, b);
        }
    } else {
        let mut s = 0x0123456789abcdefu64;
        for x in &mut dst {
            s = xorshift64(s);
            *x = s & 15;
        }
    }
    dst
}

fn verify_sorted(data: &[u64]) -> u64 {
    let mut acc = 0u64;
    for (i, &v) in data.iter().enumerate() {
        if i > 0 && v < data[i - 1] {
            panic!("sort verification failed");
        }
        acc = acc.rotate_left(1) ^ v;
    }
    acc
}

fn bench_sort(name: &str, kind: usize) {
    let n = 4_000_000;
    let orig = fill_sort_input(n, kind);
    let mut work = orig.clone();
    work.sort_unstable();
    black_box(verify_sorted(&work));

    let iters = 3;
    let mut total_ns = 0u128;
    let mut cs = 0u64;
    for _ in 0..iters {
        work.copy_from_slice(&orig);
        let t0 = Instant::now();
        work.sort_unstable();
        total_ns += t0.elapsed().as_nanos();
        cs = verify_sorted(&work);
    }
    print_result(name, total_ns, iters, n, "items", &cs.to_string());
}

// --- 1.3 HashMap ---

fn bench_map_u64(use_fx: bool) {
    let (n, iters) = (2_000_000usize, 3usize);
    let run_once = || -> u64 {
        if use_fx {
            let mut m: FxHashMap<u64, u64> = FxHashMap::default();
            let mut s = 0x9e3779b97f4a7c15u64;
            for i in 0..n {
                s = xorshift64(s);
                m.insert(s & 0x7ffff, i as u64);
            }
            let mut sum = 0u64;
            s = 0x9e3779b97f4a7c15u64;
            for _ in 0..n {
                s = xorshift64(s);
                if let Some(&v) = m.get(&(s & 0x7ffff)) {
                    sum = sum.wrapping_add(v);
                }
            }
            sum ^ (m.len() as u64).wrapping_mul(0x9e3779b97f4a7c15)
        } else {
            let mut m: HashMap<u64, u64> = HashMap::new();
            let mut s = 0x9e3779b97f4a7c15u64;
            for i in 0..n {
                s = xorshift64(s);
                m.insert(s & 0x7ffff, i as u64);
            }
            let mut sum = 0u64;
            s = 0x9e3779b97f4a7c15u64;
            for _ in 0..n {
                s = xorshift64(s);
                if let Some(&v) = m.get(&(s & 0x7ffff)) {
                    sum = sum.wrapping_add(v);
                }
            }
            sum ^ (m.len() as u64).wrapping_mul(0x9e3779b97f4a7c15)
        }
    };
    black_box(run_once());
    let mut cs = 0u64;
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        cs = black_box(run_once());
        acc ^= cs;
    }
    let dt = t0.elapsed().as_nanos();
    let name = if use_fx { "map_u64_fx" } else { "map_u64" };
    print_result(name, dt, iters, n * 2, "ops", &(if iters & 1 == 1 { acc } else { cs ^ acc }).to_string());
}

fn bench_map_str(use_fx: bool) {
    let (n, key_len, iters) = (200_000usize, 24usize, 5usize);
    let mut key_buf = vec![0u8; n * key_len];
    let hex = b"0123456789abcdef";
    let mut s = 0x1122334455667788u64;
    for i in 0..n {
        s = xorshift64(s);
        let p = &mut key_buf[i * key_len..(i + 1) * key_len];
        p[0..4].copy_from_slice(b"key_");
        for j in 0..16 {
            p[4 + j] = hex[((s >> ((15 - j) * 4)) & 15) as usize];
        }
        p[20] = b'_';
        p[21] = hex[(i >> 8) & 15];
        p[22] = hex[(i >> 4) & 15];
        p[23] = hex[i & 15];
    }
    let run_once = || -> u64 {
        if use_fx {
            let mut m: FxHashMap<&[u8], u64> = FxHashMap::default();
            for i in 0..n {
                m.insert(&key_buf[i * key_len..(i + 1) * key_len], i as u64);
            }
            let mut sum = 0u64;
            for i in 0..n {
                if let Some(&v) = m.get(&key_buf[i * key_len..(i + 1) * key_len]) {
                    sum = sum.wrapping_add(v);
                }
            }
            sum ^ (m.len() as u64).wrapping_mul(0x9e3779b97f4a7c15)
        } else {
            let mut m: HashMap<&[u8], u64> = HashMap::new();
            for i in 0..n {
                m.insert(&key_buf[i * key_len..(i + 1) * key_len], i as u64);
            }
            let mut sum = 0u64;
            for i in 0..n {
                if let Some(&v) = m.get(&key_buf[i * key_len..(i + 1) * key_len]) {
                    sum = sum.wrapping_add(v);
                }
            }
            sum ^ (m.len() as u64).wrapping_mul(0x9e3779b97f4a7c15)
        }
    };
    black_box(run_once());
    let mut cs = 0u64;
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        cs = black_box(run_once());
        acc ^= cs;
    }
    let dt = t0.elapsed().as_nanos();
    let name = if use_fx { "map_str_fx" } else { "map_str" };
    print_result(name, dt, iters, n * 2, "ops", &(if iters & 1 == 1 { acc } else { cs ^ acc }).to_string());
}

// --- 1.4 Strings, UTF-8, Float parse, Int format ---

fn count_matches(text: &str, needle: &str) -> u64 {
    let mut pos = 0usize;
    let mut count = 0u64;
    let mut offset_sum = 0u64;
    while pos < text.len() {
        if let Some(found) = text[pos..].find(needle) {
            let abs = pos + found;
            count += 1;
            offset_sum = offset_sum.wrapping_add(abs as u64);
            pos = abs + needle.len();
        } else {
            break;
        }
    }
    offset_sum ^ (count << 32)
}

fn bench_str_search(dir: &str) {
    let raw = read_fixture(dir, "text_4m.txt");
    let text = std::str::from_utf8(&raw).unwrap();
    let needle = "TINFOLD_MARK";
    let (warmup, iters) = (2, 30);
    let mut cs = 0u64;
    for _ in 0..warmup {
        cs = count_matches(black_box(text), needle);
    }
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        cs = black_box(count_matches(black_box(text), needle));
        acc ^= cs;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("str_search", dt, iters, raw.len(), "bytes", &(if iters & 1 == 1 { acc } else { cs ^ acc }).to_string());
}

fn bench_utf8_validate(dir: &str) {
    let raw = read_fixture(dir, "text_4m.txt");
    let (warmup, iters) = (2, 50);
    for _ in 0..warmup {
        black_box(std::str::from_utf8(black_box(&raw)).is_ok());
    }
    let mut valid = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        if std::str::from_utf8(black_box(&raw)).is_ok() {
            valid += raw.len() as u64;
        }
    }
    let dt = t0.elapsed().as_nanos();
    print_result("utf8_validate", dt, iters, raw.len(), "bytes", &valid.to_string());
}

fn bench_float_parse(dir: &str) {
    let raw = read_fixture(dir, "floats_200k.txt");
    let text = std::str::from_utf8(&raw).unwrap();
    let lines: Vec<&str> = text.lines().filter(|l| !l.is_empty()).collect();
    let n = lines.len();
    let iters = 5;
    let mut cs;
    // warmup
    {
        let mut h = 0u64;
        for &l in &lines {
            let f: f64 = l.parse().unwrap();
            h ^= f.to_bits();
        }
        black_box(h);
    }
    cs = 0u64;
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        let mut h = 0u64;
        for &l in &lines {
            let f: f64 = black_box(l).parse().unwrap();
            h ^= f.to_bits();
        }
        cs = black_box(h);
        acc ^= cs;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("float_parse", dt, iters, n, "ops", &(if iters & 1 == 1 { acc } else { cs ^ acc }).to_string());
}

fn bench_fmt_ints() {
    let (n, iters) = (500_000usize, 5usize);
    let mut out = String::with_capacity(n * 22);
    let mut cs;
    // warmup
    {
        out.clear();
        let mut s = 0xabcdef0123456789u64;
        for _ in 0..n {
            s = xorshift64(s);
            let _ = writeln!(&mut out, "{}", s);
        }
        black_box(fnv_bytes(FNV_OFFSET, out.as_bytes()));
    }
    cs = 0u64;
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        out.clear();
        let mut s = black_box(0xabcdef0123456789u64);
        for _ in 0..n {
            s = xorshift64(s);
            let _ = writeln!(&mut out, "{}", s);
        }
        cs = black_box(fnv_bytes(FNV_OFFSET, black_box(out.as_bytes())));
        acc ^= cs;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("fmt_ints", dt, iters, n, "ops", &(if iters & 1 == 1 { acc } else { cs ^ acc }).to_string());
}

// --- 1.5 Arena & Packed Bitset ---

#[derive(Clone, Copy)]
#[allow(dead_code)]
struct Node32 {
    val: u64,
    left: i32,
    right: i32,
    pad0: u64,
    pad1: u64,
}

fn bench_arena_graph() {
    let (n, iters) = (200_000usize, 15usize);
    let mut bump = Bump::new();
    let run_once = |bump: &mut Bump| -> u64 {
        bump.reset();
        let nodes = bump.alloc_slice_fill_with(n, |i| Node32 {
            val: (i * 3 + 1) as u64,
            left: if 2 * i + 1 < n { (2 * i + 1) as i32 } else { -1 },
            right: if 2 * i + 2 < n { (2 * i + 2) as i32 } else { -1 },
            pad0: i as u64,
            pad1: 0,
        });
        let mut sum = 0u64;
        for nd in nodes.iter() {
            sum = sum.wrapping_add(nd.val);
            if nd.left >= 0 {
                sum = sum.wrapping_add(nodes[nd.left as usize].val);
            }
            if nd.right >= 0 {
                sum = sum.wrapping_add(nodes[nd.right as usize].val);
            }
        }
        sum
    };
    black_box(run_once(&mut bump));
    let mut cs = 0u64;
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        cs = black_box(run_once(&mut bump));
        acc ^= cs;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("arena_graph", dt, iters, n, "items", &(if iters & 1 == 1 { acc } else { cs ^ acc }).to_string());
}

fn sieve_bitset(n: usize) -> u64 {
    let words = (n + 64) / 64;
    let mut bits = vec![0u64; words];
    let mut p = 2usize;
    while p * p <= n {
        if (bits[p >> 6] & (1u64 << (p & 63))) == 0 {
            let mut m = p * p;
            while m <= n {
                bits[m >> 6] |= 1u64 << (m & 63);
                m += p;
            }
        }
        p += 1;
    }
    let mut count = 0u64;
    for i in 2..=n {
        if (bits[i >> 6] & (1u64 << (i & 63))) == 0 {
            count += 1;
        }
    }
    count
}

fn bench_bitset_sieve() {
    let (n, iters) = (50_000_000usize, 3usize);
    black_box(sieve_bitset(n));
    let mut cs = 0u64;
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        cs = black_box(sieve_bitset(black_box(n)));
        acc ^= cs;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("bitset_sieve", dt, iters, n, "items", &(if iters & 1 == 1 { acc } else { cs ^ acc }).to_string());
}

// --- 2.1 SHA-256 & SHA-512 ---

fn bench_sha256_bulk() {
    let (n, iters) = (64 * 1024 * 1024usize, 5usize);
    let mut buf = vec![0u8; n];
    for (i, b) in buf.iter_mut().enumerate() {
        *b = ((i * 31 + 17) & 0xff) as u8;
    }
    black_box(Sha256::digest(&buf));
    let mut d = [0u8; 32];
    let t0 = Instant::now();
    for _ in 0..iters {
        let res = Sha256::digest(&buf);
        d.copy_from_slice(&res);
        buf[0] ^= d[0];
    }
    let dt = t0.elapsed().as_nanos();
    print_result("sha256_bulk", dt, iters, n, "bytes", &to_hex(&d));
}

fn bench_sha256_small() {
    let (n, iters) = (200_000usize, 3usize);
    let mut msg = [0u8; 64];
    for i in 0..64 {
        msg[i] = i as u8;
    }
    {
        let mut tmp = msg;
        for _ in 0..1000 {
            let d = Sha256::digest(&tmp);
            tmp[..32].copy_from_slice(&d);
        }
        black_box(tmp);
    }
    let mut last = [0u8; 32];
    let t0 = Instant::now();
    for _ in 0..iters {
        let mut tmp = msg;
        for _ in 0..n {
            let d = Sha256::digest(&tmp);
            last.copy_from_slice(&d);
            tmp[..32].copy_from_slice(&last);
        }
    }
    let dt = t0.elapsed().as_nanos();
    print_result("sha256_small", dt, iters, n, "ops", &to_hex(&last));
}

fn bench_sha512_bulk() {
    let (n, iters) = (64 * 1024 * 1024usize, 5usize);
    let mut buf = vec![0u8; n];
    for (i, b) in buf.iter_mut().enumerate() {
        *b = ((i * 31 + 17) & 0xff) as u8;
    }
    black_box(Sha512::digest(&buf));
    let mut d = [0u8; 64];
    let t0 = Instant::now();
    for _ in 0..iters {
        let res = Sha512::digest(&buf);
        d.copy_from_slice(&res);
        buf[0] ^= d[0];
    }
    let dt = t0.elapsed().as_nanos();
    print_result("sha512_bulk", dt, iters, n, "bytes", &to_hex(&d));
}

// --- 2.2 Crypto Verify ---

fn rd_u32(data: &[u8], pos: &mut usize) -> usize {
    let v = u32::from_le_bytes(data[*pos..*pos + 4].try_into().unwrap()) as usize;
    *pos += 4;
    v
}

fn rd_blob<'a>(data: &'a [u8], pos: &mut usize) -> &'a [u8] {
    let len = rd_u32(data, pos);
    let s = &data[*pos..*pos + len];
    *pos += len;
    s
}

fn bench_crypto_verify(dir: &str, do_rsa: bool) {
    let raw = read_fixture(dir, "crypto_vectors.bin");
    let mut pos = 0usize;
    let ec_point = rd_blob(&raw, &mut pos);
    let _ec_spki = rd_blob(&raw, &mut pos);
    let ec_count = rd_u32(&raw, &mut pos);
    let mut ec_cases = Vec::with_capacity(ec_count);
    for _ in 0..ec_count {
        let m = rd_blob(&raw, &mut pos);
        let d = rd_blob(&raw, &mut pos);
        let _r = rd_blob(&raw, &mut pos);
        ec_cases.push((m, d));
    }
    let rsa_n = rd_blob(&raw, &mut pos);
    let rsa_e = rd_blob(&raw, &mut pos);
    let _rsa_spki = rd_blob(&raw, &mut pos);
    let rsa_count = rd_u32(&raw, &mut pos);
    let mut rsa_cases = Vec::with_capacity(rsa_count);
    for _ in 0..rsa_count {
        let m = rd_blob(&raw, &mut pos);
        let s = rd_blob(&raw, &mut pos);
        rsa_cases.push((m, s));
    }

    if !do_rsa {
        let vk = VerifyingKey::from_sec1_bytes(ec_point).expect("invalid P-256 key");
        let mut bad = ec_cases[0].1.to_vec();
        let last = bad.len() - 1;
        bad[last] ^= 1;
        if let Ok(sig) = DerSignature::from_bytes(&bad) {
            assert!(vk.verify(ec_cases[0].0, &sig).is_err(), "negative check failed");
        }
        for i in 0..50 {
            let (m, d) = ec_cases[i % ec_count];
            let sig = DerSignature::from_bytes(d).unwrap();
            vk.verify(m, &sig).expect("warmup failed");
        }
        let iters = 1000usize;
        let mut ok = 0u64;
        let t0 = Instant::now();
        for i in 0..iters {
            let (m, d) = ec_cases[i % ec_count];
            if let Ok(sig) = DerSignature::from_bytes(black_box(d)) {
                if vk.verify(black_box(m), &sig).is_ok() {
                    ok += 1;
                }
            }
        }
        let dt = t0.elapsed().as_nanos();
        print_result("ecdsa_p256", dt, 1, iters, "ops", &ok.to_string());
    } else {
        let pk = RsaPublicKey::new(BigUint::from_bytes_be(rsa_n), BigUint::from_bytes_be(rsa_e))
            .expect("invalid RSA key");
        let vk = pkcs1v15::VerifyingKey::<Sha256>::new(pk);
        let mut bad = rsa_cases[0].1.to_vec();
        let last = bad.len() - 1;
        bad[last] ^= 1;
        let bad_sig = pkcs1v15::Signature::try_from(bad.as_slice()).unwrap();
        assert!(vk.verify(rsa_cases[0].0, &bad_sig).is_err(), "negative check failed");
        for i in 0..50 {
            let (m, s) = rsa_cases[i % rsa_count];
            let sig = pkcs1v15::Signature::try_from(s).unwrap();
            vk.verify(m, &sig).expect("warmup failed");
        }
        let iters = 2000usize;
        let mut ok = 0u64;
        let t0 = Instant::now();
        for i in 0..iters {
            let (m, s) = rsa_cases[i % rsa_count];
            let sig = pkcs1v15::Signature::try_from(black_box(s)).unwrap();
            if vk.verify(black_box(m), &sig).is_ok() {
                ok += 1;
            }
        }
        let dt = t0.elapsed().as_nanos();
        print_result("rsa2048", dt, 1, iters, "ops", &ok.to_string());
    }
}

// --- 3.1 URL Parse ---

fn bench_url_parse(dir: &str) {
    let raw = read_fixture(dir, "urls_500k.txt");
    let text = std::str::from_utf8(&raw).unwrap();
    let lines: Vec<&str> = text.lines().filter(|l| !l.is_empty()).collect();
    let n = lines.len();
    let iters = 5;
    let mut cs;
    // warmup
    {
        let mut h = FNV_OFFSET;
        for &l in &lines {
            let u = Url::parse(l).unwrap();
            let sid: u8 = if u.scheme() == "https" { 2 } else { 1 };
            let port = u.port_or_known_default().unwrap_or(80) as u64;
            h = fnv_byte(h, sid);
            h = fnv_u64(h, port);
            if let Some(host) = u.host_str() {
                h = fnv_bytes(h, host.as_bytes());
            }
            h = fnv_bytes(h, u.path().as_bytes());
        }
        black_box(h);
    }
    cs = 0u64;
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        let mut h = FNV_OFFSET;
        for &l in &lines {
            let u = Url::parse(black_box(l)).unwrap();
            let sid: u8 = if u.scheme() == "https" { 2 } else { 1 };
            let port = u.port_or_known_default().unwrap_or(80) as u64;
            h = fnv_byte(h, sid);
            h = fnv_u64(h, port);
            if let Some(host) = u.host_str() {
                h = fnv_bytes(h, host.as_bytes());
            }
            h = fnv_bytes(h, u.path().as_bytes());
        }
        cs = black_box(h);
        acc ^= cs;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("url_parse", dt, iters, n, "ops", &(if iters & 1 == 1 { acc } else { cs ^ acc }).to_string());
}

fn bench_crc32_bulk() {
    let (n, iters) = (64 * 1024 * 1024usize, 16usize);
    let mut buf = vec![0u8; n];
    for (i, b) in buf.iter_mut().enumerate() {
        *b = ((i * 31 + 17) & 0xff) as u8;
    }
    black_box(crc32fast::hash(&buf));
    let mut sum = 0u32;
    let t0 = Instant::now();
    for _ in 0..iters {
        sum = crc32fast::hash(black_box(&buf));
        buf[0] ^= (sum & 0xff) as u8;
    }
    let dt = t0.elapsed().as_nanos();
    print_result("crc32_bulk", dt, iters, n, "bytes", &(sum as u64).to_string());
}

fn bench_gzip_decompress(dir: &str) {
    let data = read_fixture(dir, "text_4m.txt.gz");
    let mut out = Vec::with_capacity(5 * 1024 * 1024);
    GzDecoder::new(data.as_slice()).read_to_end(&mut out).unwrap();
    let out_len = out.len();
    let iters = 21usize;
    let mut acc = 0u64;
    let t0 = Instant::now();
    for _ in 0..iters {
        out.clear();
        GzDecoder::new(black_box(data.as_slice())).read_to_end(&mut out).unwrap();
        let s = black_box(out.as_slice());
        acc += s.len() as u64 + s[0] as u64 + s[s.len() - 1] as u64;
    }
    let dt = t0.elapsed().as_nanos();
    let cs = fnv_bytes(FNV_OFFSET, &out) ^ acc;
    print_result("gzip_decompress", dt, iters, out_len, "bytes", &cs.to_string());
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() < 3 {
        eprintln!("usage: bench_rs <bench_name> <fixtures_dir>");
        std::process::exit(1);
    }
    let name = args[1].as_str();
    let dir = args[2].as_str();
    match name {
        "json_dom" => bench_json_dom(dir),
        "json_typed" => bench_json_typed(dir),
        "json_floats" => bench_json_floats(dir),
        "json_strings" => bench_json_strings(dir),
        "sort_random" => bench_sort("sort_random", 0),
        "sort_nearly" => bench_sort("sort_nearly", 1),
        "sort_few" => bench_sort("sort_few", 2),
        "map_u64" => bench_map_u64(false),
        "map_u64_fx" => bench_map_u64(true),
        "map_str" => bench_map_str(false),
        "map_str_fx" => bench_map_str(true),
        "str_search" => bench_str_search(dir),
        "utf8_validate" => bench_utf8_validate(dir),
        "float_parse" => bench_float_parse(dir),
        "fmt_ints" => bench_fmt_ints(),
        "arena_graph" => bench_arena_graph(),
        "bitset_sieve" => bench_bitset_sieve(),
        "gzip_decompress" => bench_gzip_decompress(dir),
        "crc32_bulk" => bench_crc32_bulk(),
        "sha256_bulk" => bench_sha256_bulk(),
        "sha256_small" => bench_sha256_small(),
        "sha512_bulk" => bench_sha512_bulk(),
        "ecdsa_p256" => bench_crypto_verify(dir, false),
        "rsa2048" => bench_crypto_verify(dir, true),
        "url_parse" => bench_url_parse(dir),
        _ => {
            eprintln!("unknown benchmark: {}", name);
            std::process::exit(1);
        }
    }
}
