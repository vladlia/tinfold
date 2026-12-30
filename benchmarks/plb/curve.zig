const std = @import("std");
const Curve = std.crypto.ecc.Secp256k1;

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.next();
    _ = args.next();
    const n = try std.fmt.parseInt(usize, args.next() orelse return error.MissingSize, 10);
    var scalar: [32]u8 = undefined;
    _ = try std.fmt.hexToBytes(&scalar, "2dee927079283c3c4fca3ef970ff4d38b64592e3fe0ab0dad9132d70b5bc7693");
    var point = Curve.basePoint;
    for (0..n) |_| {
        const product = try point.mul(scalar, .big);
        point = try Curve.fromSec1(&product.toUncompressedSec1());
    }
    var buf: [256]u8 = undefined;
    var w = std.Io.File.stdout().writer(init.io, &buf);
    try w.interface.print("{x}\n", .{point.toUncompressedSec1()[1..]});
    try w.interface.flush();
}
