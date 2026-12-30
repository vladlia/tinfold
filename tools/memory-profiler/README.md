# Tinfold Memory Profiler

The macOS viewer shows Tinfold allocations at a selected event. Heap and
arena backing chunks share the pinned top row. Each lexical arena site has a
compact row below it. Rows are grouped by the first observed scope tree,
and each site is indented by the deepest nesting recorded across its
executions. Repeated visits to a site share its row. Older traces open
with flat arena names. All rows share a byte scale. The map joins observed
address ranges, keeps gaps up to 16 KiB to show nearby spacing, and marks larger
skipped gaps with breaks in the ruler. Block widths remain proportional to
their sizes. Freed regions stay hatched, and allocations that reuse those
addresses appear on top.

## Build and record

Requires Apple Silicon, macOS 14 or newer, Xcode Command Line Tools, and a native
Tinfold compiler built from this checkout. `scripts/selfhost.sh` builds the
default compiler at `build/stage2/tinfold`. Set `TINFOLD_COMPILER` to select a
different one when building the viewer.

```sh
tools/memory-profiler/build.sh
build/stage2/tinfold build --release --mem-profile=trace -o build/profile-target path/to/main.tin

trace="$(mktemp -d)/run.tfmem"
TINFOLD_MEM_TRACE="$trace" build/profile-target
open -a "build/memory-profiler/Tinfold Memory Profiler.app" "$trace"
```

The build places the app in `build/memory-profiler/`. You can also launch it
from Finder and use **Open trace** to select a `.tfmem` file.

To watch a running target, start it with `TINFOLD_MEM_TRACE_LIVE=1` as well as
`TINFOLD_MEM_TRACE`. Open the trace once the program is running, then select
**Follow live**. Step or scrub to inspect an earlier event while capture
continues. Select **Follow live** again to return to the latest event.
The recorder creates the trace exclusively, so use a new path for each run.
The trace file contains virtual addresses and compiler source paths.

## Navigate a trace

- Use the slider, arrow keys, or step buttons to select an exact event.
  Space starts or pauses playback. Playback advances multiple events per
  frame for large traces.
- Choose **Hide events** to fit more arena rows in the map. **Show events**
  restores the event list at the current event.
- Scroll vertically inside the map or use its scrollbar to see the remaining
  arena sites. Heap stays pinned. Scroll horizontally to pan and pinch or
  Command-scroll to zoom.
- Double-click an address-bearing event to zoom to its block. Use
  **Fit memory map** to show all mapped regions. The ruler shows bytes measured
  from the left edge of the view. The event list shows exact addresses.
  The saved-trace scale stays fixed while scrubbing. Regions first used
  after the selected event appear blank until that event.
- Hover over a block for its exact address range, byte count, IDs, source
  locations, and recorded allocation and release events. Live allocations
  take precedence where an address was reused. Hatched areas show the
  most recently freed block under the pointer.
- An incomplete trace remains replayable through its last complete record.

The recorder captures Tinfold heap and arena events. The map represents
allocator activity in virtual address space. Arena backing chunks and their
payloads can appear on both levels, and those byte counts should be read
separately. Tracing bypasses the small arena chunk cache and adds recorder
overhead, so measure ordinary RSS and build speed with an uninstrumented binary.

## Implementation

The Tinfold subprocess indexes allocation lifetimes for forward and backward
seeks. The Swift/AppKit client requests only the visible rows and address
range. Metal draws instanced rectangles from shared buffers, with a separate
pass for live blocks over freed history. Live mode feeds complete batches to
the same subprocess over its existing pipes. [Trace and replay protocol](FORMAT.md)

Run the headless recorder and replay checks from the repository root.

```sh
python3 tools/memory-profiler/test.py build/stage2/tinfold \
  "build/memory-profiler/Tinfold Memory Profiler.app/Contents/MacOS/tinfold-replay"
```
