use std::io::{self, Write};

const ALU: &[u8] = b"GGCCGGGCGCGGTGGCTCACGCCTGTAATCCCAGCACTTTGGGAGGCCGAGGCGGGCGGATCACCTGAGGTC\
    AGGAGTTCGAGACCAGCCTGGCCAACATGGTGAAACCCCGTCTCTACTAAAAATACAAAAATTAGCCGGGCG\
    TGGTGGCGCGCGCCTGTAATCCCAGCTACTCGGGAGGCTGAGGCAGGAGAATCGCTTGAACCCGGGAGGCGG\
    AGGTTGCAGTGAGCCGAGATCGCGCCACTGCACTCCAGCCTGGGCGACAGAGCGAGACTCCGTCTCAAAAA";
// Exclusive LCG cutoffs = ceil(cumulative probability * 139968).
const IUB: &[usize] = &[
    37792, 54588, 71384, 109176, 111975, 114774, 117574, 120373, 123172, 125972, 128771, 131570,
    134370, 137169, 139968,
];
const HUMAN: &[usize] = &[42404, 70117, 97767, 139968];

fn record(out: &mut impl Write, mut n: usize, seed: &mut usize, cutoffs: &[usize]) {
    let mut table = Vec::with_capacity(*cutoffs.last().unwrap_or(&0));
    for (&end, &base) in cutoffs.iter().zip(b"acgtBDHKMNRSVWY") {
        table.resize(end, base);
    }
    let mut pos = 0;
    let mut block = [0u8; 61 * 1024];
    while n > 0 {
        let mut used = 0;
        for line in block.chunks_exact_mut(61) {
            let len = n.min(60);
            for dst in &mut line[..len] {
                if cutoffs.is_empty() {
                    *dst = ALU[pos];
                    pos = (pos + 1) % ALU.len();
                } else {
                    *seed = (*seed * 3877 + 29573) % 139968;
                    *dst = table[*seed];
                }
            }
            line[len] = b'\n';
            n -= len;
            used += len + 1;
            if n == 0 {
                break;
            }
        }
        out.write_all(&block[..used]).unwrap();
    }
}

fn fasta(n: usize) {
    let mut seed = 42;
    let mut out = io::stdout().lock();
    writeln!(out, ">ONE Homo sapiens alu").unwrap();
    record(&mut out, n * 2, &mut seed, &[]);
    writeln!(out, ">TWO IUB ambiguity codes").unwrap();
    record(&mut out, n * 3, &mut seed, IUB);
    writeln!(out, ">THREE Homo sapiens frequency").unwrap();
    record(&mut out, n * 5, &mut seed, HUMAN);
}

// Two bits per nucleotide in A,C,T,G order, ignoring ASCII case.
fn encode(base: u8) -> usize {
    usize::from((base >> 1) & 3)
}

fn count(seq: &[u8], k: usize) {
    let mask = (1 << (2 * k)) - 1;
    // A periodic LCG produces at most one distinct window per state.
    let mut counts =
        std::collections::HashMap::with_capacity((mask + 1).min(seq.len()).min(139968));
    let mut key = 0;
    for (i, &base) in seq.iter().enumerate() {
        key = ((key << 2) | encode(base)) & mask;
        if i + 1 >= k {
            *counts.entry(key).or_insert(0u32) += 1;
        }
    }
    if k <= 2 {
        for i in 0..=mask {
            println!("{}", counts.get(&i).unwrap_or(&0));
        }
    } else {
        let target = b"GGTATTTTAATTTATAGT"[..k]
            .iter()
            .fold(0, |key, &base| (key << 2) | encode(base));
        println!("{}", counts.get(&target).unwrap_or(&0));
    }
}

fn knucleotide(mut data: Vec<u8>) {
    let start = data.windows(6).position(|w| w == b">THREE").unwrap();
    let mut len = 0;
    for i in start + data[start..].iter().position(|&b| b == b'\n').unwrap()..data.len() {
        if data[i] != b'\n' {
            data[len] = data[i];
            len += 1;
        }
    }
    for k in [1, 2, 3, 4, 6, 12, 18] {
        count(&data[..len], k);
    }
}

fn main() {
    let mut args = std::env::args().skip(1);
    let name = args.next().unwrap();
    let arg = args.next().unwrap();
    match name.as_str() {
        "fasta" => fasta(arg.parse().unwrap()),
        "knucleotide" => knucleotide(std::fs::read(arg).unwrap()),
        _ => panic!("invalid case"),
    }
}
