const std = @import("std");
const json = std.json;

fn checksum(bytes: []const u8) u64 {
    var hash: u64 = 0xcbf29ce484222325;
    for (bytes) |byte| hash = (hash ^ byte) *% 0x100000001b3;
    return hash;
}

pub fn main(init: std.process.Init) !void {
    const alloc = init.arena.allocator();
    var args = try init.minimal.args.iterateAllocator(alloc);
    _ = args.next();
    const name = args.next() orelse return error.MissingName;
    if (!std.mem.eql(u8, name, "json-serde")) return error.InvalidBenchmark;
    const path = args.next() orelse return error.MissingPath;
    const n = try std.fmt.parseInt(usize, args.next() orelse return error.MissingSize, 10);
    const input = try std.Io.Dir.cwd().readFileAlloc(init.io, path, alloc, .unlimited);
    const single_sum = first: {
        var arena = std.heap.ArenaAllocator.init(init.gpa);
        defer arena.deinit();
        const tmp = arena.allocator();
        const single = try json.parseFromSliceLeaky(json.Value, tmp, input, .{});
        break :first checksum(try json.Stringify.valueAlloc(tmp, single, .{}));
    };
    const docs = try alloc.alloc(json.Value, n);
    for (docs) |*doc| doc.* = try json.parseFromSliceLeaky(json.Value, alloc, input, .{});
    const array = try json.Stringify.valueAlloc(alloc, docs, .{});
    var buf: [128]u8 = undefined;
    var w = std.Io.File.stdout().writer(init.io, &buf);
    try w.interface.print("{d} {d}\n", .{ single_sum, checksum(array) });
    try w.interface.flush();
}
