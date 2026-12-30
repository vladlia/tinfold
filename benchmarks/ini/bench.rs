use serde::Deserialize;
use std::{collections::HashMap, fmt::Write, hint::black_box, time::Instant};
#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct Server {
    host: String,
    port: u16,
    timeout: f64,
    enabled: bool,
}
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Config {
    server: Server,
}

fn step(mut n: u64) -> u64 {
    n ^= n << 13;
    n ^= n >> 7;
    n ^ (n << 17)
}

enum Value<'a> {
    Integer(i64),
    Float(f64),
    Flag(bool),
    Text(&'a str),
}
fn scalar(s: &str) -> Value<'_> {
    if let Some(s) = s.strip_prefix('"') {
        let s = s.strip_suffix('"').unwrap();
        assert!(!s
            .bytes()
            .any(|b| b.is_ascii_control() || b == b'"' || b == b'\\'));
        return Value::Text(s);
    }
    match s {
        "true" => Value::Flag(true),
        "false" => Value::Flag(false),
        _ if s.contains(['.', 'e', 'E']) => {
            let n: f64 = s.parse().unwrap();
            assert!(n.is_finite());
            Value::Float(n)
        }
        _ => Value::Integer(s.parse().unwrap()),
    }
}
fn ident(s: &str) -> &str {
    assert!(
        !s.is_empty()
            && !s.as_bytes()[0].is_ascii_digit()
            && s.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_')
    );
    s
}
fn parse(text: &str) -> HashMap<&str, HashMap<&str, Value<'_>>> {
    let mut result = HashMap::new();
    let mut section = None;
    for line in text.lines() {
        let s = line.trim_matches([' ', '\t']);
        if s.is_empty() || s.starts_with([';', '#']) {
            continue;
        }
        if let Some(header) = s.strip_prefix('[') {
            let id = ident(header.strip_suffix(']').unwrap());
            assert!(result.insert(id, HashMap::new()).is_none());
            section = result.get_mut(id);
        } else {
            let (key, v) = s.split_once('=').unwrap();
            let k = ident(key.trim_end_matches([' ', '\t']));
            let x = scalar(v.trim_start_matches([' ', '\t']));
            assert!(section.as_deref_mut().unwrap().insert(k, x).is_none());
        }
    }
    result
}
fn main() {
    let args: Vec<_> = std::env::args().collect();
    let mode = &args[1];
    let reps: usize = args[2].parse().unwrap();
    let text = if mode == "file" {
        String::new()
    } else {
        std::fs::read_to_string(&args[3]).unwrap()
    };
    let mut seed = 0x9e3779b97f4a7c15;
    let mut buf = String::with_capacity(128);
    let mut sum = 0usize;
    let start = Instant::now();
    match mode.as_str() {
        "float" | "verify" => {
            for _ in 0..reps {
                seed = step(seed);
                let x = f64::from_bits(seed);
                let y = f32::from_bits(seed as u32);
                let mut store = ryu::Buffer::new();
                let a = store.format(x);
                if mode == "verify" {
                    println!("{}", a);
                }
                sum += usize::from(black_box(a).starts_with('-'));
                let b = store.format(y);
                if mode == "verify" {
                    println!("{}", b);
                }
                sum += usize::from(black_box(b).starts_with('-'));
            }
        }
        "edges" => {
            for line in text.lines() {
                let bits: u64 = line.parse().unwrap();
                println!("{}", ryu::Buffer::new().format(f64::from_bits(bits)));
                println!("{}", ryu::Buffer::new().format(f32::from_bits(bits as u32)));
            }
        }
        "debug" => {
            let mut server = Server {
                host: "localhost".to_string(),
                port: 0,
                timeout: 3.5,
                enabled: true,
            };
            for i in 0..reps {
                server.port = (i % 65536) as u16;
                buf.clear();
                write!(buf, "{:?}", black_box(&server)).unwrap();
                sum += black_box(&buf).len();
            }
        }
        "typed" | "file" => {
            for _ in 0..reps {
                let doc = if mode == "file" {
                    ini::Ini::load_from_file(&args[3]).unwrap()
                } else {
                    ini::Ini::load_from_str(black_box(&text)).unwrap()
                };
                let s = doc.section(Some("server")).unwrap();
                sum += s["host"].len()
                    + s["port"].parse::<u16>().unwrap() as usize
                    + s["timeout"].parse::<f64>().unwrap() as usize
                    + s["enabled"].parse::<bool>().unwrap() as usize;
            }
        }
        "serde" => {
            for _ in 0..reps {
                let cfg: Config = basic_toml::from_str(black_box(&text)).unwrap();
                let s = cfg.server;
                sum += s.host.len() + s.port as usize + s.timeout as usize + s.enabled as usize;
            }
        }
        "index" => {
            for _ in 0..reps {
                let doc = parse(black_box(&text));
                for section in doc.values() {
                    for v in section.values() {
                        sum += match v {
                            Value::Integer(n) => *n as usize,
                            Value::Float(x) => *x as usize,
                            Value::Text(t) => t.len(),
                            Value::Flag(b) => *b as usize,
                        }
                    }
                }
            }
        }
        _ => panic!(),
    }
    println!("{} {}", sum, start.elapsed().as_micros());
}
