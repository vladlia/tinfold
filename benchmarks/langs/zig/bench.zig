// Cross-language CPU benchmark suite — Zig 0.17.1 implementation.
// Usage: bench_zig <bench_name> <fixtures_dir>
const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;

const FNV_OFFSET: u64 = 0xcbf29ce484222325;
const FNV_PRIME: u64 = 0x100000001b3;

inline fn fnvByte(h: u64, b: u8) u64 {
    return (h ^ @as(u64, b)) *% FNV_PRIME;
}

fn fnvBytes(h: u64, data: []const u8) u64 {
    var acc = h;
    for (data) |b| {
        acc = (acc ^ @as(u64, b)) *% FNV_PRIME;
    }
    return acc;
}

fn fnvU64(h: u64, v: u64) u64 {
    var acc = h;
    var i: u6 = 0;
    while (true) : (i += 8) {
        acc = fnvByte(acc, @truncate(v >> i));
        if (i == 56) break;
    }
    return acc;
}

inline fn xorshift64(x: u64) u64 {
    var s = x ^ (x << 13);
    s ^= s >> 7;
    return s ^ (s << 17);
}

fn nowNs(io: Io) i96 {
    return Io.Clock.awake.now(io).nanoseconds;
}

fn readFixture(gpa: Allocator, io: Io, dir: []const u8, name: []const u8) ![]u8 {
    const path = try std.fmt.allocPrint(gpa, "{s}/{s}", .{ dir, name });
    defer gpa.free(path);
    return try Io.Dir.cwd().readFileAlloc(io, path, gpa, .unlimited);
}

fn printResult(io: Io, name: []const u8, elapsed_ns: u64, iters: usize, work_units: usize, unit: []const u8, cs: []const u8) !void {
    var buf: [512]u8 = undefined;
    var w = Io.File.stdout().writer(io, &buf);
    try w.interface.print("RESULT bench={s} elapsed_ns={d} iters={d} work_units={d} unit={s} checksum={s}\n", .{
        name, elapsed_ns, iters, work_units, unit, cs,
    });
    try w.interface.flush();
}

fn printResultU64(io: Io, name: []const u8, elapsed_ns: u64, iters: usize, work_units: usize, unit: []const u8, cs: u64) !void {
    var cs_buf: [32]u8 = undefined;
    const cs_s = try std.fmt.bufPrint(&cs_buf, "{d}", .{cs});
    try printResult(io, name, elapsed_ns, iters, work_units, unit, cs_s);
}

// --- 1.1 JSON ---

const ApiItem = struct {
    id: i64,
    name: []const u8,
    active: bool,
    score: f64,
    tags: []const []const u8,
};

const ApiDoc = struct {
    version: i64,
    count: i64,
    items: []const ApiItem,
};

const Point4 = struct {
    x: f64,
    y: f64,
    z: f64,
    w: f64,
};

fn hashApiDom(root: std.json.Value) u64 {
    var h = FNV_OFFSET;
    const obj = root.object;
    if (obj.get("version")) |v| {
        h = fnvU64(h, @bitCast(v.integer));
    }
    if (obj.get("items")) |items_v| {
        const items = items_v.array.items;
        h = fnvU64(h, items.len);
        for (items) |it| {
            const io_obj = it.object;
            if (io_obj.get("id")) |v| h = fnvU64(h, @bitCast(v.integer));
            if (io_obj.get("name")) |v| h = fnvBytes(h, v.string);
            if (io_obj.get("active")) |v| h = fnvByte(h, if (v.bool) 1 else 0);
            if (io_obj.get("score")) |v| {
                const f: f64 = switch (v) {
                    .float => |fl| fl,
                    .integer => |iv| @floatFromInt(iv),
                    else => 0.0,
                };
                h = fnvU64(h, @bitCast(f));
            }
            if (io_obj.get("tags")) |tv| {
                for (tv.array.items) |t| {
                    h = fnvBytes(h, t.string);
                }
            }
        }
    }
    return h;
}

fn hashApiTyped(doc: ApiDoc) u64 {
    var h = FNV_OFFSET;
    h = fnvU64(h, @bitCast(doc.version));
    h = fnvU64(h, doc.items.len);
    for (doc.items) |item| {
        h = fnvU64(h, @bitCast(item.id));
        h = fnvBytes(h, item.name);
        h = fnvByte(h, if (item.active) 1 else 0);
        h = fnvU64(h, @bitCast(item.score));
        for (item.tags) |t| {
            h = fnvBytes(h, t);
        }
    }
    return h;
}

