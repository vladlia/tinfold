const std = @import("std");
const Io = std.Io;
const Any = struct {
    ptr: *const anyopaque,
    tag: *const u8,

    // Each instantiation has its own address, even for equal-sized types.
    fn id(comptime T: type) *const u8 {
        const Token = struct {
            var byte: u8 = @truncate(@sizeOf(T));
        };
        return &Token.byte;
    }

    fn init(comptime T: type, ptr: *const T) Any {
        return .{ .ptr = @ptrCast(ptr), .tag = id(T) };
    }

    fn get(self: Any, comptime T: type) ?T {
        if (self.tag != id(T)) return null;
        return @as(*const T, @ptrCast(@alignCast(self.ptr))).*;
    }

    fn score(self: Any) usize {
        if (self.get(usize)) |n| return n;
        if (self.get(bool)) |b| return @intFromBool(b);
        return self.get([]const u8).?.len;
    }
};
pub fn main(init: std.process.Init) !void {
    const alloc = init.gpa;
    const io = init.io;
    const keys = try Io.Dir.cwd().readFileAlloc(io, "keys", alloc, .unlimited);
    defer alloc.free(keys);
    const n: usize = 17;
    const flag = true;
    const s: []const u8 = "abc";
    const vals = [_]Any{ Any.init(usize, &n), Any.init(bool, &flag), Any.init([]const u8, &s) };
    const start = Io.Clock.awake.now(io).nanoseconds;
    const Inner = std.StringHashMap(Any);
    var outer = std.StringHashMap(Inner).init(alloc);
    defer outer.deinit();
    try outer.ensureTotalCapacity(1024);
    for (0..1024) |i| {
        var inner = Inner.init(alloc);
        try inner.ensureTotalCapacity(128);
        for (0..128) |j| try inner.put(keys[j * 8 .. j * 8 + 8], vals[(i + j) % 3]);
        try outer.put(keys[i * 8 .. i * 8 + 8], inner);
    }
    const built = Io.Clock.awake.now(io).nanoseconds;
    var sum: usize = 0;
    for (0..32) |r| {
        for (0..131072) |k| {
            const i = (k * 7919 + r) % 1024;
            const j = (k / 1024 + r) % 129;
            const inner = outer.getPtr(keys[i * 8 .. i * 8 + 8]).?;
            if (inner.get(keys[j * 8 .. j * 8 + 8])) |v| sum += v.score();
        }
    }
    const done = Io.Clock.awake.now(io).nanoseconds;
    var buf: [256]u8 = undefined;
    var w = Io.File.stdout().writer(io, &buf);
    try w.interface.print("{d} {d} {d}\n", .{ sum, @divTrunc(built - start, 1000), @divTrunc(done - built, 1000) });
    try w.interface.flush();
    var it = outer.valueIterator();
    while (it.next()) |p| p.deinit();
}
