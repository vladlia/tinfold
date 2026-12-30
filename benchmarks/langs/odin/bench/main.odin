// Cross-language CPU benchmark suite — Odin implementation.
// Usage: bench_odin <bench_name> <fixtures_dir>
package main

import "core:compress/deflate"
import "core:container/bit_array"
import "core:crypto/ecdsa"
import "core:crypto/hash"
import "core:crypto/rsa"
import "core:crypto/sha2"
import "core:encoding/endian"
import "core:encoding/json"
import "core:fmt"
import chash "core:hash"
import "core:math/bits"
import "core:mem"
import vmem "core:mem/virtual"
import "core:net"
import "core:os"
import "core:slice"
import "core:strconv"
import "core:strings"
import "core:time"
import "core:unicode/utf8"

FNV_OFFSET :: u64(0xcbf29ce484222325)
FNV_PRIME :: u64(0x100000001b3)

fnv_byte :: #force_inline proc(h: u64, b: u8) -> u64 {
	return (h ~ u64(b)) * FNV_PRIME
}

fnv_bytes :: proc(h: u64, data: []u8) -> u64 {
	acc := h
	for b in data {
		acc = (acc ~ u64(b)) * FNV_PRIME
	}
	return acc
}

fnv_str :: proc(h: u64, s: string) -> u64 {
	return fnv_bytes(h, transmute([]u8)s)
}

fnv_u64 :: proc(h: u64, v: u64) -> u64 {
	acc := h
	for i in u64(0) ..< 8 {
		acc = fnv_byte(acc, u8((v >> (i * 8)) & 0xff))
	}
	return acc
}

xorshift64 :: #force_inline proc(x: u64) -> u64 {
	s := x ~ (x << 13)
	s = s ~ (s >> 7)
	return s ~ (s << 17)
}

die :: proc(msg: string) {
	fmt.eprintln("error:", msg)
	os.exit(1)
}

read_fixture :: proc(dir, name: string) -> []u8 {
	path := fmt.tprintf("%s/%s", dir, name)
	data, err := os.read_entire_file(path, context.allocator)
	if err != nil {
		die(fmt.tprintf("failed to read fixture: %s", path))
	}
	return data
}

print_result_u64 :: proc(name: string, elapsed_ns: i64, iters, work_units: int, unit: string, cs: u64) {
	fmt.printf("RESULT bench=%s elapsed_ns=%d iters=%d work_units=%d unit=%s checksum=%d\n",
		name, elapsed_ns, iters, work_units, unit, cs)
}

print_result_hex :: proc(name: string, elapsed_ns: i64, iters, work_units: int, unit: string, data: []u8) {
	fmt.printf("RESULT bench=%s elapsed_ns=%d iters=%d work_units=%d unit=%s checksum=",
		name, elapsed_ns, iters, work_units, unit)
	for b in data {
		fmt.printf("%02x", b)
	}
	fmt.println()
}

// --- 1.1 JSON ---

ApiItem :: struct {
	id:     i64,
	name:   string,
	active: bool,
	score:  f64,
	tags:   []string,
}

ApiDoc :: struct {
	version: i64,
	count:   i64,
	items:   []ApiItem,
}

Point4 :: struct {
	x: f64,
	y: f64,
	z: f64,
	w: f64,
}