fn benchJsonDom(gpa: Allocator, io: Io, dir: []const u8) !void {
    const raw = try readFixture(gpa, io, dir, "api.json");
    defer gpa.free(raw);
    const warmup: usize = 5;
    const iters: usize = 60;
    var last_h: u64 = 0;
    for (0..warmup) |_| {
        const parsed = try std.json.parseFromSlice(std.json.Value, gpa, raw, .{});
        defer parsed.deinit();
        last_h = hashApiDom(parsed.value);
    }
    var acc: u64 = 0;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        const parsed = try std.json.parseFromSlice(std.json.Value, gpa, raw, .{});
        defer parsed.deinit();
        last_h = hashApiDom(parsed.value);
        acc ^= last_h;
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "json_dom", dt, iters, raw.len, "bytes", last_h ^ acc);
}

fn benchJsonTyped(gpa: Allocator, io: Io, dir: []const u8) !void {
    const raw = try readFixture(gpa, io, dir, "api.json");
    defer gpa.free(raw);
    const warmup: usize = 5;
    const iters: usize = 60;
    var last_h: u64 = 0;
    for (0..warmup) |_| {
        const parsed = try std.json.parseFromSlice(ApiDoc, gpa, raw, .{});
        defer parsed.deinit();
        last_h = hashApiTyped(parsed.value);
        const out = try std.json.Stringify.valueAlloc(gpa, parsed.value, .{});
        defer gpa.free(out);
        if (out.len < 1000) return error.ShortOutput;
    }
    var acc: u64 = 0;
    var last_out: ?[]u8 = null;
    defer if (last_out) |o| gpa.free(o);
    const t0 = nowNs(io);
    for (0..iters) |i| {
        const parsed = try std.json.parseFromSlice(ApiDoc, gpa, raw, .{});
        defer parsed.deinit();
        last_h = hashApiTyped(parsed.value);
        const out = try std.json.Stringify.valueAlloc(gpa, parsed.value, .{});
        acc ^= last_h;
        if (i + 1 == iters) {
            last_out = out;
        } else {
            gpa.free(out);
        }
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    // Verify serialized JSON round-trips to identical structural hash (outside timing)
    const rt = try std.json.parseFromSlice(ApiDoc, gpa, last_out.?, .{});
    defer rt.deinit();
    if (hashApiTyped(rt.value) != last_h) return error.RoundtripMismatch;
    try printResultU64(io, "json_typed", dt, iters, raw.len, "bytes", last_h ^ acc);
}

fn benchJsonFloats(gpa: Allocator, io: Io, dir: []const u8) !void {
    const raw = try readFixture(gpa, io, dir, "floats.json");
    defer gpa.free(raw);
    const warmup: usize = 3;
    const iters: usize = 40;
    var last_h: u64 = 0;
    for (0..warmup) |_| {
        const parsed = try std.json.parseFromSlice([]Point4, gpa, raw, .{});
        defer parsed.deinit();
        var h: u64 = 0;
        for (parsed.value) |p| {
            h ^= @as(u64, @bitCast(p.x)) ^ @as(u64, @bitCast(p.y)) ^ @as(u64, @bitCast(p.z)) ^ @as(u64, @bitCast(p.w));
        }
        last_h = h ^ parsed.value.len;
    }
    const t0 = nowNs(io);
    for (0..iters) |_| {
        const parsed = try std.json.parseFromSlice([]Point4, gpa, raw, .{});
        defer parsed.deinit();
        var h: u64 = 0;
        for (parsed.value) |p| {
            h ^= @as(u64, @bitCast(p.x)) ^ @as(u64, @bitCast(p.y)) ^ @as(u64, @bitCast(p.z)) ^ @as(u64, @bitCast(p.w));
        }
        last_h = h ^ parsed.value.len;
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "json_floats", dt, iters, raw.len, "bytes", last_h);
}

fn benchJsonStrings(gpa: Allocator, io: Io, dir: []const u8) !void {
    const raw = try readFixture(gpa, io, dir, "strings.json");
    defer gpa.free(raw);
    const warmup: usize = 3;
    const iters: usize = 40;
    var last_h: u64 = 0;
    for (0..warmup) |_| {
        const parsed = try std.json.parseFromSlice([][]const u8, gpa, raw, .{});
        defer parsed.deinit();
        var h = FNV_OFFSET;
        for (parsed.value) |s| h = fnvBytes(h, s);
        last_h = h;
    }
    const t0 = nowNs(io);
    for (0..iters) |_| {
        const parsed = try std.json.parseFromSlice([][]const u8, gpa, raw, .{});
        defer parsed.deinit();
        var h = FNV_OFFSET;
        for (parsed.value) |s| h = fnvBytes(h, s);
        last_h = h;
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "json_strings", dt, iters, raw.len, "bytes", last_h);
}

// --- 1.2 Sort ---

fn fillSortInput(dst: []u64, kind: usize) void {
    const n = dst.len;
    if (kind == 0) {
        var s: u64 = 0x123456789abcdef0;
        for (dst) |*x| {
            s = xorshift64(s);
            x.* = s;
        }
    } else if (kind == 1) {
        for (dst, 0..) |*x, i| x.* = i;
        var s: u64 = 0xfeedfacecafebeef;
        for (0..(n / 100)) |_| {
            s = xorshift64(s);
            const a: usize = @intCast(s % n);
            s = xorshift64(s);
            const b: usize = @intCast(s % n);
            std.mem.swap(u64, &dst[a], &dst[b]);
        }
    } else {
        var s: u64 = 0x0123456789abcdef;
        for (dst) |*x| {
            s = xorshift64(s);
            x.* = s & 15;
        }
    }
}

fn verifySorted(data: []const u64) !u64 {
    var acc: u64 = 0;
    for (data, 0..) |v, i| {
        if (i > 0 and v < data[i - 1]) return error.NotSorted;
        acc = std.math.rotl(u64, acc, 1) ^ v;
    }
    return acc;
}

fn benchSort(gpa: Allocator, io: Io, name: []const u8, kind: usize) !void {
    const n: usize = 4_000_000;
    const orig = try gpa.alloc(u64, n);
    defer gpa.free(orig);
    const work = try gpa.alloc(u64, n);
    defer gpa.free(work);
    fillSortInput(orig, kind);

    @memcpy(work, orig);
    std.mem.sortUnstable(u64, work, {}, std.sort.asc(u64));
    _ = try verifySorted(work);

    const iters: usize = 3;
    var total_ns: u64 = 0;
    var cs: u64 = 0;
    for (0..iters) |_| {
        @memcpy(work, orig);
        const t0 = nowNs(io);
        std.mem.sortUnstable(u64, work, {}, std.sort.asc(u64));
        total_ns += @intCast(nowNs(io) - t0);
        cs = try verifySorted(work);
    }
    try printResultU64(io, name, total_ns, iters, n, "items", cs);
}

// --- 1.3 HashMap ---

fn benchMapU64(gpa: Allocator, io: Io) !void {
    const n: usize = 2_000_000;
    const iters: usize = 3;
    var cs: u64 = 0;
    // warmup
    {
        var m = std.AutoHashMap(u64, u64).init(gpa);
        defer m.deinit();
        var s: u64 = 0x9e3779b97f4a7c15;
        for (0..n) |i| {
            s = xorshift64(s);
            try m.put(s & 0x7ffff, i);
        }
        var sum: u64 = 0;
        s = 0x9e3779b97f4a7c15;
        for (0..n) |_| {
            s = xorshift64(s);
            if (m.get(s & 0x7ffff)) |v| sum +%= v;
        }
        cs = sum ^ (@as(u64, m.count()) *% 0x9e3779b97f4a7c15);
    }
    const t0 = nowNs(io);
    for (0..iters) |_| {
        var m = std.AutoHashMap(u64, u64).init(gpa);
        defer m.deinit();
        var s: u64 = 0x9e3779b97f4a7c15;
        for (0..n) |i| {
            s = xorshift64(s);
            try m.put(s & 0x7ffff, i);
        }
        var sum: u64 = 0;
        s = 0x9e3779b97f4a7c15;
        for (0..n) |_| {
            s = xorshift64(s);
            if (m.get(s & 0x7ffff)) |v| sum +%= v;
        }
        cs = sum ^ (@as(u64, m.count()) *% 0x9e3779b97f4a7c15);
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "map_u64", dt, iters, n * 2, "ops", cs);
}

fn benchMapStr(gpa: Allocator, io: Io) !void {
    const n: usize = 200_000;
    const key_len: usize = 24;
    const key_buf = try gpa.alloc(u8, n * key_len);
    defer gpa.free(key_buf);
    const hex = "0123456789abcdef";
    var s: u64 = 0x1122334455667788;
    for (0..n) |i| {
        s = xorshift64(s);
        const p = key_buf[i * key_len .. (i + 1) * key_len];
        @memcpy(p[0..4], "key_");
        for (0..16) |j| {
            p[4 + j] = hex[@intCast((s >> @intCast((15 - j) * 4)) & 15)];
        }
        p[20] = '_';
        p[21] = hex[(i >> 8) & 15];
        p[22] = hex[(i >> 4) & 15];
        p[23] = hex[i & 15];
    }
    const iters: usize = 5;
    var cs: u64 = 0;
    // warmup
    {
        var m = std.StringHashMap(u64).init(gpa);
        defer m.deinit();
        for (0..n) |i| try m.put(key_buf[i * key_len .. (i + 1) * key_len], i);
        var sum: u64 = 0;
        for (0..n) |i| {
            if (m.get(key_buf[i * key_len .. (i + 1) * key_len])) |v| sum +%= v;
        }
        cs = sum ^ (@as(u64, m.count()) *% 0x9e3779b97f4a7c15);
    }
    const t0 = nowNs(io);
    for (0..iters) |_| {
        var m = std.StringHashMap(u64).init(gpa);
        defer m.deinit();
        for (0..n) |i| try m.put(key_buf[i * key_len .. (i + 1) * key_len], i);
        var sum: u64 = 0;
        for (0..n) |i| {
            if (m.get(key_buf[i * key_len .. (i + 1) * key_len])) |v| sum +%= v;
        }
        cs = sum ^ (@as(u64, m.count()) *% 0x9e3779b97f4a7c15);
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "map_str", dt, iters, n * 2, "ops", cs);
}

// --- 1.4 Strings, UTF-8, Float parse, Int format ---

fn countMatches(data: []const u8, needle: []const u8) u64 {
    var pos: usize = 0;
    var count: u64 = 0;
    var offset_sum: u64 = 0;
    while (pos < data.len) {
        if (std.mem.indexOfPos(u8, data, pos, needle)) |abs| {
            count += 1;
            offset_sum +%= abs;
            pos = abs + needle.len;
        } else break;
    }
    return offset_sum ^ (count << 32);
}

fn benchStrSearch(gpa: Allocator, io: Io, dir: []const u8) !void {
    const data = try readFixture(gpa, io, dir, "text_4m.txt");
    defer gpa.free(data);
    const needle = "TINFOLD_MARK";
    var cs: u64 = 0;
    for (0..2) |_| cs = countMatches(data, needle);
    const iters: usize = 30;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        const d = data;
        std.mem.doNotOptimizeAway(&d);
        cs = countMatches(d, needle);
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "str_search", dt, iters, data.len, "bytes", cs);
}

