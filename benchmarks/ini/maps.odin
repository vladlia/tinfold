package main
import "core:fmt"
import "core:time"
import "core:os"

main :: proc() {
    buf, err := os.read_entire_file("keys", context.allocator)
    assert(err==nil)
    defer delete(buf)
    keys := string(buf)
    n := 17
    b := true
    s := "abc"
    values := [3]any{n,b,s}
    start := time.tick_now()
    outer := make(map[string]map[string]any,1024)
    defer delete(outer)
    for i in 0..<1024 {
        inner := make(map[string]any,128)
        for j in 0..<128 { inner[keys[j*8:j*8+8]] = values[(i+j)%3] }
        outer[keys[i*8:i*8+8]]=inner
    }
    build := time.duration_nanoseconds(time.tick_since(start))/1000
    look := time.tick_now()
    sum := 0
    for r in 0..<32 {
        for k in 0..<131072 {
            i := (k*7919+r)%1024
            j := (k/1024+r)%129
            inner := outer[keys[i*8:i*8+8]]
            if v,ok := inner[keys[j*8:j*8+8]]; ok {
                switch x in v {
                case int: sum+=x
                case bool: sum+=int(x)
                case string: sum+=len(x)
                }
            }
        }
    }
    fmt.println(sum,build,time.duration_nanoseconds(time.tick_since(look))/1000)
    for _,inner in outer { delete(inner) }
}
