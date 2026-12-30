const std = @import("std");
const Allocator = std.mem.Allocator;
const Writer = std.Io.Writer;

// Preorder puts the left child at i + 1. A zero right index marks a leaf.
// Even the stretch tree has fewer than 2^20 nodes.
const Node = struct { right: u32 = 0 };

fn build(nodes: []Node, i: usize, depth: usize) void {
    const right = i + (@as(usize, 1) << @intCast(depth));
    nodes[i].right = @intCast(right);
    if (depth > 1) {
        build(nodes, i + 1, depth - 1);
        build(nodes, right, depth - 1);
    }
}

fn count(nodes: []const Node, start: usize) usize {
    var total: usize = 1;
    var i = start;
    while (nodes[i].right != 0) : (i += 1) {
        total += 1 + count(nodes, nodes[i].right);
    }
    return total;
}

// Reverse preorder computes both child hashes before the parent.
fn hashTree(nodes: []const Node, hashes: []u32) usize {
    var i = nodes.len;
    while (i > 0) {
        i -= 1;
        const right = nodes[i].right;
        hashes[i] = if (right == 0) 1 else hashes[i + 1] + hashes[right];
    }
    return hashes[0];
}

fn valid(nodes: []const Node, hashes: []const u32, i: usize) bool {
    if (hashes[i] == 0) return false;
    const right = nodes[i].right;
    return right == 0 or (valid(nodes, hashes, i + 1) and valid(nodes, hashes, right));
}

fn measure(alloc: Allocator, nodes: []const Node, merkle: bool, verify: bool) !usize {
    if (!merkle) return count(nodes, 0);
    const hashes = try alloc.alloc(u32, nodes.len);
    defer alloc.free(hashes);
    @memset(hashes, 0);
    const root = hashTree(nodes, hashes);
    if (verify and !valid(nodes, hashes, 0)) return error.IncompleteTree;
    return root;
}

fn tree(alloc: Allocator, depth: usize) ![]Node {
    const nodes = try alloc.alloc(Node, (@as(usize, 2) << @intCast(depth)) - 1);
    @memset(nodes, .{});
    build(nodes, 0, depth);
    return nodes;
}

fn temporary(alloc: Allocator, depth: usize, merkle: bool, verify: bool) !usize {
    const nodes = try tree(alloc, depth);
    defer alloc.free(nodes);
    return measure(alloc, nodes, merkle, verify);
}

fn trees(alloc: Allocator, depth: usize, merkle: bool, out: *Writer) !void {
    try out.print("{d}\n", .{try temporary(alloc, depth + 1, merkle, true)});
    const kept = try tree(alloc, depth);
    defer alloc.free(kept);
    var d: usize = 4;
    while (d <= depth) : (d += 2) {
        var sum: usize = 0;
        const iterations = @as(usize, 1) << @intCast(depth - d + 4);
        for (0..iterations) |_| sum += try temporary(alloc, d, merkle, false);
        try out.print("{d}\n", .{sum});
    }
    try out.print("{d}\n", .{try measure(alloc, kept, merkle, true)});
}

const Link = struct { key: usize = 0, prev: usize = 0, next: usize = 0 };

// Slot zero anchors a circular list. Its successor is the next victim.
fn touch(links: []Link, i: usize) void {
    const prev = links[i].prev;
    const next = links[i].next;
    links[prev].next = next;
    links[next].prev = prev;
    const tail = links[0].prev;
    links[tail].next = i;
    links[i].prev = tail;
    links[i].next = 0;
    links[0].prev = i;
}

fn advance(seed: usize) usize {
    return (seed * 1103515245 + 12345) & 0x7fffffff;
}

fn lru(alloc: Allocator, cap: usize, rounds: usize, out: *Writer) !void {
    var index = std.AutoHashMap(usize, usize).init(alloc);
    defer index.deinit();
    try index.ensureTotalCapacity(@intCast(cap));
    const links = try alloc.alloc(Link, cap + 1);
    defer alloc.free(links);
    @memset(links, .{});
    for (0..cap) |i| {
        links[i].next = i + 1;
        links[i + 1].prev = i;
    }
    links[0].prev = cap;
    var writes: usize = 0;
    var reads: usize = 1;
    var hits: usize = 0;
    var evictions: usize = 0;
    for (0..rounds) |_| {
        writes = advance(writes);
        const key = writes % (10 * cap);
        if (index.get(key)) |i| {
            touch(links, i);
        } else {
            const first = links[0].next;
            if (index.count() == cap) {
                _ = index.remove(links[first].key);
                // Zig's HashMap retains tombstones until explicitly rehashed.
                evictions += 1;
                if (evictions == cap) {
                    index.rehash();
                    evictions = 0;
                }
            }
            links[first].key = key;
            try index.put(key, first);
            touch(links, first);
        }
        reads = advance(reads);
        if (index.get(reads % (10 * cap))) |i| {
            touch(links, i);
            hits += 1;
        }
    }
    try out.print("{d}\n{d}\n", .{ hits, rounds - hits });
}

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.next();
    const name = args.next() orelse return error.MissingName;
    const n = try std.fmt.parseInt(usize, args.next() orelse return error.MissingSize, 10);
    var buf: [256]u8 = undefined;
    var w = std.Io.File.stdout().writer(init.io, &buf);
    const out = &w.interface;
    if (std.mem.eql(u8, name, "lru") and n > 0 and n <= 1000) {
        const rounds = try std.fmt.parseInt(usize, args.next() orelse return error.MissingRounds, 10);
        try lru(init.gpa, n, rounds, out);
    } else if (std.mem.eql(u8, name, "binarytrees") and n >= 6 and n <= 18) {
        try trees(init.gpa, n, false, out);
    } else if (std.mem.eql(u8, name, "merkletrees") and n >= 6 and n <= 17) {
        try trees(init.gpa, n, true, out);
    } else return error.InvalidBenchmarkOrInput;
    try out.flush();
}