fn benchUtf8Validate(gpa: Allocator, io: Io, dir: []const u8) !void {
    const data = try readFixture(gpa, io, dir, "text_4m.txt");
    defer gpa.free(data);
    for (0..2) |_| std.mem.doNotOptimizeAway(std.unicode.utf8ValidateSlice(data));
    const iters: usize = 50;
    var valid: u64 = 0;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        var d = data;
        std.mem.doNotOptimizeAway(&d);
        if (std.unicode.utf8ValidateSlice(d)) valid += d.len;
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "utf8_validate", dt, iters, data.len, "bytes", valid);
}

fn benchFloatParse(gpa: Allocator, io: Io, dir: []const u8) !void {
    const data = try readFixture(gpa, io, dir, "floats_200k.txt");
    defer gpa.free(data);
    var lines: std.ArrayList([]const u8) = .empty;
    defer lines.deinit(gpa);
    var it = std.mem.splitScalar(u8, data, '\n');
    while (it.next()) |line| {
        if (line.len > 0) try lines.append(gpa, line);
    }
    const slice = lines.items;
    const iters: usize = 5;
    var cs: u64 = 0;
    // warmup
    {
        var h: u64 = 0;
        for (slice) |l| {
            const f = try std.fmt.parseFloat(f64, l);
            h ^= @as(u64, @bitCast(f));
        }
        cs = h;
    }
    const t0 = nowNs(io);
    for (0..iters) |_| {
        var h: u64 = 0;
        for (slice) |l| {
            const f = try std.fmt.parseFloat(f64, l);
            h ^= @as(u64, @bitCast(f));
        }
        cs = h;
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "float_parse", dt, iters, slice.len, "ops", cs);
}