hash_api_dom :: proc(root: json.Value) -> u64 {
	h := FNV_OFFSET
	obj := root.(json.Object)
	if v, ok := obj["version"]; ok {
		switch val in v {
		case json.Integer: h = fnv_u64(h, u64(val))
		case json.Float:   h = fnv_u64(h, u64(i64(val)))
		case json.Null, json.Boolean, json.String, json.Array, json.Object:
		}
	}
	if iv, ok := obj["items"]; ok {
		items := iv.(json.Array)
		h = fnv_u64(h, u64(len(items)))
		for item in items {
			io := item.(json.Object)
			if v, ok2 := io["id"]; ok2 {
				switch val in v {
				case json.Integer: h = fnv_u64(h, u64(val))
				case json.Float:   h = fnv_u64(h, u64(i64(val)))
				case json.Null, json.Boolean, json.String, json.Array, json.Object:
				}
			}
			if v, ok2 := io["name"]; ok2 {
				h = fnv_str(h, v.(json.String))
			}
			if v, ok2 := io["active"]; ok2 {
				h = fnv_byte(h, v.(json.Boolean) ? 1 : 0)
			}
			if v, ok2 := io["score"]; ok2 {
				f: f64 = 0
				switch val in v {
				case json.Float:   f = val
				case json.Integer: f = f64(val)
				case json.Null, json.Boolean, json.String, json.Array, json.Object:
				}
				h = fnv_u64(h, transmute(u64)f)
			}
			if tv, ok2 := io["tags"]; ok2 {
				for t in tv.(json.Array) {
					h = fnv_str(h, t.(json.String))
				}
			}
		}
	}
	return h
}

hash_api_typed :: proc(doc: ^ApiDoc) -> u64 {
	h := FNV_OFFSET
	h = fnv_u64(h, u64(doc.version))
	h = fnv_u64(h, u64(len(doc.items)))
	for &item in doc.items {
		h = fnv_u64(h, u64(item.id))
		h = fnv_str(h, item.name)
		h = fnv_byte(h, item.active ? 1 : 0)
		h = fnv_u64(h, transmute(u64)item.score)
		for t in item.tags {
			h = fnv_str(h, t)
		}
	}
	return h
}

bench_json_dom :: proc(dir: string) {
	raw := read_fixture(dir, "api.json")
	defer delete(raw)
	warmup :: 5
	iters :: 60
	arena: vmem.Arena
	_ = vmem.arena_init_growing(&arena)
	defer vmem.arena_destroy(&arena)
	alloc := vmem.arena_allocator(&arena)

	last_h: u64 = 0
	for _ in 0 ..< warmup {
		vmem.arena_free_all(&arena)
		val, err := json.parse(raw, .JSON, true, alloc)
		if err != nil do die("json_dom parse failed")
		last_h = hash_api_dom(val)
	}
	acc: u64 = 0
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		vmem.arena_free_all(&arena)
		val, err := json.parse(raw, .JSON, true, alloc)
		if err != nil do die("json_dom parse failed")
		last_h = hash_api_dom(val)
		acc ~= last_h
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("json_dom", dt, iters, len(raw), "bytes", last_h ~ acc)
}

bench_json_typed :: proc(dir: string) {
	raw := read_fixture(dir, "api.json")
	defer delete(raw)
	warmup :: 5
	iters :: 60
	arena: vmem.Arena
	_ = vmem.arena_init_growing(&arena)
	defer vmem.arena_destroy(&arena)
	alloc := vmem.arena_allocator(&arena)

	last_h: u64 = 0
	for _ in 0 ..< warmup {
		vmem.arena_free_all(&arena)
		doc: ApiDoc
		err := json.unmarshal(raw, &doc, .JSON, alloc)
		if err != nil do die("json_typed unmarshal failed")
		last_h = hash_api_typed(&doc)
		out, merr := json.marshal(doc, {}, alloc)
		if merr != nil || len(out) < 1000 do die("json_typed marshal failed")
	}
	acc: u64 = 0
	last_out: []u8
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		vmem.arena_free_all(&arena)
		doc: ApiDoc
		err := json.unmarshal(raw, &doc, .JSON, alloc)
		if err != nil do die("json_typed unmarshal failed")
		last_h = hash_api_typed(&doc)
		out, merr := json.marshal(doc, {}, alloc)
		if merr != nil do die("json_typed marshal failed")
		last_out = out
		acc ~= last_h
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	// Verify serialized JSON round-trips to identical structural hash (outside timing)
	rt: ApiDoc
	if json.unmarshal(last_out, &rt, .JSON, alloc) != nil do die("json_typed roundtrip failed")
	if hash_api_typed(&rt) != last_h do die("json_typed roundtrip mismatch")
	print_result_u64("json_typed", dt, iters, len(raw), "bytes", last_h ~ acc)
}

