fun dimension(i: usize) -> usize {
    arg := env.arg(i)!;
    return num.parse_uint[usize](&arg,10)!;
}

fun main() {
    workload(dimension(0),dimension(1),dimension(2),dimension(3),dimension(4));
    _retained := proc.clock_ms();
}

fun workload(m: usize, n: usize, hidden: usize, width: usize, rotary: usize) {
    times: [usize;17] = [0;17];
    begin := proc.clock_ms();
    input := vec.alloc[f32](m*n)!;
    output := vec.alloc[f32](m*n)!;
    for i in 0..input.len { input[i] = (@cast(f32,i%37)-18.0)/19.0; }
    data: &Slice[f32] = &input;
    // SETUP
    times[0] = proc.clock_ms()-begin;
    for rep in 1..17 {
        start := proc.clock_ms();
        // CALL
        times[rep] = proc.clock_ms()-start;
    }
    // READ
    expected := vec.alloc[f32](n)!;
    for i in 0..m {
        row := data[i*n..i*n+n];
        d.swiglu_into(row,row,&!expected)!;
        for j in 0..n {
            if output[i*n+j]!=expected[j] { @panic("swiglu"); }
        }
    }
    report(times);
}