fn benchFmtInts(gpa: Allocator, io: Io) !void {
    const n: usize = 500_000;
    const iters: usize = 5;
    const out = try gpa.alloc(u8, n * 22);
    defer gpa.free(out);
    var cs: u64 = 0;
    // warmup
    {
        var pos: usize = 0;
        var s: u64 = 0xabcdef0123456789;
        for (0..n) |_| {
            s = xorshift64(s);
            const wrote = try std.fmt.bufPrint(out[pos..], "{d}\n", .{s});
            pos += wrote.len;
        }
        cs = fnvBytes(FNV_OFFSET, out[0..pos]);
    }
    const t0 = nowNs(io);
    for (0..iters) |_| {
        var pos: usize = 0;
        var s: u64 = 0xabcdef0123456789;
        for (0..n) |_| {
            s = xorshift64(s);
            const wrote = try std.fmt.bufPrint(out[pos..], "{d}\n", .{s});
            pos += wrote.len;
        }
        cs = fnvBytes(FNV_OFFSET, out[0..pos]);
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "fmt_ints", dt, iters, n, "ops", cs);
}

// --- 1.5 Arena & Packed Bitset ---

const Node32 = struct {
    val: u64,
    left: i32,
    right: i32,
    pad0: u64,
    pad1: u64,
};

