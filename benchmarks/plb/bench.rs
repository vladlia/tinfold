fn sieve(limit: usize) -> usize {
    let mut composite = vec![0u8; limit];
    let mut count = 0;
    for p in 2..limit {
        if composite[p] == 0 {
            count += 1;
            let mut m = p + p;
            while m < limit {
                composite[m] = 1;
                m += p;
            }
        }
    }
    count
}

fn multiply(src: &[f64], dst: &mut [f64], transpose: bool) {
    for (i, out) in dst.iter_mut().enumerate() {
        let mut sum = 0.0;
        for (j, value) in src.iter().enumerate() {
            let k = i + j;
            let row = if transpose { j } else { i };
            sum += value / ((k * (k + 1) / 2 + row + 1) as f64);
        }
        *out = sum;
    }
}

fn spectral_norm(n: usize) -> usize {
    let mut u = vec![1.0; n];
    let mut v = vec![0.0; n];
    let mut tmp = vec![0.0; n];
    for _ in 0..10 {
        multiply(&u, &mut tmp, false);
        multiply(&tmp, &mut v, true);
        multiply(&v, &mut tmp, false);
        multiply(&tmp, &mut u, true);
    }
    let (mut uv, mut vv) = (0.0, 0.0);
    for i in 0..n {
        uv += u[i] * v[i];
        vv += v[i] * v[i];
    }
    ((uv / vv).sqrt() * 1e9).round() as usize
}

fn flips(mut p: [usize; 12]) -> i32 {
    let mut count = 0;
    while p[0] != 0 {
        let last = p[0];
        p[..=last].reverse();
        count += 1;
    }
    count
}

fn fannkuch(n: usize) {
    let mut p = std::array::from_fn(|i| i);
    let mut rotations = [0; 12];
    let (mut checksum, mut sign, mut best) = (0, 1, 0);
    loop {
        let count = flips(p);
        checksum += sign * count;
        sign = -sign;
        best = best.max(count);
        let mut r = 1;
        while r < n {
            p[..=r].rotate_left(1);
            rotations[r] += 1;
            if rotations[r] <= r {
                break;
            }
            rotations[r] = 0;
            r += 1;
        }
        if r == n {
            break;
        }
    }
    println!("{checksum} {best}");
}

// One tick per filter, downstream first. Zero denotes an empty inbox.
fn prime_pipeline(n: usize) {
    use std::fmt::Write;
    let mut prime = Vec::with_capacity(n);
    let mut inbox = vec![0usize; n + 1];
    let mut out = String::new();
    for next in 2.. {
        inbox[0] = next;
        let value = inbox[prime.len()];
        for i in (0..prime.len()).rev() {
            inbox[i + 1] = if inbox[i] != 0 && inbox[i] % prime[i] != 0 {
                inbox[i]
            } else {
                0
            };
        }
        if value != 0 {
            prime.push(value);
            writeln!(&mut out, "{value}").unwrap();
            if prime.len() == n {
                break;
            }
        }
    }
    print!("{out}");
}

fn main() {
    let mut args = std::env::args().skip(1);
    let name = args.next().unwrap();
    let raw = args.next().unwrap();
    if name == "helloworld" {
        println!("Hello world {raw}!");
        return;
    }
    let n: usize = raw.parse().unwrap();
    match name.as_str() {
        "coro-prime-sieve" if (1..=4000).contains(&n) => prime_pipeline(n),
        "nsieve" if (2..=12).contains(&n) => {
            for i in 0..3 {
                println!("{}", sieve(10000 << (n - i)));
            }
        }
        "spectral-norm" if (1..=8000).contains(&n) => println!("{}", spectral_norm(n)),
        "fannkuch-redux" if (2..=11).contains(&n) => fannkuch(n),
        _ => panic!("invalid benchmark or input"),
    }
}
