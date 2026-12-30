use std::io::{self, Write};

const BASE: u64 = 1_000_000_000;

// Fixed point, most significant limb first. Skip the growing prefix of zeros.
fn divide(term: &mut [u64], mut start: usize, divisor: u64) -> usize {
    let mut carry = 0;
    for word in &mut term[start..] {
        let x = carry * BASE + *word;
        *word = x / divisor;
        carry = x % divisor;
    }
    while start < term.len() && term[start] == 0 {
        start += 1;
    }
    start
}

fn e_digits(sum: &mut [i64]) {
    let mut term = vec![0; sum.len()];
    term[0] = 1;
    sum[0] = 1;
    let mut start = 0;
    let mut k = 2;
    // Pair consecutive terms as 1/(k-1)! + 1/k! = (k+1)/k!.
    while start < sum.len() {
        start = divide(&mut term, start, k * (k - 1));
        for i in start..sum.len() {
            sum[i] += (term[i] * (k + 1)) as i64;
        }
        k += 2;
    }
}

fn arctan(sum: &mut [i64], inverse: u64, scale: u64, mut sign: i64) {
    let mut power = vec![0; sum.len()];
    power[0] = scale;
    let mut start = divide(&mut power, 0, inverse);
    let square = inverse * inverse;
    let mut odd = 1;
    while start < sum.len() {
        // Advance the power in the same pass, with an independent division carry.
        let mut carry = 0;
        let mut power_carry = 0;
        for i in start..sum.len() {
            let x = carry * BASE + power[i];
            sum[i] += sign * (x / odd) as i64;
            carry = x % odd;
            let y = power_carry * BASE + power[i];
            power[i] = y / square;
            power_carry = y % square;
        }
        while start < power.len() && power[start] == 0 {
            start += 1;
        }
        odd += 2;
        sign = -sign;
    }
}

// Resolve signed carries once after summing all terms.
fn write_digits(sum: &mut [i64], n: usize) {
    let base = BASE as i64;
    for i in (1..sum.len()).rev() {
        let digit = sum[i].rem_euclid(base);
        sum[i - 1] += (sum[i] - digit) / base;
        sum[i] = digit;
    }
    let mut out = Vec::with_capacity(n + 1);
    out.push(b'0' + sum[0] as u8);
    for j in 1..n {
        let word = &mut sum[1 + (j - 1) / 9];
        out.push(b'0' + (*word / 100_000_000) as u8);
        *word = *word * 10 % base;
    }
    out.push(b'\n');
    io::stdout().write_all(&out).unwrap();
}

fn main() {
    let mut args = std::env::args().skip(1);
    let name = args.next().unwrap();
    let n: usize = args.next().unwrap().parse().unwrap();
    assert!((1..=250001).contains(&n));
    // Integer limb, fractional limbs and two guard limbs.
    let mut sum = vec![0; 1 + (n + 7) / 9 + 2];
    match name.as_str() {
        "edigits" => e_digits(&mut sum),
        "pidigits" if n <= 8000 => {
            arctan(&mut sum, 5, 16, 1);
            arctan(&mut sum, 239, 4, -1);
        }
        _ => panic!("invalid benchmark or input"),
    }
    write_digits(&mut sum, n);
}