fn benchArenaGraph(gpa: Allocator, io: Io) !void {
    const n: usize = 200_000;
    const iters: usize = 15;
    var arena = std.heap.ArenaAllocator.init(gpa);
    defer arena.deinit();
    var cs: u64 = 0;
    // warmup
    {
        _ = arena.reset(.retain_capacity);
        const alloc = arena.allocator();
        const nodes = try alloc.alloc(Node32, n);
        for (nodes, 0..) |*nd, i| {
            nd.* = .{
                .val = i * 3 + 1,
                .left = if (2 * i + 1 < n) @intCast(2 * i + 1) else -1,
                .right = if (2 * i + 2 < n) @intCast(2 * i + 2) else -1,
                .pad0 = i,
                .pad1 = 0,
            };
        }
        var sum: u64 = 0;
        for (nodes) |nd| {
            sum +%= nd.val;
            if (nd.left >= 0) sum +%= nodes[@intCast(nd.left)].val;
            if (nd.right >= 0) sum +%= nodes[@intCast(nd.right)].val;
        }
        cs = sum;
    }
    const t0 = nowNs(io);
    for (0..iters) |_| {
        _ = arena.reset(.retain_capacity);
        const alloc = arena.allocator();
        const nodes = try alloc.alloc(Node32, n);
        for (nodes, 0..) |*nd, i| {
            nd.* = .{
                .val = i * 3 + 1,
                .left = if (2 * i + 1 < n) @intCast(2 * i + 1) else -1,
                .right = if (2 * i + 2 < n) @intCast(2 * i + 2) else -1,
                .pad0 = i,
                .pad1 = 0,
            };
        }
        var sum: u64 = 0;
        for (nodes) |nd| {
            sum +%= nd.val;
            if (nd.left >= 0) sum +%= nodes[@intCast(nd.left)].val;
            if (nd.right >= 0) sum +%= nodes[@intCast(nd.right)].val;
        }
        cs = sum;
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "arena_graph", dt, iters, n, "items", cs);
}

fn sieveBitset(gpa: Allocator, n: usize) !u64 {
    var bs = try std.DynamicBitSet.initEmpty(gpa, n + 1);
    defer bs.deinit();
    var p: usize = 2;
    while (p * p <= n) : (p += 1) {
        if (!bs.isSet(p)) {
            var m = p * p;
            while (m <= n) : (m += p) {
                bs.set(m);
            }
        }
    }
    var count: u64 = 0;
    for (2..(n + 1)) |i| {
        if (!bs.isSet(i)) count += 1;
    }
    return count;
}

