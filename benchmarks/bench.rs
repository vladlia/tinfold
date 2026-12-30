use std::collections::HashMap;
use std::hash::{BuildHasher, Hasher};
use std::hint::black_box;
use std::time::Instant;

// 1. Tight integer arithmetic: total Collatz steps for 1..limit
fn bench_collatz(limit: usize) -> usize {
    let mut total: usize = 0;
    for i in 1..limit {
        let mut n = i;
        let mut steps: usize = 0;
        while n != 1 {
            if (n & 1) == 0 {
                n >>= 1;
            } else {
                n = n * 3 + 1;
            }
            steps += 1;
        }
        total += steps;
    }
    total
}

// 2. Recursive Fibonacci: call overhead + arithmetic
fn fib(n: usize) -> usize {
    if n <= 1 {
        return n;
    }
    fib(n - 1) + fib(n - 2)
}

// 3. Sieve of Eratosthenes: Vec<u8> indexing & mutation + arithmetic
fn bench_sieve(n: usize) -> usize {
    let mut is_comp = vec![0u8; n + 1];
    let mut p: usize = 2;
    while p * p <= n {
        if is_comp[p] == 0 {
            let mut m = p * p;
            while m <= n {
                is_comp[m] = 1;
                m += p;
            }
        }
        p += 1;
    }
    let mut count: usize = 0;
    for i in 2..=n {
        if is_comp[i] == 0 {
            count += 1;
        }
    }
    count
}

#[inline]
fn xorshift64(x: usize) -> usize {
    let mut s = x ^ (x << 13);
    s ^= s >> 7;
    s ^ (s << 17)
}

// 4. Vec push + unstable sort + checksum
fn bench_vec_sort(n: usize) -> usize {
    let mut data: Vec<usize> = Vec::new();
    let mut state: usize = 0x123456789abcdef0;
    for _ in 0..n {
        state = xorshift64(state);
        data.push(state);
    }
    data.sort_unstable();
    let mut acc: usize = 0;
    for i in 0..data.len() {
        acc = acc.rotate_left(1) ^ data[i];
    }
    acc
}

// Same MurmurHash3 64-bit finalizer as Tinfold's std/hash.mix
struct MixHasher(usize);
impl Hasher for MixHasher {
    fn write(&mut self, _bytes: &[u8]) {
        unreachable!()
    }
    fn write_usize(&mut self, n: usize) {
        let mut h = n ^ (n >> 33);
        h = h.wrapping_mul(0xff51afd7ed558ccd);
        h ^= h >> 33;
        h = h.wrapping_mul(0xc4ceb9fe1a85ec53);
        self.0 = h ^ (h >> 33);
    }
    fn finish(&self) -> u64 {
        self.0 as u64
    }
}
struct MixBuildHasher;
impl BuildHasher for MixBuildHasher {
    type Hasher = MixHasher;
    fn build_hasher(&self) -> MixHasher {
        MixHasher(0)
    }
}

// 5a. HashMap (default SipHash-1-3) insert + lookup
fn bench_hashmap_sip(n: usize) -> usize {
    let mut m: HashMap<usize, usize> = HashMap::new();
    let mut state: usize = 0x9e3779b97f4a7c15;
    for i in 0..n {
        state = xorshift64(state);
        let key = state & 0x7ffff;
        m.insert(key, i);
    }
    let mut found_sum: usize = 0;
    state = 0x9e3779b97f4a7c15;
    for _ in 0..n {
        state = xorshift64(state);
        let key = state & 0x7ffff;
        if let Some(&v) = m.get(&key) {
            found_sum += v;
        }
    }
    found_sum
}

// 5b. HashMap (same Murmur3 mix hash as Tinfold) insert + lookup
fn bench_hashmap_mix(n: usize) -> usize {
    let mut m: HashMap<usize, usize, MixBuildHasher> = HashMap::with_hasher(MixBuildHasher);
    let mut state: usize = 0x9e3779b97f4a7c15;
    for i in 0..n {
        state = xorshift64(state);
        let key = state & 0x7ffff;
        m.insert(key, i);
    }
    let mut found_sum: usize = 0;
    state = 0x9e3779b97f4a7c15;
    for _ in 0..n {
        state = xorshift64(state);
        let key = state & 0x7ffff;
        if let Some(&v) = m.get(&key) {
            found_sum += v;
        }
    }
    found_sum
}

fn main() {
    let t0 = Instant::now();
    let r1 = bench_collatz(black_box(2_000_000));
    println!("collatz_2m: {} ms (res={})", t0.elapsed().as_millis(), r1);

    let t1 = Instant::now();
    let r2 = fib(black_box(40));
    println!("fib_40: {} ms (res={})", t1.elapsed().as_millis(), r2);

    let t2 = Instant::now();
    let r3 = bench_sieve(black_box(50_000_000));
    println!("sieve_50m: {} ms (res={})", t2.elapsed().as_millis(), r3);

    let t3 = Instant::now();
    let r4 = bench_vec_sort(black_box(4_000_000));
    println!("vec_sort_4m: {} ms (res={})", t3.elapsed().as_millis(), r4);

    let t4 = Instant::now();
    let r5 = bench_hashmap_sip(black_box(2_000_000));
    println!("hashmap_2m_sip: {} ms (res={})", t4.elapsed().as_millis(), r5);

    let t5 = Instant::now();
    let r6 = bench_hashmap_mix(black_box(2_000_000));
    println!("hashmap_2m_mix: {} ms (res={})", t5.elapsed().as_millis(), r6);
}
