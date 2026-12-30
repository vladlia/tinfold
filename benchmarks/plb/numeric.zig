const std = @import("std");

fn inside(cr: f64, ci: f64) bool {
    var r: f64 = 0;
    var i: f64 = 0;
    var rr: f64 = 0;
    var ii: f64 = 0;
    for (0..50) |_| {
        i = (r + r) * i + ci;
        r = rr - ii + cr;
        rr = r * r;
        ii = i * i;
        if (rr + ii > 4) return false;
    }
    return true;
}

fn mandelbrot(alloc: std.mem.Allocator, n: usize) !u64 {
    const size = (n + 7) / 8 * 8;
    const scale = 2.0 / @as(f64, @floatFromInt(size));
    const pixels = try alloc.alloc(u8, size * size / 8);
    defer alloc.free(pixels);
    @memset(pixels, 0);
    for (0..size) |y| {
        const row = pixels[y * (size / 8) ..];
        const ci = @as(f64, @floatFromInt(y)) * scale - 1.0;
        for (0..size) |x| {
            if (inside(@as(f64, @floatFromInt(x)) * scale - 1.5, ci)) {
                row[x / 8] |= @as(u8, 128) >> @intCast(x % 8);
            }
        }
    }
    var hash: u64 = 0xcbf29ce484222325;
    for (pixels) |b| hash = (hash ^ b) *% 0x100000001b3;
    return hash;
}

const Vec = [3]f64;
const Body = struct { pos: Vec, vel: Vec, mass: f64 };

fn body(pos: Vec, vel: Vec, ratio: f64) Body {
    var speed: Vec = undefined;
    for (0..3) |i| speed[i] = vel[i] * 365.24;
    return .{ .pos = pos, .vel = speed, .mass = ratio * 39.47841760435743 };
}

fn delta(a: Body, b: Body) Vec {
    var d: Vec = undefined;
    for (0..3) |i| d[i] = a.pos[i] - b.pos[i];
    return d;
}

fn squared(v: Vec) f64 {
    return v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
}

fn advance(bodies: *[5]Body) void {
    for (bodies, 0..) |*a, i| {
        for (bodies[i + 1 ..]) |*b| {
            const d = delta(a.*, b.*);
            const r2 = squared(d);
            const dt = 0.01 / (r2 * @sqrt(r2));
            const left = b.mass * dt;
            const right = a.mass * dt;
            for (0..3) |k| {
                a.vel[k] -= d[k] * left;
                b.vel[k] += d[k] * right;
            }
        }
        for (0..3) |k| a.pos[k] += 0.01 * a.vel[k];
    }
}

fn energy(bodies: *const [5]Body) i64 {
    var e: f64 = 0;
    for (bodies, 0..) |a, i| {
        e += 0.5 * a.mass * squared(a.vel);
        for (bodies[i + 1 ..]) |b| {
            e -= a.mass * b.mass / @sqrt(squared(delta(a, b)));
        }
    }
    return @intFromFloat(@round(e * 1e9));
}

fn nbody(n: usize, out: *std.Io.Writer) !void {
    // Sun, Jupiter, Saturn, Uranus, Neptune. Speeds start in AU/day.
    var bodies = [5]Body{
        body(@splat(0), @splat(0), 1),
        body(.{ 4.841431442464721, -1.1603200440274284, -0.10362204447112311 }, .{ 0.001660076642744037, 0.007699011184197404, -0.0000690460016972063 }, 0.0009547919384243266),
        body(.{ 8.34336671824458, 4.124798564124305, -0.4035234171143214 }, .{ -0.002767425107268624, 0.004998528012349172, 0.000023041729757376393 }, 0.0002858859806661308),
        body(.{ 12.894369562139131, -15.111151401698631, -0.22330757889265573 }, .{ 0.002964601375647616, 0.0023784717395948095, -0.000029658956854023756 }, 0.00004366244043351563),
        body(.{ 15.379697114850916, -25.919314609987964, 0.17925877295037118 }, .{ 0.0026806777249038932, 0.001628241700382423, -0.00009515922545197159 }, 0.000051513890204661145),
    };
    for (bodies[1..]) |b| {
        for (0..3) |k| {
            bodies[0].vel[k] -= b.vel[k] * (b.mass / bodies[0].mass);
        }
    }
    try out.print("{d}\n", .{energy(&bodies)});
    for (0..n) |_| advance(&bodies);
    try out.print("{d}\n", .{energy(&bodies)});
}

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.next();
    const name = args.next() orelse return error.MissingName;
    const n = try std.fmt.parseInt(usize, args.next() orelse return error.MissingSize, 10);
    var buf: [128]u8 = undefined;
    var w = std.Io.File.stdout().writer(init.io, &buf);
    const out = &w.interface;
    if (std.mem.eql(u8, name, "mandelbrot") and n > 0 and n <= 5000) {
        try out.print("{d}\n", .{try mandelbrot(init.gpa, n)});
    } else if (std.mem.eql(u8, name, "nbody") and n > 0 and n <= 5000000) {
        try nbody(n, out);
    } else return error.InvalidBenchmarkOrInput;
    try out.flush();
}