fn benchBitsetSieve(gpa: Allocator, io: Io) !void {
    const n: usize = 50_000_000;
    const iters: usize = 3;
    std.mem.doNotOptimizeAway(try sieveBitset(gpa, n));
    var cs: u64 = 0;
    var acc: u64 = 0;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        const count = try sieveBitset(gpa, n);
        std.mem.doNotOptimizeAway(count);
        cs = count;
        acc ^= count;
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    const out_cs: u64 = if (iters & 1 == 1) acc else cs ^ acc;
    try printResultU64(io, "bitset_sieve", dt, iters, n, "items", out_cs);
}

// --- 2.1 SHA-256 & SHA-512 ---

fn bytesToHex(src: []const u8, dst: []u8) []const u8 {
    const hex = "0123456789abcdef";
    for (src, 0..) |b, i| {
        dst[i * 2] = hex[b >> 4];
        dst[i * 2 + 1] = hex[b & 15];
    }
    return dst[0 .. src.len * 2];
}

fn benchSha256Bulk(gpa: Allocator, io: Io) !void {
    const Sha256 = std.crypto.hash.sha2.Sha256;
    const n: usize = 64 * 1024 * 1024;
    const buf = try gpa.alloc(u8, n);
    defer gpa.free(buf);
    for (buf, 0..) |*b, i| b.* = @truncate(i * 31 + 17);
    var d: [32]u8 = undefined;
    Sha256.hash(buf, &d, .{});
    const iters: usize = 5;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        Sha256.hash(buf, &d, .{});
        buf[0] ^= d[0];
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    var hbuf: [64]u8 = undefined;
    try printResult(io, "sha256_bulk", dt, iters, n, "bytes", bytesToHex(&d, &hbuf));
}

fn benchSha256Small(io: Io) !void {
    const Sha256 = std.crypto.hash.sha2.Sha256;
    const n: usize = 200_000;
    const iters: usize = 3;
    var msg: [64]u8 = undefined;
    for (&msg, 0..) |*b, i| b.* = @intCast(i);
    {
        var tmp = msg;
        var d: [32]u8 = undefined;
        for (0..1000) |_| {
            Sha256.hash(&tmp, &d, .{});
            @memcpy(tmp[0..32], &d);
        }
        std.mem.doNotOptimizeAway(&tmp);
    }
    var last: [32]u8 = undefined;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        var tmp = msg;
        for (0..n) |_| {
            Sha256.hash(&tmp, &last, .{});
            @memcpy(tmp[0..32], &last);
        }
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    var hbuf: [64]u8 = undefined;
    try printResult(io, "sha256_small", dt, iters, n, "ops", bytesToHex(&last, &hbuf));
}

fn benchSha512Bulk(gpa: Allocator, io: Io) !void {
    const Sha512 = std.crypto.hash.sha2.Sha512;
    const n: usize = 64 * 1024 * 1024;
    const buf = try gpa.alloc(u8, n);
    defer gpa.free(buf);
    for (buf, 0..) |*b, i| b.* = @truncate(i * 31 + 17);
    var d: [64]u8 = undefined;
    Sha512.hash(buf, &d, .{});
    const iters: usize = 5;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        Sha512.hash(buf, &d, .{});
        buf[0] ^= d[0];
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    var hbuf: [128]u8 = undefined;
    try printResult(io, "sha512_bulk", dt, iters, n, "bytes", bytesToHex(&d, &hbuf));
}

// --- 2.2 ECDSA P-256 ---

fn rdU32(data: []const u8, pos: *usize) usize {
    const v = std.mem.readInt(u32, data[pos.*..][0..4], .little);
    pos.* += 4;
    return v;
}

fn rdBlob(data: []const u8, pos: *usize) []const u8 {
    const len = rdU32(data, pos);
    const s = data[pos.* .. pos.* + len];
    pos.* += len;
    return s;
}

