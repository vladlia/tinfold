<a id="modules-and-visibility"></a>
# Modules, Imports, and Visibility

<a id="module-paths"></a>
## Module Paths and Search Roots

Every `.tin` file has a canonical module path derived from its path relative to its source root (default: the entry file's directory; override with `--source-root <dir>`), prefixed by the program namespace (`module name` in the entry file, defaulting to `user`).

- `import "std/io"` loads a standard library module and binds its last segment (`io`).
- `import alias "path"` chooses an explicit local binding.
- `lib:` selects the installed library root; program imports search the source root first, then the library root.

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
