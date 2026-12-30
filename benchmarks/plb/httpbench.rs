use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::thread;

const REQUEST: &str =
    "POST /api HTTP/1.1\r\nHost:127.0.0.1\r\nContent-Type:application/json\r\nContent-Length:";
const RESPONSE: &str = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length:";
const JSON_START: &str = "{\"value\":";
const WORKERS: usize = 4;

fn send(stream: &mut TcpStream, buf: &mut [u8], n: usize, request: bool) {
    let mut out = &mut buf[..];
    let digits = n.ilog10() as usize + 1;
    if request {
        let length = digits + JSON_START.len() + 1;
        write!(out, "{REQUEST}{length}\r\n\r\n{JSON_START}{n}}}").unwrap();
    } else {
        write!(out, "{RESPONSE}{digits}\r\n\r\n{n}").unwrap();
    }
    let remaining = out.len();
    stream.write_all(&buf[..buf.len() - remaining]).unwrap();
}

// A peer sends only one outstanding message. Read through the advertised body.
fn receive(stream: &mut TcpStream, buf: &mut [u8], request: bool) -> usize {
    let prefix = if request { REQUEST } else { RESPONSE };
    let mut used = 0;
    loop {
        let count = stream.read(&mut buf[used..]).unwrap();
        assert_ne!(count, 0);
        used += count;
        if used <= prefix.len() {
            continue;
        }
        let field = std::str::from_utf8(&buf[..used])
            .unwrap()
            .strip_prefix(prefix)
            .unwrap();
        let Some((length, body)) = field.split_once("\r\n\r\n") else {
            continue;
        };
        let size: usize = length.parse().unwrap();
        if body.len() < size {
            continue;
        }
        assert_eq!(body.len(), size);
        let number = if request {
            body.strip_prefix(JSON_START)
                .unwrap()
                .strip_suffix('}')
                .unwrap()
        } else {
            body
        };
        return number.parse().unwrap();
    }
}

fn worker(mut stream: TcpStream, first: usize, end: usize, client: bool) -> usize {
    let mut buf = [0; 256];
    let mut sum = 0;
    for i in first..end {
        if client {
            send(&mut stream, &mut buf, i, true);
            let value = receive(&mut stream, &mut buf, false);
            assert_eq!(value, i);
            sum += value;
        } else {
            let value = receive(&mut stream, &mut buf, true);
            send(&mut stream, &mut buf, value, false);
        }
    }
    sum
}

fn main() {
    let mut args = std::env::args().skip(1);
    assert_eq!(args.next().unwrap(), "http-server");
    let n: usize = args.next().unwrap().parse().unwrap();
    assert!(n > 0);
    let listener = TcpListener::bind(("127.0.0.1", 0)).unwrap();
    let addr = listener.local_addr().unwrap();
    let mut threads = Vec::with_capacity(2 * WORKERS);
    for i in 0..WORKERS {
        let first = n * i / WORKERS + 1;
        let end = n * (i + 1) / WORKERS + 1;
        let client = TcpStream::connect(addr).unwrap();
        let server = listener.accept().unwrap().0;
        threads.push(thread::spawn(move || worker(server, first, end, false)));
        threads.push(thread::spawn(move || worker(client, first, end, true)));
    }
    let total: usize = threads.into_iter().map(|h| h.join().unwrap()).sum();
    println!("{total}");
}
