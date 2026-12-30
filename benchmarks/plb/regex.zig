const std = @import("std");

// Shift-And for equal-width alternatives of literals and byte classes.
// Each bit tracks a matching prefix. Start bits also separate alternatives.
const Pattern = struct {
    masks: [256]u32 = @splat(0),
    starts: u32 = 1,
    ends: u32 = 0,
    state: u32 = 0,

    fn compile(pattern: []const u8) Pattern {
        var re: Pattern = .{};
        var bit: u32 = 1;
        var i: usize = 0;
        while (i < pattern.len) : (i += 1) {
            const c = pattern[i];
            if (c == '|') {
                re.ends |= bit >> 1;
                re.starts |= bit;
                continue;
            }
            if (c == '[') {
                i += 1;
                while (pattern[i] != ']') : (i += 1) re.masks[pattern[i]] |= bit;
            } else {
                re.masks[c] |= bit;
            }
            bit <<= 1;
        }
        re.ends |= bit >> 1;
        return re;
    }

    fn matched(self: *Pattern, c: u8) bool {
        self.state = (self.state << 1 | self.starts) & self.masks[c];
        if (self.state & self.ends == 0) return false;
        self.state = 0;
        return true;
    }
};

fn strip(data: []u8) usize {
    var header = false;
    var n: usize = 0;
    for (data) |c| {
        switch (c) {
            '>' => header = true,
            '\n' => header = false,
            else => if (!header) {
                data[n] = c;
                n += 1;
            },
        }
    }
    return n;
}

fn replace(src: []const u8, dst: []u8, pattern: []const u8, width: usize, tag: []const u8) usize {
    var re = Pattern.compile(pattern);
    var n: usize = 0;
    var last: usize = 0;
    for (src, 1..) |c, end| {
        if (re.matched(c)) {
            const len = end - width - last;
            @memcpy(dst[n..][0..len], src[last .. end - width]);
            n += len;
            @memcpy(dst[n..][0..tag.len], tag);
            n += tag.len;
            last = end;
        }
    }
    @memcpy(dst[n..][0 .. src.len - last], src[last..]);
    return n + src.len - last;
}

// Only generated three-byte tags can match <[^>]*> in FASTA data.
fn collapse(data: []u8) usize {
    var i: usize = 0;
    var n: usize = 0;
    while (i < data.len) : (n += 1) {
        if (data[i] == '<') {
            data[n] = '|';
            i += 3;
        } else {
            data[n] = data[i];
            i += 1;
        }
    }
    // Each |nonempty text| becomes one dash. Adjacent bars restart a match.
    var start = n;
    var len = n;
    for (data[0..n], 0..) |c, j| {
        if (c == '|') {
            if (j > start + 1) {
                len -= j - start;
                start = n;
            } else start = j;
        }
    }
    return len;
}

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.next();
    const name = args.next() orelse return error.MissingName;
    if (!std.mem.eql(u8, name, "regex-redux")) return error.UnknownBenchmark;
    const path = args.next() orelse return error.MissingPath;
    const data = try std.Io.Dir.cwd().readFileAlloc(init.io, path, init.gpa, .unlimited);
    defer init.gpa.free(data);
    const n = strip(data);
    var buf: [512]u8 = undefined;
    var w = std.Io.File.stdout().writer(init.io, &buf);
    const out = &w.interface;
    const variants = [_][]const u8{
        "agggtaaa|tttaccct",
        "[cgt]gggtaaa|tttaccc[acg]",
        "a[act]ggtaaa|tttacc[agt]t",
        "ag[act]gtaaa|tttac[agt]ct",
        "agg[act]taaa|ttta[agt]cct",
        "aggg[acg]aaa|ttt[cgt]ccct",
        "agggt[cgt]aa|tt[acg]accct",
        "agggta[cgt]a|t[acg]taccct",
        "agggtaa[cgt]|[acg]ttaccct",
    };
    for (variants) |pattern| {
        var re = Pattern.compile(pattern);
        var count: usize = 0;
        for (data[0..n]) |c| {
            if (re.matched(c)) count += 1;
        }
        try out.print("{s} {d}\n", .{ pattern, count });
    }
    const scratch = try init.gpa.alloc(u8, n + n / 2);
    defer init.gpa.free(scratch);
    const a = replace(data[0..n], scratch, "tHa[Nt]", 4, "<4>");
    const b = replace(scratch[0..a], data, "aND|caN|Ha[DS]|WaS", 3, "<3>");
    const c = replace(data[0..b], scratch, "a[NSt]|BY", 2, "<2>");
    const len = collapse(scratch[0..c]);
    try out.print("\n{d}\n{d}\n{d}\n", .{ data.len, n, len });
    try out.flush();
}