fn benchEcdsaP256(gpa: Allocator, io: Io, dir: []const u8) !void {
    const Ecdsa = std.crypto.sign.ecdsa.EcdsaP256Sha256;
    const raw = try readFixture(gpa, io, dir, "crypto_vectors.bin");
    defer gpa.free(raw);
    var pos: usize = 0;
    const ec_point = rdBlob(raw, &pos);
    _ = rdBlob(raw, &pos); // spki
    const ec_count = rdU32(raw, &pos);
    if (ec_count > 16) return error.TooManyVectors;
    var msgs: [16][]const u8 = undefined;
    var ders: [16][]const u8 = undefined;
    for (0..ec_count) |i| {
        msgs[i] = rdBlob(raw, &pos);
        ders[i] = rdBlob(raw, &pos);
        _ = rdBlob(raw, &pos); // raw64
    }
    const pk = try Ecdsa.PublicKey.fromSec1(ec_point);
    // Negative check
    var bad: [128]u8 = undefined;
    @memcpy(bad[0..ders[0].len], ders[0]);
    bad[ders[0].len - 1] ^= 1;
    if (Ecdsa.Signature.fromDer(bad[0..ders[0].len])) |bsig| {
        if (bsig.verify(msgs[0], pk)) |_| return error.NegativeCheckFailed else |_| {}
    } else |_| {}

    for (0..50) |i| {
        const idx = i % ec_count;
        const sig = try Ecdsa.Signature.fromDer(ders[idx]);
        try sig.verify(msgs[idx], pk);
    }
    const iters: usize = 1000;
    var ok: u64 = 0;
    const t0 = nowNs(io);
    for (0..iters) |i| {
        const idx = i % ec_count;
        var d = ders[idx];
        var m = msgs[idx];
        std.mem.doNotOptimizeAway(&d);
        std.mem.doNotOptimizeAway(&m);
        if (Ecdsa.Signature.fromDer(d)) |sig| {
            if (sig.verify(m, pk)) |_| ok += 1 else |_| {}
        } else |_| {}
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "ecdsa_p256", dt, 1, iters, "ops", ok);
}

// --- 3.1 URL Parse ---

fn benchUrlParse(gpa: Allocator, io: Io, dir: []const u8) !void {
    const data = try readFixture(gpa, io, dir, "urls_500k.txt");
    defer gpa.free(data);
    var lines: std.ArrayList([]const u8) = .empty;
    defer lines.deinit(gpa);
    var it = std.mem.splitScalar(u8, data, '\n');
    while (it.next()) |line| {
        if (line.len > 0) try lines.append(gpa, line);
    }
    const slice = lines.items;
    const iters: usize = 5;
    var cs: u64 = 0;
    // warmup
    {
        var h = FNV_OFFSET;
        for (slice) |l| {
            const u = try std.Uri.parse(l);
            const sid: u8 = if (std.mem.eql(u8, u.scheme, "https")) 2 else 1;
            const port: u64 = u.port orelse (if (sid == 2) @as(u64, 443) else @as(u64, 80));
            h = fnvByte(h, sid);
            h = fnvU64(h, port);
            if (u.host) |host_c| {
                const hs = switch (host_c) {
                    .raw => |r| r,
                    .percent_encoded => |p| p,
                };
                h = fnvBytes(h, hs);
            }
            const ps = switch (u.path) {
                .raw => |r| r,
                .percent_encoded => |p| p,
            };
            h = fnvBytes(h, ps);
        }
        cs = h;
    }
    const t0 = nowNs(io);
    for (0..iters) |_| {
        var h = FNV_OFFSET;
        for (slice) |l| {
            const u = try std.Uri.parse(l);
            const sid: u8 = if (std.mem.eql(u8, u.scheme, "https")) 2 else 1;
            const port: u64 = u.port orelse (if (sid == 2) @as(u64, 443) else @as(u64, 80));
            h = fnvByte(h, sid);
            h = fnvU64(h, port);
            if (u.host) |host_c| {
                const hs = switch (host_c) {
                    .raw => |r| r,
                    .percent_encoded => |p| p,
                };
                h = fnvBytes(h, hs);
            }
            const ps = switch (u.path) {
                .raw => |r| r,
                .percent_encoded => |p| p,
            };
            h = fnvBytes(h, ps);
        }
        cs = h;
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "url_parse", dt, iters, slice.len, "ops", cs);
}

