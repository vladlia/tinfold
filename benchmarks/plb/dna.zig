const std = @import("std");
const Allocator = std.mem.Allocator;
const Writer = std.Io.Writer;
const alu = "GGCCGGGCGCGGTGGCTCACGCCTGTAATCCCAGCACTTTGGGAGGCCGAGGCGGGCGGATCACCTGAGGTC" ++
    "AGGAGTTCGAGACCAGCCTGGCCAACATGGTGAAACCCCGTCTCTACTAAAAATACAAAAATTAGCCGGGCG" ++
    "TGGTGGCGCGCGCCTGTAATCCCAGCTACTCGGGAGGCTGAGGCAGGAGAATCGCTTGAACCCGGGAGGCGG" ++
    "AGGTTGCAGTGAGCCGAGATCGCGCCACTGCACTCCAGCCTGGGCGACAGAGCGAGACTCCGTCTCAAAAA";
// Exclusive LCG cutoffs = ceil(cumulative probability * 139968).
const iub = [_]usize{ 37792, 54588, 71384, 109176, 111975, 114774, 117574, 120373, 123172, 125972, 128771, 131570, 134370, 137169, 139968 };
const human = [_]usize{ 42404, 70117, 97767, 139968 };

fn record(alloc: Allocator, out: *Writer, size: usize, seed: *usize, cutoffs: []const usize) !void {
    const table = try alloc.alloc(u8, if (cutoffs.len == 0) 0 else 139968);
    defer alloc.free(table);
    var pos: usize = 0;
    for (cutoffs, 0..) |end, i| {
        @memset(table[pos..end], "acgtBDHKMNRSVWY"[i]);
        pos = end;
    }
    pos = 0;
    var n = size;
    var block: [61 * 1024]u8 = undefined;
    while (n > 0) {
        var used: usize = 0;
        while (n > 0 and used < block.len) {
            const len = @min(n, 60);
            for (block[used..][0..len]) |*dst| {
                if (cutoffs.len == 0) {
                    dst.* = alu[pos];
                    pos = (pos + 1) % alu.len;
                } else {
                    seed.* = (seed.* * 3877 + 29573) % 139968;
                    dst.* = table[seed.*];
                }
            }
            block[used + len] = '\n';
            n -= len;
            used += len + 1;
        }
        try out.writeAll(block[0..used]);
    }
}

fn fasta(alloc: Allocator, out: *Writer, n: usize) !void {
    var seed: usize = 42;
    try out.writeAll(">ONE Homo sapiens alu\n");
    try record(alloc, out, n * 2, &seed, &.{});
    try out.writeAll(">TWO IUB ambiguity codes\n");
    try record(alloc, out, n * 3, &seed, &iub);
    try out.writeAll(">THREE Homo sapiens frequency\n");
    try record(alloc, out, n * 5, &seed, &human);
}

// Two bits per nucleotide in A,C,T,G order, ignoring ASCII case.
fn encode(base: u8) usize {
    return (base >> 1) & 3;
}

fn count(alloc: Allocator, out: *Writer, seq: []const u8, k: usize) !void {
    const mask = (@as(usize, 1) << @intCast(2 * k)) - 1;
    var counts = std.AutoHashMap(usize, u32).init(alloc);
    defer counts.deinit();
    // A periodic LCG produces at most one distinct window per state.
    try counts.ensureTotalCapacity(@intCast(@min(mask + 1, seq.len, 139968)));
    var key: usize = 0;
    for (seq, 0..) |base, i| {
        key = ((key << 2) | encode(base)) & mask;
        if (i + 1 >= k) {
            const entry = try counts.getOrPut(key);
            if (!entry.found_existing) entry.value_ptr.* = 0;
            entry.value_ptr.* += 1;
        }
    }
    if (k <= 2) {
        for (0..mask + 1) |i| try out.print("{d}\n", .{counts.get(i) orelse 0});
    } else {
        var target: usize = 0;
        for ("GGTATTTTAATTTATAGT"[0..k]) |base| target = (target << 2) | encode(base);
        try out.print("{d}\n", .{counts.get(target) orelse 0});
    }
}

fn knucleotide(alloc: Allocator, out: *Writer, data: []u8) !void {
    const start = std.mem.indexOf(u8, data, ">THREE") orelse return error.MissingRecord;
    const header = std.mem.indexOfScalar(u8, data[start..], '\n') orelse return error.MissingSequence;
    var len: usize = 0;
    for (data[start + header ..]) |base| {
        if (base != '\n') {
            data[len] = base;
            len += 1;
        }
    }
    for ([_]usize{ 1, 2, 3, 4, 6, 12, 18 }) |k| try count(alloc, out, data[0..len], k);
}

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.next();
    const name = args.next() orelse return error.MissingName;
    const arg = args.next() orelse return error.MissingArg;
    var buf: [256]u8 = undefined;
    var w = std.Io.File.stdout().writer(init.io, &buf);
    const out = &w.interface;
    if (std.mem.eql(u8, name, "fasta")) {
        try fasta(init.gpa, out, try std.fmt.parseInt(usize, arg, 10));
    } else if (std.mem.eql(u8, name, "knucleotide")) {
        const data = try std.Io.Dir.cwd().readFileAlloc(init.io, arg, init.gpa, .unlimited);
        defer init.gpa.free(data);
        try knucleotide(init.gpa, out, data);
    } else return error.InvalidBenchmark;
    try out.flush();
}