bench_json_floats :: proc(dir: string) {
	raw := read_fixture(dir, "floats.json")
	defer delete(raw)
	warmup :: 3
	iters :: 40
	arena: vmem.Arena
	_ = vmem.arena_init_growing(&arena)
	defer vmem.arena_destroy(&arena)
	alloc := vmem.arena_allocator(&arena)

	last_h: u64 = 0
	for _ in 0 ..< warmup {
		vmem.arena_free_all(&arena)
		pts: []Point4
		if json.unmarshal(raw, &pts, .JSON, alloc) != nil do die("json_floats failed")
		h: u64 = 0
		for p in pts {
			h ~= (transmute(u64)p.x) ~ (transmute(u64)p.y) ~ (transmute(u64)p.z) ~ (transmute(u64)p.w)
		}
		last_h = h ~ u64(len(pts))
	}
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		vmem.arena_free_all(&arena)
		pts: []Point4
		if json.unmarshal(raw, &pts, .JSON, alloc) != nil do die("json_floats failed")
		h: u64 = 0
		for p in pts {
			h ~= (transmute(u64)p.x) ~ (transmute(u64)p.y) ~ (transmute(u64)p.z) ~ (transmute(u64)p.w)
		}
		last_h = h ~ u64(len(pts))
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("json_floats", dt, iters, len(raw), "bytes", last_h)
}

bench_json_strings :: proc(dir: string) {
	raw := read_fixture(dir, "strings.json")
	defer delete(raw)
	warmup :: 3
	iters :: 40
	arena: vmem.Arena
	_ = vmem.arena_init_growing(&arena)
	defer vmem.arena_destroy(&arena)
	alloc := vmem.arena_allocator(&arena)

	last_h: u64 = 0
	for _ in 0 ..< warmup {
		vmem.arena_free_all(&arena)
		arr: []string
		if json.unmarshal(raw, &arr, .JSON, alloc) != nil do die("json_strings failed")
		h := FNV_OFFSET
		for s in arr do h = fnv_str(h, s)
		last_h = h
	}
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		vmem.arena_free_all(&arena)
		arr: []string
		if json.unmarshal(raw, &arr, .JSON, alloc) != nil do die("json_strings failed")
		h := FNV_OFFSET
		for s in arr do h = fnv_str(h, s)
		last_h = h
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("json_strings", dt, iters, len(raw), "bytes", last_h)
}

// --- 1.2 Sort ---

fill_sort_input :: proc(dst: []u64, kind: int) {
	n := len(dst)
	if kind == 0 {
		s := u64(0x123456789abcdef0)
		for i in 0 ..< n {
			s = xorshift64(s)
			dst[i] = s
		}
	} else if kind == 1 {
		for i in 0 ..< n do dst[i] = u64(i)
		s := u64(0xfeedfacecafebeef)
		for _ in 0 ..< (n / 100) {
			s = xorshift64(s)
			a := int(s % u64(n))
			s = xorshift64(s)
			b := int(s % u64(n))
			dst[a], dst[b] = dst[b], dst[a]
		}
	} else {
		s := u64(0x0123456789abcdef)
		for i in 0 ..< n {
			s = xorshift64(s)
			dst[i] = s & 15
		}
	}
}

verify_sorted :: proc(data: []u64) -> u64 {
	acc: u64 = 0
	for v, i in data {
		if i > 0 && v < data[i - 1] do die("sort verification failed")
		acc = bits.rotate_left64(acc, 1) ~ v
	}
	return acc
}

