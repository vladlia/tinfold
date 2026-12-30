fn inside(cr: f64, ci: f64) -> bool {
    let (mut r, mut i) = (0.0, 0.0);
    let (mut rr, mut ii) = (0.0, 0.0);
    for _ in 0..50 {
        i = (r + r) * i + ci;
        r = rr - ii + cr;
        rr = r * r;
        ii = i * i;
        if rr + ii > 4.0 {
            return false;
        }
    }
    true
}

fn mandelbrot(n: usize) -> u64 {
    let size = (n + 7) / 8 * 8;
    let scale = 2.0 / size as f64;
    let mut pixels = vec![0u8; size * size / 8];
    for (y, row) in pixels.chunks_exact_mut(size / 8).enumerate() {
        let ci = y as f64 * scale - 1.0;
        for x in 0..size {
            if inside(x as f64 * scale - 1.5, ci) {
                row[x / 8] |= 128 >> (x % 8);
            }
        }
    }
    pixels.into_iter().fold(0xcbf29ce484222325, |h, b| {
        (h ^ b as u64).wrapping_mul(0x100000001b3)
    })
}

struct Body {
    pos: [f64; 3],
    vel: [f64; 3],
    mass: f64,
}

fn body(pos: [f64; 3], vel: [f64; 3], ratio: f64) -> Body {
    Body {
        pos,
        vel: vel.map(|x| x * 365.24),
        mass: ratio * 39.47841760435743,
    }
}

fn delta(a: &Body, b: &Body) -> [f64; 3] {
    std::array::from_fn(|i| a.pos[i] - b.pos[i])
}

fn squared(v: [f64; 3]) -> f64 {
    v[0] * v[0] + v[1] * v[1] + v[2] * v[2]
}

fn advance(bodies: &mut [Body; 5]) {
    for i in 0..5 {
        for j in i + 1..5 {
            let d = delta(&bodies[i], &bodies[j]);
            let r2 = squared(d);
            let dt = 0.01 / (r2 * r2.sqrt());
            let left = bodies[j].mass * dt;
            let right = bodies[i].mass * dt;
            for k in 0..3 {
                bodies[i].vel[k] -= d[k] * left;
                bodies[j].vel[k] += d[k] * right;
            }
        }
        for k in 0..3 {
            bodies[i].pos[k] += 0.01 * bodies[i].vel[k];
        }
    }
}

fn energy(bodies: &[Body; 5]) -> i64 {
    let mut e = 0.0;
    for (i, a) in bodies.iter().enumerate() {
        e += 0.5 * a.mass * squared(a.vel);
        for b in &bodies[i + 1..] {
            e -= a.mass * b.mass / squared(delta(a, b)).sqrt();
        }
    }
    (e * 1e9).round() as i64
}

fn nbody(n: usize) {
    // Sun, Jupiter, Saturn, Uranus, Neptune. Speeds start in AU/day.
    let mut bodies = [
        body([0.0; 3], [0.0; 3], 1.0),
        body(
            [4.841431442464721, -1.1603200440274284, -0.10362204447112311],
            [
                0.001660076642744037,
                0.007699011184197404,
                -0.0000690460016972063,
            ],
            0.0009547919384243266,
        ),
        body(
            [8.34336671824458, 4.124798564124305, -0.4035234171143214],
            [
                -0.002767425107268624,
                0.004998528012349172,
                0.000023041729757376393,
            ],
            0.0002858859806661308,
        ),
        body(
            [
                12.894369562139131,
                -15.111151401698631,
                -0.22330757889265573,
            ],
            [
                0.002964601375647616,
                0.0023784717395948095,
                -0.000029658956854023756,
            ],
            0.00004366244043351563,
        ),
        body(
            [15.379697114850916, -25.919314609987964, 0.17925877295037118],
            [
                0.0026806777249038932,
                0.001628241700382423,
                -0.00009515922545197159,
            ],
            0.000051513890204661145,
        ),
    ];
    for i in 1..5 {
        for k in 0..3 {
            bodies[0].vel[k] -= bodies[i].vel[k] * (bodies[i].mass / bodies[0].mass);
        }
    }
    println!("{}", energy(&bodies));
    for _ in 0..n {
        advance(&mut bodies);
    }
    println!("{}", energy(&bodies));
}

fn main() {
    let mut args = std::env::args().skip(1);
    let name = args.next().unwrap();
    let n: usize = args.next().unwrap().parse().unwrap();
    match name.as_str() {
        "mandelbrot" if (1..=5000).contains(&n) => println!("{}", mandelbrot(n)),
        "nbody" if (1..=5000000).contains(&n) => nbody(n),
        _ => panic!("invalid benchmark or input"),
    }
}