fn benchCrc32Bulk(gpa: Allocator, io: Io) !void {
    const n: usize = 64 * 1024 * 1024;
    const buf = try gpa.alloc(u8, n);
    defer gpa.free(buf);
    for (buf, 0..) |*b, i| b.* = @intCast((i * 31 + 17) & 0xff);
    std.mem.doNotOptimizeAway(std.hash.Crc32.hash(buf));
    const iters: usize = 16;
    var sum: u32 = 0;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        sum = std.hash.Crc32.hash(buf);
        buf[0] ^= @intCast(sum & 0xff);
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    try printResultU64(io, "crc32_bulk", dt, iters, n, "bytes", @as(u64, sum));
}

fn benchGzipDecompress(gpa: Allocator, io: Io, dir: []const u8) !void {
    const data = try readFixture(gpa, io, dir, "text_4m.txt.gz");
    defer gpa.free(data);
    var out = std.Io.Writer.Allocating.init(gpa);
    defer out.deinit();
    try out.ensureTotalCapacity(5 * 1024 * 1024);
    var in_r = std.Io.Reader.fixed(data);
    var decomp = std.compress.flate.Decompress.init(&in_r, .gzip, &.{});
    _ = try decomp.reader.streamRemaining(&out.writer);
    const out_len = out.written().len;
    const iters: usize = 21;
    var acc: u64 = 0;
    const t0 = nowNs(io);
    for (0..iters) |_| {
        out.clearRetainingCapacity();
        var r = std.Io.Reader.fixed(data);
        var d = std.compress.flate.Decompress.init(&r, .gzip, &.{});
        _ = try d.reader.streamRemaining(&out.writer);
        const w = out.written();
        acc += w.len + w[0] + w[w.len - 1];
    }
    const dt: u64 = @intCast(nowNs(io) - t0);
    const cs = fnvBytes(FNV_OFFSET, out.written()) ^ acc;
    try printResultU64(io, "gzip_decompress", dt, iters, out_len, "bytes", cs);
}

pub fn main(init: std.process.Init) !void {
    const gpa = init.gpa;
    const io = init.io;
    var args_it = try init.minimal.args.iterateAllocator(gpa);
    defer args_it.deinit();
    _ = args_it.next(); // argv[0]
    const name = args_it.next() orelse return error.MissingBenchName;
    const dir = args_it.next() orelse return error.MissingFixturesDir;

    if (std.mem.eql(u8, name, "json_dom")) {
        try benchJsonDom(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "json_typed")) {
        try benchJsonTyped(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "json_floats")) {
        try benchJsonFloats(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "json_strings")) {
        try benchJsonStrings(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "sort_random")) {
        try benchSort(gpa, io, "sort_random", 0);
    } else if (std.mem.eql(u8, name, "sort_nearly")) {
        try benchSort(gpa, io, "sort_nearly", 1);
    } else if (std.mem.eql(u8, name, "sort_few")) {
        try benchSort(gpa, io, "sort_few", 2);
    } else if (std.mem.eql(u8, name, "map_u64")) {
        try benchMapU64(gpa, io);
    } else if (std.mem.eql(u8, name, "map_str")) {
        try benchMapStr(gpa, io);
    } else if (std.mem.eql(u8, name, "str_search")) {
        try benchStrSearch(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "utf8_validate")) {
        try benchUtf8Validate(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "float_parse")) {
        try benchFloatParse(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "fmt_ints")) {
        try benchFmtInts(gpa, io);
    } else if (std.mem.eql(u8, name, "arena_graph")) {
        try benchArenaGraph(gpa, io);
    } else if (std.mem.eql(u8, name, "bitset_sieve")) {
        try benchBitsetSieve(gpa, io);
    } else if (std.mem.eql(u8, name, "gzip_decompress")) {
        try benchGzipDecompress(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "crc32_bulk")) {
        try benchCrc32Bulk(gpa, io);
    } else if (std.mem.eql(u8, name, "sha256_bulk")) {
        try benchSha256Bulk(gpa, io);
    } else if (std.mem.eql(u8, name, "sha256_small")) {
        try benchSha256Small(io);
    } else if (std.mem.eql(u8, name, "sha512_bulk")) {
        try benchSha512Bulk(gpa, io);
    } else if (std.mem.eql(u8, name, "ecdsa_p256")) {
        try benchEcdsaP256(gpa, io, dir);
    } else if (std.mem.eql(u8, name, "url_parse")) {
        try benchUrlParse(gpa, io, dir);
    } else {
        return error.UnknownBenchmark;
    }
}
