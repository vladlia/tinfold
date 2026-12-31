<a id="modules-and-visibility"></a>
# Modules, Imports, and Visibility

<a id="module-paths"></a>
## Module Paths and Search Roots

Program modules use the namespace declared by the entry file (`module name`, default `user`). Select the program root with `--source-root`, the manifest's `source_root`, or the entry file's directory, in that order.

- `import "std:io"` selects the standard library and binds `io`. A shorthand import takes the last segment, so `import "std:http/client"` binds `client`.
- `import png "image:png"` selects the registered `image` library with the local binding `png`.
- `import local "image/png"` selects a program module. Its qualified name `user.image.png` is distinct from `image.png`.
- Bare paths always stay in the importing unit. Inside a library they start at its source root. The library can also use its own prefix. An external library may use its declared dependencies. Every unit can import `std`.

Use forward slashes in a relative path. The compiler collapses repeated slashes and `.` segments, accepts one optional `.tin` suffix and rejects `..` segments. Replace the old `lib:std/io` spelling with `std:io`.

<a id="visibility-and-aliases"></a>
## `pub`, `priv`, and `pub alias`

- Top-level declarations are module-private by default; `pub` exports them. `pub fun` signatures may not expose private types (`E0470`).
- Struct fields are public by default; `priv` restricts construction, reads, writes, and borrows to the defining module (`E0469`).
- `pub alias parent.Name = target` re-exports a declaration or module into the immediate parent namespace without adding a local binding, preserving nominal type identity.

```tin check example=visibility file=main.tin
import geom "geometry"

fun main() {
    p := geom.make_point(3, 4);
    _s := geom.sum(&p);
}
```

```tin file example=visibility file=geometry.tin
pub type Point struct {
    x: usize;
    priv y: usize;
}

pub fun make_point(x: usize, y: usize) -> Point {
    return Point {
        x,
        y,
    };
}

pub fun sum(p: &Point) -> usize {
    return p.x + p.y;
}
```
