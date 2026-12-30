// Idiomatic Zig 0.17.1 HTTP/1.1 benchmark server (std.http.Server + std.Io.net.Server).
// Usage: http_srv_zig <threads> [port]
const std = @import("std");
const Io = std.Io;
const net = Io.net;

fn handleConn(io: Io, stream: net.Stream) void {
    defer stream.close(io);
    var rbuf: [8192]u8 = undefined;
    var wbuf: [4096]u8 = undefined;
    var reader = stream.reader(io, &rbuf);
    var writer = stream.writer(io, &wbuf);
    var server = std.http.Server.init(&reader.interface, &writer.interface);

    while (true) {
        var req = server.receiveHead() catch break;
        if (std.mem.eql(u8, req.head.target, "/healthz")) {
            req.respond("ok", .{
                .extra_headers = &.{
                    .{ .name = "content-type", .value = "text/plain" },
                },
            }) catch break;
        } else {
            req.respond("not found", .{
                .status = .not_found,
            }) catch break;
        }
        if (!req.head.keep_alive) break;
    }
}

pub fn main(init: std.process.Init) !void {
    const gpa = init.gpa;
    var args_it = try init.minimal.args.iterateAllocator(gpa);
    defer args_it.deinit();
    _ = args_it.next();
    const threads_s = args_it.next() orelse "4";
    const port_s = args_it.next() orelse "0";
    const threads = @max(std.fmt.parseInt(usize, threads_s, 10) catch 4, 1);
    const port = std.fmt.parseInt(u16, port_s, 10) catch 0;

    // Honor requested worker count explicitly via Io.Threaded limits.
    var threaded: Io.Threaded = .init(gpa, .{
        .environ = init.minimal.environ,
        .async_limit = .limited(threads),
        .concurrent_limit = .limited(threads),
    });
    defer threaded.deinit();
    const io = threaded.io();

    const addr: net.IpAddress = .{ .ip4 = .{ .bytes = .{ 127, 0, 0, 1 }, .port = port } };
    var srv = try addr.listen(io, .{ .reuse_address = true });
    defer srv.deinit(io);

    const bound_port = srv.socket.address.getPort();
    var out_buf: [128]u8 = undefined;
    var out = Io.File.stdout().writer(io, &out_buf);
    try out.interface.print("READY {d}\n", .{bound_port});
    try out.interface.flush();

    var group: Io.Group = .init;
    defer group.cancel(io);

    while (true) {
        const stream = srv.accept(io) catch break;
        group.async(io, handleConn, .{ io, stream });
    }
}
