const std = @import("std");
const Allocator = std.mem.Allocator;

fn sieve(alloc: Allocator, limit: usize) !usize {
    const composite = try alloc.alloc(u8, limit);
    defer alloc.free(composite);
    @memset(composite, 0);
    var count: usize = 0;
    for (2..limit) |p| {
        if (composite[p] == 0) {
            count += 1;
            var m = p + p;
            while (m < limit) : (m += p) composite[m] = 1;
        }
    }
    return count;
}

fn multiply(src: []const f64, dst: []f64, transpose: bool) void {
    for (dst, 0..) |*out, i| {
        var sum: f64 = 0;
        for (src, 0..) |value, j| {
            const k = i + j;
            const row = if (transpose) j else i;
            sum += value / @as(f64, @floatFromInt(k * (k + 1) / 2 + row + 1));
        }
        out.* = sum;
    }
}

fn spectralNorm(alloc: Allocator, n: usize) !usize {
    const u = try alloc.alloc(f64, n);
    defer alloc.free(u);
    const v = try alloc.alloc(f64, n);
    defer alloc.free(v);
    const tmp = try alloc.alloc(f64, n);
    defer alloc.free(tmp);
    @memset(u, 1);
    for (0..10) |_| {
        multiply(u, tmp, false);
        multiply(tmp, v, true);
        multiply(v, tmp, false);
        multiply(tmp, u, true);
    }
    var uv: f64 = 0;
    var vv: f64 = 0;
    for (u, v) |a, b| {
        uv += a * b;
        vv += b * b;
    }
    return @intFromFloat(@round(@sqrt(uv / vv) * 1e9));
}

fn flips(p: [12]usize) i32 {
    var work = p;
    var count: i32 = 0;
    while (work[0] != 0) {
        std.mem.reverse(usize, work[0 .. work[0] + 1]);
        count += 1;
    }
    return count;
}

fn fannkuch(n: usize, out: *std.Io.Writer) !void {
    var p: [12]usize = undefined;
    for (&p, 0..) |*v, i| v.* = i;
    var rotations: [12]usize = @splat(0);
    var checksum: i32 = 0;
    var sign: i32 = 1;
    var best: i32 = 0;
    while (true) {
        const count = flips(p);
        checksum += sign * count;
        sign = -sign;
        best = @max(best, count);
        var r: usize = 1;
        while (r < n) : (r += 1) {
            const first = p[0];
            for (0..r) |i| p[i] = p[i + 1];
            p[r] = first;
            rotations[r] += 1;
            if (rotations[r] <= r) break;
            rotations[r] = 0;
        }
        if (r == n) break;
    }
    try out.print("{d} {d}\n", .{ checksum, best });
}

// One tick per filter, downstream first. Zero denotes an empty inbox.
fn primePipeline(alloc: Allocator, n: usize, out: *std.Io.Writer) !void {
    const prime = try alloc.alloc(usize, n);
    defer alloc.free(prime);
    const inbox = try alloc.alloc(usize, n + 1);
    defer alloc.free(inbox);
    @memset(inbox, 0);
    var count: usize = 0;
    var next: usize = 2;
    while (count < n) : (next += 1) {
        inbox[0] = next;
        const value = inbox[count];
        var i = count;
        while (i > 0) {
            i -= 1;
            inbox[i + 1] = if (inbox[i] != 0 and inbox[i] % prime[i] != 0) inbox[i] else 0;
        }
        if (value != 0) {
            prime[count] = value;
            count += 1;
            try out.print("{d}\n", .{value});
        }
    }
}

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.next();
    const name = args.next() orelse return error.MissingName;
    const raw = args.next() orelse return error.MissingSize;
    var buf: [128]u8 = undefined;
    var w = std.Io.File.stdout().writer(init.io, &buf);
    const out = &w.interface;
    if (std.mem.eql(u8, name, "helloworld")) {
        try out.print("Hello world {s}!\n", .{raw});
        return out.flush();
    }
    const n = try std.fmt.parseInt(usize, raw, 10);
    if (std.mem.eql(u8, name, "coro-prime-sieve") and n > 0 and n <= 4000) {
        try primePipeline(init.gpa, n, out);
    } else if (std.mem.eql(u8, name, "nsieve") and n >= 2 and n <= 12) {
        for (0..3) |i| {
            const limit = @as(usize, 10000) << @intCast(n - i);
            try out.print("{d}\n", .{try sieve(init.gpa, limit)});
        }
    } else if (std.mem.eql(u8, name, "spectral-norm") and n > 0 and n <= 8000) {
        try out.print("{d}\n", .{try spectralNorm(init.gpa, n)});
    } else if (std.mem.eql(u8, name, "fannkuch-redux") and n >= 2 and n <= 11) {
        try fannkuch(n, out);
    } else return error.InvalidBenchmarkOrInput;
    try out.flush();
}