bench_sort :: proc(name: string, kind: int) {
	n :: 4_000_000
	orig := make([]u64, n)
	defer delete(orig)
	work := make([]u64, n)
	defer delete(work)
	fill_sort_input(orig, kind)

	copy(work, orig)
	slice.sort(work)
	_ = verify_sorted(work)

	iters :: 3
	total_ns: i64 = 0
	cs: u64 = 0
	for _ in 0 ..< iters {
		copy(work, orig)
		t0 := time.tick_now()
		slice.sort(work)
		total_ns += time.duration_nanoseconds(time.tick_since(t0))
		cs = verify_sorted(work)
	}
	print_result_u64(name, total_ns, iters, n, "items", cs)
}

// --- 1.3 HashMap ---

bench_map_u64 :: proc() {
	n :: 2_000_000
	iters :: 3
	cs: u64 = 0
	run_once :: proc() -> u64 {
		m := make(map[u64]u64)
		defer delete(m)
		s := u64(0x9e3779b97f4a7c15)
		for i in 0 ..< n {
			s = xorshift64(s)
			m[s & 0x7ffff] = u64(i)
		}
		sum: u64 = 0
		s = u64(0x9e3779b97f4a7c15)
		for _ in 0 ..< n {
			s = xorshift64(s)
			if v, ok := m[s & 0x7ffff]; ok {
				sum += v
			}
		}
		return sum ~ (u64(len(m)) * u64(0x9e3779b97f4a7c15))
	}
	_ = run_once()
	t0 := time.tick_now()
	for _ in 0 ..< iters do cs = run_once()
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("map_u64", dt, iters, n * 2, "ops", cs)
}

bench_map_str :: proc() {
	n :: 200_000
	key_len :: 24
	key_buf := make([]u8, n * key_len)
	defer delete(key_buf)
	hex := "0123456789abcdef"
	s := u64(0x1122334455667788)
	for i in 0 ..< n {
		s = xorshift64(s)
		p := key_buf[i * key_len : (i + 1) * key_len]
		p[0] = 'k'; p[1] = 'e'; p[2] = 'y'; p[3] = '_'
		for j in 0 ..< 16 {
			p[4 + j] = hex[(s >> u64((15 - j) * 4)) & 15]
		}
		p[20] = '_'
		p[21] = hex[(i >> 8) & 15]
		p[22] = hex[(i >> 4) & 15]
		p[23] = hex[i & 15]
	}
	run_once :: proc(kb: []u8) -> u64 {
		m := make(map[string]u64)
		defer delete(m)
		for i in 0 ..< n {
			k := string(kb[i * key_len : (i + 1) * key_len])
			m[k] = u64(i)
		}
		sum: u64 = 0
		for i in 0 ..< n {
			k := string(kb[i * key_len : (i + 1) * key_len])
			if v, ok := m[k]; ok do sum += v
		}
		return sum ~ (u64(len(m)) * u64(0x9e3779b97f4a7c15))
	}
	_ = run_once(key_buf)
	iters :: 5
	cs: u64 = 0
	t0 := time.tick_now()
	for _ in 0 ..< iters do cs = run_once(key_buf)
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("map_str", dt, iters, n * 2, "ops", cs)
}

// --- 1.4 Strings, UTF-8, Float parse, Int format ---

count_matches :: proc(text, needle: string) -> u64 {
	pos := 0
	count: u64 = 0
	offset_sum: u64 = 0
	for pos < len(text) {
		idx := strings.index(text[pos:], needle)
		if idx < 0 do break
		abs := pos + idx
		count += 1
		offset_sum += u64(abs)
		pos = abs + len(needle)
	}
	return offset_sum ~ (count << 32)
}

bench_str_search :: proc(dir: string) {
	raw := read_fixture(dir, "text_4m.txt")
	defer delete(raw)
	text := string(raw)
	needle := "TINFOLD_MARK"
	cs: u64 = 0
	for _ in 0 ..< 2 do cs = count_matches(text, needle)
	iters :: 30
	t0 := time.tick_now()
	for _ in 0 ..< iters do cs = count_matches(text, needle)
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("str_search", dt, iters, len(raw), "bytes", cs)
}

