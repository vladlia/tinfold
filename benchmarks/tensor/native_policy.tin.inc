// Included by native.py for production runs without --tensor-test.
fun set_policy(name: &Slice[u8]) {
    all: &Slice[t.Backend] = [t.Backend.Auto];
    trace := cfg.Trace.Backend;
    if bytes.same[u8](name, "scalar") {
        cfg.configure([t.Backend.Scalar], [], t.Backend.Auto, trace)!;
    } else if bytes.same[u8](name, "vector") {
        cfg.configure(all, [t.Backend.Gpu, t.Backend.Sme2], t.Backend.Auto, trace)!;
    } else if bytes.same[u8](name, "cpu") {
        cfg.configure(all, [t.Backend.Gpu], t.Backend.Auto, trace)!;
    } else if bytes.same[u8](name, "no_sme") {
        cfg.configure(all, [t.Backend.Sme2], t.Backend.Auto, trace)!;
    } else if bytes.same[u8](name, "auto") {
        cfg.configure(all, [], t.Backend.Auto, trace)!;
    } else if bytes.same[u8](name, "sme2") {
        cfg.configure(all, [], t.Backend.Sme2, trace)!;
    } else if bytes.same[u8](name, "gpu") {
        cfg.configure(all, [], t.Backend.Gpu, trace)!;
    } else {
        @panic("unknown policy");
    }
}
