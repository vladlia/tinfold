const std = @import("std");
const Io = std.Io;
const net = Io.net;
const request_head = "POST /api HTTP/1.1\r\nHost:127.0.0.1\r\nContent-Type:application/json\r\nContent-Length:";
const response_head = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length:";
const json_start = "{\"value\":";
const workers = 4;

fn send(out: *Io.Writer, n: usize, request: bool) !void {
    const digits = std.math.log10_int(n) + @as(usize, 1);
    if (request) {
        try out.print(request_head ++ "{d}\r\n\r\n{s}{d}}}", .{ digits + json_start.len + 1, json_start, n });
    } else {
        try out.print(response_head ++ "{d}\r\n\r\n{d}", .{ digits, n });
    }
    try out.flush();
}

fn receive(in: *Io.Reader, request: bool) !usize {
    const prefix: []const u8 = if (request) request_head else response_head;
    if (!std.mem.eql(u8, try in.take(prefix.len), prefix)) return error.InvalidHeader;
    const len = try std.fmt.parseInt(usize, try in.takeDelimiterExclusive('\r'), 10);
    if (len == 0 or len > 256 or !std.mem.eql(u8, try in.take(4), "\r\n\r\n")) return error.InvalidLength;
    const body = try in.take(len);
    if (!request) return std.fmt.parseInt(usize, body, 10);
    if (len <= json_start.len or !std.mem.startsWith(u8, body, json_start) or body[len - 1] != '}') return error.InvalidJson;
    return std.fmt.parseInt(usize, body[json_start.len .. len - 1], 10);
}

fn worker(io: Io, stream: net.Stream, first: usize, end: usize, total: ?*usize) !void {
    defer stream.close(io);
    var input: [256]u8 = undefined;
    var output: [256]u8 = undefined;
    var reader = stream.reader(io, &input);
    var writer = stream.writer(io, &output);
    var sum: usize = 0;
    for (first..end) |i| {
        if (total != null) {
            try send(&writer.interface, i, true);
            const value = try receive(&reader.interface, false);
            if (value != i) return error.WrongResponse;
            sum += value;
        } else {
            const value = try receive(&reader.interface, true);
            try send(&writer.interface, value, false);
        }
    }
    if (total) |dest| dest.* = sum;
}

pub fn main(init: std.process.Init) !void {
    var args = try init.minimal.args.iterateAllocator(init.gpa);
    defer args.deinit();
    _ = args.next();
    const name = args.next() orelse return error.MissingName;
    const n = try std.fmt.parseInt(usize, args.next() orelse return error.MissingSize, 10);
    if (!std.mem.eql(u8, name, "http-server") or n == 0) return error.InvalidBenchmark;

    const io = init.io;
    const addr: net.IpAddress = .{ .ip4 = .{ .bytes = .{ 127, 0, 0, 1 }, .port = 0 } };
    var listener = try addr.listen(io, .{});
    defer listener.deinit(io);
    var threads: [2 * workers]std.Thread = undefined;
    var slots: [workers]usize = @splat(0);
    var started: usize = 0;
    errdefer for (threads[0..started]) |thread| thread.join();
    for (0..workers) |i| {
        const first = n * i / workers + 1;
        const end = n * (i + 1) / workers + 1;
        const client = try listener.socket.address.connect(io, .{ .mode = .stream });
        errdefer client.close(io);
        {
            const server = try listener.accept(io);
            errdefer server.close(io);
            threads[2 * i] = try std.Thread.spawn(.{}, worker, .{ io, server, first, end, null });
            started += 1;
        }
        threads[2 * i + 1] = try std.Thread.spawn(.{}, worker, .{ io, client, first, end, &slots[i] });
        started += 1;
    }
    for (threads) |thread| thread.join();
    started = 0;
    var total: usize = 0;
    for (slots) |sum| total += sum;
    var buf: [128]u8 = undefined;
    var w = Io.File.stdout().writer(io, &buf);
    try w.interface.print("{d}\n", .{total});
    try w.interface.flush();
}
