use std::{any::Any, collections::HashMap, time::Instant};
fn main() {
    let keys = std::fs::read_to_string("keys").unwrap();
    let key = |i: usize| &keys[i * 8..i * 8 + 8];
    let values: [&dyn Any; 3] = [&17usize, &true, &"abc"];
    let start = Instant::now();
    let mut outer = HashMap::with_capacity(1024);
    for i in 0..1024 {
        let mut inner = HashMap::with_capacity(128);
        for j in 0..128 {
            inner.insert(key(j), values[(i + j) % 3]);
        }
        outer.insert(key(i), inner);
    }
    let build = start.elapsed();
    let look = Instant::now();
    let mut sum = 0usize;
    for r in 0..32 {
        for k in 0..131072 {
            let inner = &outer[key((k * 7919 + r) % 1024)];
            if let Some(&v) = inner.get(key((k / 1024 + r) % 129)) {
                sum += if let Some(&n) = v.downcast_ref::<usize>() {
                    n
                } else if let Some(&b) = v.downcast_ref::<bool>() {
                    b as usize
                } else {
                    v.downcast_ref::<&str>().unwrap().len()
                };
            }
        }
    }
    println!(
        "{} {} {}",
        sum,
        build.as_micros(),
        look.elapsed().as_micros()
    );
}
