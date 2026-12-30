// File I/O and little-endian decoding are measured independently.
fun decode(raw: &Slice[u8], words: &!Slice[u16]) {
    if raw.len != words.len*2 { @panic("checkpoint size"); }
    for i in 0..words.len {
        words[i] = @cast(u16,raw[i*2]) | (@cast(u16,raw[i*2+1]) << 8);
    }
}

fun duration(ns: usize) {
    line := strbuf.new();
    strbuf.push_dec[usize](&!line,ns);
    io.println(strbuf.as_slice(&line))!;
}

fun lookup(m: usize, k: usize, n: usize) {
    times: [usize;17] = [0;17];
    start := proc.clock_ms();
    raw := fs.read_file("build/sparse-embedding.bf16")!;
    loaded := proc.clock_ms();
    words := vec.alloc[u16](k*n)!;
    decode(&raw,&!words);
    decoded := proc.clock_ms();
    weights := p.projection_bf16(&words,n,k)!;
    packed := proc.clock_ms();
    // COPY
    ids := vec.alloc[usize](m)!;
    output := vec.alloc[f32](m*k)!;
    dst := t.row_major_mut[f32](&!output,m,k)!;
    times[0] = proc.clock_ms()-start;
    for rep in 1..17 {
        for i in 0..m { ids[i] = (rep*7717+i*9391)%n; }
        begin := proc.clock_ms();
        // LOOKUP
        times[rep] = proc.clock_ms()-begin;
        for i in 0..m {
            for j in 0..k {
                expected := @cast(u32,words[ids[i]*k+j]) << 16;
                if s.to_bits(s.splat(output[i*k+j]))[0]!=expected { @panic("embedding"); }
            }
        }
    }
    report(times);
    duration(loaded-start);
    duration(decoded-loaded);
    duration(packed-decoded);
}

fun main() {
    lookup(dimension(0),dimension(1),dimension(2));
    _retained := proc.clock_ms();
}
