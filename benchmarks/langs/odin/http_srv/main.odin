// Idiomatic Odin HTTP/1.1 benchmark server (core:net + core:thread).
// Usage: http_srv_odin <threads> [port]
package main

import "core:fmt"
import "core:net"
import "core:os"
import "core:strconv"
import "core:strings"
import "core:sync"
import "core:thread"

QUEUE_CAP :: 64

FdQueue :: struct {
	fds:   [QUEUE_CAP]net.TCP_Socket,
	head:  int,
	tail:  int,
	count: int,
	mu:    sync.Mutex,
	not_empty: sync.Cond,
	not_full:  sync.Cond,
}

g_queue: FdQueue

queue_push :: proc(q: ^FdQueue, s: net.TCP_Socket) {
	sync.mutex_lock(&q.mu)
	for q.count == QUEUE_CAP {
		sync.cond_wait(&q.not_full, &q.mu)
	}
	q.fds[q.tail] = s
	q.tail = (q.tail + 1) % QUEUE_CAP
	q.count += 1
	sync.cond_signal(&q.not_empty)
	sync.mutex_unlock(&q.mu)
}

queue_pop :: proc(q: ^FdQueue) -> net.TCP_Socket {
	sync.mutex_lock(&q.mu)
	for q.count == 0 {
		sync.cond_wait(&q.not_empty, &q.mu)
	}
	s := q.fds[q.head]
	q.head = (q.head + 1) % QUEUE_CAP
	q.count -= 1
	sync.cond_signal(&q.not_full)
	sync.mutex_unlock(&q.mu)
	return s
}

RESP_OK_KA :: "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok"
RESP_OK_CLOSE :: "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"
RESP_404 :: "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nnot found"

handle_conn :: proc(sock: net.TCP_Socket) {
	defer net.close(sock)
	_ = net.set_option(sock, .TCP_Nodelay, true)
	buf: [8192]u8
	for {
		used := 0
		head_end := -1
		for used < len(buf) {
			n, err := net.recv_tcp(sock, buf[used:])
			if err != nil || n <= 0 do return
			used += n
			if idx := strings.index(string(buf[:used]), "\r\n\r\n"); idx >= 0 {
				head_end = idx + 4
				break
			}
		}
		if head_end < 0 do return
		req := string(buf[:head_end])
		keep_alive := !strings.contains(req, "Connection: close") && !strings.contains(req, "connection: close")
		resp: string
		if strings.has_prefix(req, "GET /healthz ") {
			resp = keep_alive ? RESP_OK_KA : RESP_OK_CLOSE
		} else {
			resp = RESP_404
			keep_alive = false
		}
		data := transmute([]u8)resp
		sent := 0
		for sent < len(data) {
			w, werr := net.send_tcp(sock, data[sent:])
			if werr != nil || w <= 0 do return
			sent += w
		}
		if !keep_alive do return
	}
}

worker_proc :: proc(t: ^thread.Thread) {
	for {
		sock := queue_pop(&g_queue)
		handle_conn(sock)
	}
}

main :: proc() {
	threads := 4
	port := 0
	if len(os.args) >= 2 {
		if v, ok := strconv.parse_int(os.args[1]); ok && v > 0 do threads = v
	}
	if len(os.args) >= 3 {
		if v, ok := strconv.parse_int(os.args[2]); ok && v >= 0 do port = v
	}

	ep := net.Endpoint{
		address = net.IP4_Loopback,
		port    = port,
	}
	listen_sock, lerr := net.listen_tcp(ep, 512)
	if lerr != nil {
		fmt.eprintln("error: listen_tcp failed:", lerr)
		os.exit(1)
	}
	defer net.close(listen_sock)

	bound_ep, berr := net.bound_endpoint(listen_sock)
	if berr != nil {
		fmt.eprintln("error: bound_endpoint failed:", berr)
		os.exit(1)
	}

	for _ in 0 ..< threads {
		t := thread.create(worker_proc)
		thread.start(t)
	}

	fmt.printf("READY %d\n", bound_ep.port)
	os.flush(os.stdout)

	for {
		client, _, aerr := net.accept_tcp(listen_sock)
		if aerr != nil do break
		queue_push(&g_queue, client)
	}
}