bench_utf8_validate :: proc(dir: string) {
	raw := read_fixture(dir, "text_4m.txt")
	defer delete(raw)
	text := string(raw)
	for _ in 0 ..< 2 {
		if !utf8.valid_string(text) do die("invalid utf8")
	}
	iters :: 50
	valid: u64 = 0
	t0 := time.tick_now()
	for i in 0 ..< iters {
		if utf8.valid_string(text[:len(text) - (i & 0)]) {
			valid += u64(len(text))
		}
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("utf8_validate", dt, iters, len(raw), "bytes", valid)
}

bench_float_parse :: proc(dir: string) {
	raw := read_fixture(dir, "floats_200k.txt")
	defer delete(raw)
	lines := strings.split(string(raw), "\n")
	defer delete(lines)
	nonempty := make([dynamic]string, 0, len(lines))
	defer delete(nonempty)
	for l in lines {
		if len(l) > 0 do append(&nonempty, l)
	}
	n := len(nonempty)
	iters :: 5
	cs: u64 = 0
	{
		h: u64 = 0
		for l in nonempty {
			f, ok := strconv.parse_f64(l)
			if !ok do die("float parse failed")
			h ~= transmute(u64)f
		}
		cs = h
	}
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		h: u64 = 0
		for l in nonempty {
			f, ok := strconv.parse_f64(l)
			if !ok do die("float parse failed")
			h ~= transmute(u64)f
		}
		cs = h
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("float_parse", dt, iters, n, "ops", cs)
}

bench_fmt_ints :: proc() {
	n :: 500_000
	iters :: 5
	out := make([]u8, n * 22)
	defer delete(out)
	cs: u64 = 0
	run_once :: proc(buf: []u8) -> u64 {
		pos := 0
		s := u64(0xabcdef0123456789)
		for _ in 0 ..< n {
			s = xorshift64(s)
			wrote := strconv.write_uint(buf[pos:], s, 10)
			pos += len(wrote)
			buf[pos] = '\n'
			pos += 1
		}
		return fnv_bytes(FNV_OFFSET, buf[:pos])
	}
	_ = run_once(out)
	t0 := time.tick_now()
	for _ in 0 ..< iters do cs = run_once(out)
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("fmt_ints", dt, iters, n, "ops", cs)
}

// --- 1.5 Arena & Packed Bitset ---

Node32 :: struct {
	val:   u64,
	left:  i32,
	right: i32,
	pad0:  u64,
	pad1:  u64,
}

bench_arena_graph :: proc() {
	n :: 200_000
	iters :: 15
	arena: vmem.Arena
	_ = vmem.arena_init_growing(&arena)
	defer vmem.arena_destroy(&arena)
	alloc := vmem.arena_allocator(&arena)

	run_once :: proc(a: ^vmem.Arena, alloc: mem.Allocator) -> u64 {
		vmem.arena_free_all(a)
		nodes := make([]Node32, n, alloc)
		for i in 0 ..< n {
			nodes[i] = Node32{
				val   = u64(i * 3 + 1),
				left  = (2 * i + 1 < n) ? i32(2 * i + 1) : -1,
				right = (2 * i + 2 < n) ? i32(2 * i + 2) : -1,
				pad0  = u64(i),
				pad1  = 0,
			}
		}
		sum: u64 = 0
		for &nd in nodes {
			sum += nd.val
			if nd.left >= 0 do sum += nodes[nd.left].val
			if nd.right >= 0 do sum += nodes[nd.right].val
		}
		return sum
	}
	_ = run_once(&arena, alloc)
	cs: u64 = 0
	t0 := time.tick_now()
	for _ in 0 ..< iters do cs = run_once(&arena, alloc)
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("arena_graph", dt, iters, n, "items", cs)
}

sieve_bitset :: proc(n: int) -> u64 {
	ba, ok := bit_array.create(n)
	if !ok do die("oom")
	defer bit_array.destroy(ba)
	for p := 2; p * p <= n; p += 1 {
		if !bit_array.get(ba, p) {
			for m := p * p; m <= n; m += p {
				bit_array.set(ba, m)
			}
		}
	}
	count: u64 = 0
	for i := 2; i <= n; i += 1 {
		if !bit_array.get(ba, i) do count += 1
	}
	return count
}

bench_bitset_sieve :: proc() {
	n :: 50_000_000
	iters :: 3
	_ = sieve_bitset(n)
	cs: u64 = 0
	t0 := time.tick_now()
	for _ in 0 ..< iters do cs = sieve_bitset(n)
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("bitset_sieve", dt, iters, n, "items", cs)
}

// --- 2.1 SHA-256 & SHA-512 ---

sha256_sum :: proc(data, dst: []u8) {
	ctx: sha2.Context_256
	sha2.init_256(&ctx)
	sha2.update(&ctx, data)
	sha2.final(&ctx, dst)
}

sha512_sum :: proc(data, dst: []u8) {
	ctx: sha2.Context_512
	sha2.init_512(&ctx)
	sha2.update(&ctx, data)
	sha2.final(&ctx, dst)
}

bench_sha256_bulk :: proc() {
	n :: 64 * 1024 * 1024
	iters :: 5
	buf := make([]u8, n)
	defer delete(buf)
	for i in 0 ..< n do buf[i] = u8((i * 31 + 17) & 0xff)
	d: [32]u8
	sha256_sum(buf, d[:])
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		sha256_sum(buf, d[:])
		buf[0] ~= d[0]
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_hex("sha256_bulk", dt, iters, n, "bytes", d[:])
}

bench_sha256_small :: proc() {
	n :: 200_000
	iters :: 3
	msg: [64]u8
	for i in 0 ..< 64 do msg[i] = u8(i)
	{
		tmp := msg
		d: [32]u8
		for _ in 0 ..< 1000 {
			sha256_sum(tmp[:], d[:])
			copy(tmp[:32], d[:])
		}
	}
	last: [32]u8
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		tmp := msg
		for _ in 0 ..< n {
			sha256_sum(tmp[:], last[:])
			copy(tmp[:32], last[:])
		}
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_hex("sha256_small", dt, iters, n, "ops", last[:])
}

bench_sha512_bulk :: proc() {
	n :: 64 * 1024 * 1024
	iters :: 5
	buf := make([]u8, n)
	defer delete(buf)
	for i in 0 ..< n do buf[i] = u8((i * 31 + 17) & 0xff)
	d: [64]u8
	sha512_sum(buf, d[:])
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		sha512_sum(buf, d[:])
		buf[0] ~= d[0]
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_hex("sha512_bulk", dt, iters, n, "bytes", d[:])
}

// --- 2.2 Crypto Verify (ECDSA P-256 & RSA-2048) ---

rd_u32 :: proc(data: []u8, pos: ^int) -> int {
	v, _ := endian.get_u32(data[pos^ : pos^ + 4], .Little)
	pos^ += 4
	return int(v)
}

rd_blob :: proc(data: []u8, pos: ^int) -> []u8 {
	l := rd_u32(data, pos)
	s := data[pos^ : pos^ + l]
	pos^ += l
	return s
}

bench_crypto_verify :: proc(dir: string, do_rsa: bool) {
	raw := read_fixture(dir, "crypto_vectors.bin")
	defer delete(raw)
	pos := 0
	ec_point := rd_blob(raw, &pos)
	_ = rd_blob(raw, &pos) // spki
	ec_count := rd_u32(raw, &pos)
	if ec_count > 16 do die("too many ec vectors")
	ec_msgs: [16][]u8
	ec_ders: [16][]u8
	for i in 0 ..< ec_count {
		ec_msgs[i] = rd_blob(raw, &pos)
		ec_ders[i] = rd_blob(raw, &pos)
		_ = rd_blob(raw, &pos) // raw64
	}
	rsa_n := rd_blob(raw, &pos)
	rsa_e := rd_blob(raw, &pos)
	_ = rd_blob(raw, &pos) // spki
	rsa_count := rd_u32(raw, &pos)
	if rsa_count > 16 do die("too many rsa vectors")
	rsa_msgs: [16][]u8
	rsa_sigs: [16][]u8
	for i in 0 ..< rsa_count {
		rsa_msgs[i] = rd_blob(raw, &pos)
		rsa_sigs[i] = rd_blob(raw, &pos)
	}

	if !do_rsa {
		pk: ecdsa.Public_Key
		if !ecdsa.public_key_set_bytes(&pk, .SECP256R1, ec_point) do die("ecdsa key parse failed")
		bad := slice.clone(ec_ders[0])
		defer delete(bad)
		bad[len(bad) - 1] ~= 1
		if ecdsa.verify_asn1(&pk, .SHA256, ec_msgs[0], bad) do die("ecdsa negative check failed")
		for i in 0 ..< 50 {
			idx := i % ec_count
			if !ecdsa.verify_asn1(&pk, .SHA256, ec_msgs[idx], ec_ders[idx]) do die("ecdsa warmup failed")
		}
		iters :: 1000
		ok: u64 = 0
		t0 := time.tick_now()
		for i in 0 ..< iters {
			idx := i % ec_count
			if ecdsa.verify_asn1(&pk, .SHA256, ec_msgs[idx], ec_ders[idx]) do ok += 1
		}
		dt := time.duration_nanoseconds(time.tick_since(t0))
		print_result_u64("ecdsa_p256", dt, 1, iters, "ops", ok)
	} else {
		pk: rsa.Public_Key
		if !rsa.public_key_set_bytes(&pk, rsa_n, rsa_e) do die("rsa key parse failed")
		bad := slice.clone(rsa_sigs[0])
		defer delete(bad)
		bad[len(bad) - 1] ~= 1
		if rsa.verify_pkcs1(&pk, .SHA256, rsa_msgs[0], bad) do die("rsa negative check failed")
		for i in 0 ..< 50 {
			idx := i % rsa_count
			if !rsa.verify_pkcs1(&pk, .SHA256, rsa_msgs[idx], rsa_sigs[idx]) do die("rsa warmup failed")
		}
		iters :: 2000
		ok: u64 = 0
		t0 := time.tick_now()
		for i in 0 ..< iters {
			idx := i % rsa_count
			if rsa.verify_pkcs1(&pk, .SHA256, rsa_msgs[idx], rsa_sigs[idx]) do ok += 1
		}
		dt := time.duration_nanoseconds(time.tick_since(t0))
		print_result_u64("rsa2048", dt, 1, iters, "ops", ok)
	}
}

// --- 3.1 URL Parse ---

bench_url_parse :: proc(dir: string) {
	raw := read_fixture(dir, "urls_500k.txt")
	defer delete(raw)
	lines := strings.split(string(raw), "\n")
	defer delete(lines)
	nonempty := make([dynamic]string, 0, len(lines))
	defer delete(nonempty)
	for l in lines {
		if len(l) > 0 do append(&nonempty, l)
	}
	n := len(nonempty)
	arena: vmem.Arena
	_ = vmem.arena_init_growing(&arena)
	defer vmem.arena_destroy(&arena)
	alloc := vmem.arena_allocator(&arena)

	run_once :: proc(urls: []string, a: ^vmem.Arena, alloc: mem.Allocator) -> u64 {
		h := FNV_OFFSET
		for u, i in urls {
			if (i & 1023) == 0 do vmem.arena_free_all(a)
			scheme, host_port, path, _, _ := net.split_url(u, alloc)
			sid := u8(scheme == "https" ? 2 : 1)
			port := u64(sid == 2 ? 443 : 80)
			host := host_port
			if colon := strings.last_index_byte(host_port, ':'); colon >= 0 {
				host = host_port[:colon]
				if p, ok := strconv.parse_u64(host_port[colon + 1:]); ok do port = p
			}
			h = fnv_byte(h, sid)
			h = fnv_u64(h, port)
			h = fnv_str(h, host)
			h = fnv_str(h, path)
		}
		return h
	}
	_ = run_once(nonempty[:], &arena, alloc)
	iters :: 5
	cs: u64 = 0
	t0 := time.tick_now()
	for _ in 0 ..< iters do cs = run_once(nonempty[:], &arena, alloc)
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("url_parse", dt, iters, n, "ops", cs)
}

bench_crc32_bulk :: proc() {
	n :: 64 * 1024 * 1024
	buf := make([]u8, n)
	defer delete(buf)
	for i in 0 ..< n do buf[i] = u8((i * 31 + 17) & 0xff)
	_ = chash.crc32(buf)
	iters :: 16
	sum: u32 = 0
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		sum = chash.crc32(buf)
		buf[0] ~= u8(sum & 0xff)
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	print_result_u64("crc32_bulk", dt, iters, n, "bytes", u64(sum))
}

bench_gzip_decompress :: proc(dir: string) {
	data := read_fixture(dir, "text_4m.txt.gz")
	defer delete(data)
	out := make([dynamic]u8, 0, 5 * 1024 * 1024)
	defer delete(out)
	if err := deflate.decompress_gzip_from_bytes(&out, data); err != nil do die("gzip warmup failed")
	out_len := len(out)
	iters :: 21
	acc: u64 = 0
	t0 := time.tick_now()
	for _ in 0 ..< iters {
		clear(&out)
		if err := deflate.decompress_gzip_from_bytes(&out, data); err != nil do die("gzip decompress failed")
		acc += u64(len(out)) + u64(out[0]) + u64(out[len(out) - 1])
	}
	dt := time.duration_nanoseconds(time.tick_since(t0))
	cs := fnv_bytes(FNV_OFFSET, out[:]) ~ acc
	print_result_u64("gzip_decompress", dt, iters, out_len, "bytes", cs)
}

main :: proc() {
	if len(os.args) < 3 do die("usage: bench_odin <bench_name> <fixtures_dir>")
	name := os.args[1]
	dir := os.args[2]

	switch name {
	case "json_dom":      bench_json_dom(dir)
	case "json_typed":    bench_json_typed(dir)
	case "json_floats":   bench_json_floats(dir)
	case "json_strings":  bench_json_strings(dir)
	case "sort_random":   bench_sort("sort_random", 0)
	case "sort_nearly":   bench_sort("sort_nearly", 1)
	case "sort_few":      bench_sort("sort_few", 2)
	case "map_u64":       bench_map_u64()
	case "map_str":       bench_map_str()
	case "str_search":    bench_str_search(dir)
	case "utf8_validate": bench_utf8_validate(dir)
	case "float_parse":   bench_float_parse(dir)
	case "fmt_ints":      bench_fmt_ints()
	case "arena_graph":   bench_arena_graph()
	case "bitset_sieve":  bench_bitset_sieve()
	case "gzip_decompress": bench_gzip_decompress(dir)
	case "crc32_bulk":    bench_crc32_bulk()
	case "sha256_bulk":   bench_sha256_bulk()
	case "sha256_small":  bench_sha256_small()
	case "sha512_bulk":   bench_sha512_bulk()
	case "ecdsa_p256":    bench_crypto_verify(dir, false)
	case "rsa2048":       bench_crypto_verify(dir, true)
	case "url_parse":     bench_url_parse(dir)
	case:                 die("unknown benchmark")
	}
}
