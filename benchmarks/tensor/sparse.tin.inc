// Generated variants use the same score table, routing order and weights.
import t "ml/tensor"
import p "ml/tensor/packed"
import vec "std/vec"
import io "std/io"
import proc "std/process"
import env "std/env"
import num "std/num"
import strbuf "std/strbuf"
// IMPORTS

fun dimension(i: usize) -> usize {
    arg := env.arg(i)!;
    return num.parse_uint[usize](&arg,10)!;
}

fun report(times: [usize;17]) {
    for i in 0..17 {
        line := strbuf.new();
        strbuf.push_dec[usize](&!line,times[i]);
        io.println(strbuf.as_slice(&line))!;
    }
}

fun expert(token: usize, count: usize, skew: usize) -> usize {
    if skew == 1 && token%8 != 7 { return 0; }
    return token%(count/2)*2;
}

fun prepare(k: usize, n: usize, e: usize, table: &!Slice[f32]) -> p.Right[t.Block]<out> {
    for i in 0..n {
        for j in 0..k { table[i*k+j] = @cast(f32,e+1+i%3); }
    }
    view := t.row_major[f32](t.readonly(table),n,k)!;
    return p.projection[t.Block](&view)<out>!;
}

fun verify(output: &Slice[f32], selected: &Slice[usize], m: usize, k: usize, n: usize, count: usize, skew: usize) {
    for i in 0..m {
        e := expert(i,count,skew);
        if selected[i*2]!=e || selected[i*2+1]!=e+1 { @panic("expert IDs"); }
        for j in 0..n {
            expected := @cast(f32,(i+1)*k)*(@cast(f32,e+1+j%3)+0.25);
            if output[i*n+j] != expected { @panic("routed product"); }
        }
    }
}

fun route(m: usize, k: usize, n: usize, count: usize, skew: usize) {
    times: [usize;17] = [0;17];
    start := proc.clock_ms();
    weights := vec.new[p.Right[t.Block]]();
    table := vec.alloc[f32](k*n)!;
    for e in 0..count { vec.push(&!weights,prepare(k,n,e,&!table))!; }
    tokens := vec.alloc[f32](m*k)!;
    scores := vec.alloc[f32](m*count)!;
    for i in 0..m {
        for j in 0..k { tokens[i*k+j] = @cast(f32,i+1); }
        e := expert(i,count,skew);
        for j in 0..count { scores[i*count+j] = 0.0; }
        scores[i*count+e] = 3.0;
        scores[i*count+e+1] = 1.0;
    }
    logits: &Slice[f32] = &scores;
    pair := vec.alloc[usize](2)!;
    selected := vec.alloc[usize](m*2)!;
    ids := vec.alloc[usize](m*2)!;
    scales := vec.alloc[f32](m*2)!;
    input := vec.alloc[f32](m*2*k)!;
    output := vec.alloc[f32](m*n)!;
    // SETUP
    times[0] = proc.clock_ms()-start;
    for rep in 1..17 {
        begin := proc.clock_ms();
        for i in 0..m {
            row := logits[i*count..i*count+count];
            // SELECT
            selected[i*2] = pair[0];
            selected[i*2+1] = pair[1];
        }
        for i in 0..output.len { output[i] = 0.0; }
        pos: usize = 0;
        for e in 0..count {
            offset := pos;
            for j in 0..selected.len {
                if selected[j] == e {
                    ids[pos] = j/2;
                    scales[pos] = 0.75;
                    if j%2 == 1 { scales[pos] = 0.25; }
                    pos = pos+1;
                }
            }
            rows := pos-offset;
            // BUCKET
        }
        // RUN
        times[rep] = proc.clock_ms()-begin;
        verify(&output,&selected,m,k,n,count,skew);
    }
    report(times);
}

fun main() {
    route(dimension(0),dimension(1),dimension(2),dimension(3),dimension(4));
    _retained := proc.clock_ms();
}
