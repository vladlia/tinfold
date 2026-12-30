use serde_json::Value;

fn checksum(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0xcbf29ce484222325, |hash, &byte| {
        (hash ^ u64::from(byte)).wrapping_mul(0x100000001b3)
    })
}

fn main() {
    let mut args = std::env::args().skip(1);
    assert_eq!(args.next().as_deref(), Some("json-serde"));
    let input = std::fs::read(args.next().unwrap()).unwrap();
    let n = args.next().unwrap().parse::<usize>().unwrap();
    let parse = || serde_json::from_slice::<Value>(&input).unwrap();
    let single_sum = checksum(&serde_json::to_vec(&parse()).unwrap());
    let docs: Vec<_> = (0..n).map(|_| parse()).collect();
    let array = serde_json::to_vec(&docs).unwrap();
    println!("{} {}", single_sum, checksum(&array));
}
