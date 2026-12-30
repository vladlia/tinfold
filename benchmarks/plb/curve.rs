use k256::{
    elliptic_curve::{sec1::ToEncodedPoint, PrimeField},
    AffinePoint, Scalar,
};

fn main() {
    let n: usize = std::env::args().nth(2).unwrap().parse().unwrap();
    let scalar = Scalar::from_repr(
        [
            0x2d, 0xee, 0x92, 0x70, 0x79, 0x28, 0x3c, 0x3c, 0x4f, 0xca, 0x3e, 0xf9, 0x70, 0xff,
            0x4d, 0x38, 0xb6, 0x45, 0x92, 0xe3, 0xfe, 0x0a, 0xb0, 0xda, 0xd9, 0x13, 0x2d, 0x70,
            0xb5, 0xbc, 0x76, 0x93,
        ]
        .into(),
    )
    .unwrap();
    let mut point = AffinePoint::GENERATOR;
    for _ in 0..n {
        point = (point * scalar).to_affine();
    }
    for byte in &point.to_encoded_point(false).as_bytes()[1..] {
        print!("{byte:02x}");
    }
    println!();
}
