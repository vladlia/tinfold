const std = @import("std");
const Allocator = std.mem.Allocator;
const base = 1_000_000_000;

// Fixed point, most significant limb first. Skip the growing prefix of zeros.
fn divide(term: []u64, start: usize, divisor: u64) usize {
    var carry: u64 = 0;
    for (term[start..]) |*word| {
        const x = carry * base + word.*;
        word.* = x / divisor;
        carry = x % divisor;
    }
    var next = start;
    while (next < term.len and term[next] == 0) next += 1;
    return next;
}

fn eDigits(alloc: Allocator, sum: []i64) !void {
    const term = try alloc.alloc(u64, sum.len);
    defer alloc.free(term);
    @memset(term, 0);
    term[0] = 1;
    sum[0] = 1;
    var start: usize = 0;
    var k: u64 = 2;
    // Pair consecutive terms as 1/(k-1)! + 1/k! = (k+1)/k!.
    while (start < sum.len) : (k += 2) {
        start = divide(term, start, k * (k - 1));
        for (start..sum.len) |i| {
            sum[i] += @intCast(term[i] * (k + 1));
        }
    }
}

fn arctan(alloc: Allocator, sum: []i64, inverse: u64, scale: u64, direction: i64) !void {
    const power = try alloc.alloc(u64, sum.len);
    defer alloc.free(power);
    @memset(power, 0);
    power[0] = scale;
    var start = divide(power, 0, inverse);
    const square = inverse * inverse;
    var odd: u64 = 1;
    var sign = direction;
    while (start < sum.len) {
        // Advance the power in the same pass, with an independent division carry.
        var carry: u64 = 0;
        var power_carry: u64 = 0;
        for (start..sum.len) |i| {
            const x = carry * base + power[i];
            sum[i] += sign * @as(i64, @intCast(x / odd));
            carry = x % odd;
            const y = power_carry * base + power[i];
            power[i] = y / square;
            power_carry = y % square;
        }
        while (start < power.len and power[start] == 0) start += 1;
        odd += 2;
        sign = -sign;
    }
}

// Resolve signed carries once after summing all terms.
fn writeDigits(init: std.process.Init, sum: []i64, n: usize) !void {
    var i = sum.len;
    while (i > 1) {
        i -= 1;
        const digit = @mod(sum[i], base);
        sum[i - 1] += @divExact(sum[i] - digit, base);
        sum[i] = digit;
    }
    const out = try init.gpa.alloc(u8, n + 1);
    defer init.gpa.free(out);
    out[0] = '0' + @as(u8, @intCast(sum[0]));
    for (1..n) |j| {
        const word = &sum[1 + (j - 1) / 9];
        out[j] = '0' + @as(u8, @intCast(@divTrunc(word.*, 100_000_000)));
        word.* = @mod(word.* * 10, base);
    }
    out[n] = '\n';
    try std.Io.File.stdout().writeStreamingAll(init.io, out);
}

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.next();
    const name = args.next() orelse return error.MissingName;
    const n = try std.fmt.parseInt(usize, args.next() orelse return error.MissingSize, 10);
    if (n == 0 or n > 250001) return error.InvalidDigitCount;
    // Integer limb, fractional limbs and two guard limbs.
    const sum = try init.gpa.alloc(i64, 1 + (n + 7) / 9 + 2);
    defer init.gpa.free(sum);
    @memset(sum, 0);
    if (std.mem.eql(u8, name, "edigits")) {
        try eDigits(init.gpa, sum);
    } else if (std.mem.eql(u8, name, "pidigits") and n <= 8000) {
        try arctan(init.gpa, sum, 5, 16, 1);
        try arctan(init.gpa, sum, 239, 4, -1);
    } else return error.InvalidBenchmarkOrInput;
    try writeDigits(init, sum, n);
}
