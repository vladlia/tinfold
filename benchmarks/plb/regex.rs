// A Shift-And matcher for equal-width alternatives of literals and byte classes.
// Each bit tracks a matching prefix. Start bits also separate alternatives.
struct Pattern {
    masks: [u32; 256],
    starts: u32,
    ends: u32,
}

impl Pattern {
    fn compile(pattern: &str) -> Self {
        let mut re = Self {
            masks: [0; 256],
            starts: 1,
            ends: 0,
        };
        let mut bit = 1;
        let mut chars = pattern.bytes();
        while let Some(c) = chars.next() {
            match c {
                b'|' => {
                    re.ends |= bit >> 1;
                    re.starts |= bit;
                    continue;
                }
                b'[' => {
                    for member in chars.by_ref().take_while(|&b| b != b']') {
                        re.masks[member as usize] |= bit;
                    }
                }
                _ => re.masks[c as usize] |= bit,
            }
            bit <<= 1;
        }
        re.ends |= bit >> 1;
        re
    }

    fn matches<'a>(&'a self, data: &'a [u8]) -> impl Iterator<Item = usize> + 'a {
        let mut state = 0;
        data.iter().enumerate().filter_map(move |(i, &c)| {
            state = (state << 1 | self.starts) & self.masks[c as usize];
            if state & self.ends == 0 {
                return None;
            }
            state = 0;
            Some(i + 1)
        })
    }
}

fn strip(data: &mut [u8]) -> usize {
    let mut header = false;
    let mut n = 0;
    for i in 0..data.len() {
        match data[i] {
            b'>' => header = true,
            b'\n' => header = false,
            c if !header => {
                data[n] = c;
                n += 1;
            }
            _ => {}
        }
    }
    n
}

fn replace(src: &[u8], dst: &mut [u8], pattern: &str, width: usize, tag: &[u8; 3]) -> usize {
    let mut n = 0;
    let mut last = 0;
    for end in Pattern::compile(pattern).matches(src) {
        let len = end - width - last;
        dst[n..n + len].copy_from_slice(&src[last..end - width]);
        dst[n + len..n + len + 3].copy_from_slice(tag);
        n += len + 3;
        last = end;
    }
    dst[n..n + src.len() - last].copy_from_slice(&src[last..]);
    n + src.len() - last
}

// Only the generated three-byte tags can match <[^>]*> in FASTA data.
fn collapse(data: &mut [u8]) -> usize {
    let (mut i, mut n) = (0, 0);
    while i < data.len() {
        if data[i] == b'<' {
            data[n] = b'|';
            i += 3;
        } else {
            data[n] = data[i];
            i += 1;
        }
        n += 1;
    }
    // Each |nonempty text| becomes one dash. Adjacent bars restart a match.
    let mut start = None;
    let mut len = n;
    for (i, &c) in data[..n].iter().enumerate() {
        if c == b'|' {
            start = match start {
                Some(j) if i > j + 1 => {
                    len -= i - j;
                    None
                }
                _ => Some(i),
            };
        }
    }
    len
}

fn main() {
    let mut args = std::env::args().skip(1);
    assert_eq!(args.next().unwrap(), "regex-redux");
    let mut data = std::fs::read(args.next().unwrap()).unwrap();
    let n = strip(&mut data);
    for pattern in [
        "agggtaaa|tttaccct",
        "[cgt]gggtaaa|tttaccc[acg]",
        "a[act]ggtaaa|tttacc[agt]t",
        "ag[act]gtaaa|tttac[agt]ct",
        "agg[act]taaa|ttta[agt]cct",
        "aggg[acg]aaa|ttt[cgt]ccct",
        "agggt[cgt]aa|tt[acg]accct",
        "agggta[cgt]a|t[acg]taccct",
        "agggtaa[cgt]|[acg]ttaccct",
    ] {
        let count = Pattern::compile(pattern).matches(&data[..n]).count();
        println!("{pattern} {count}");
    }
    let mut scratch = vec![0; n + n / 2];
    let a = replace(&data[..n], &mut scratch, "tHa[Nt]", 4, b"<4>");
    let b = replace(&scratch[..a], &mut data, "aND|caN|Ha[DS]|WaS", 3, b"<3>");
    let c = replace(&data[..b], &mut scratch, "a[NSt]|BY", 2, b"<2>");
    let len = collapse(&mut scratch[..c]);
    println!("\n{}\n{n}\n{len}", data.len());
}
