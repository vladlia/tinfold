# Memory trace format

A trace file starts with the eight ASCII bytes `TFMEM002`, a file count and a
site count. All integers on disk and on the engine pipes are unsigned 64-bit
little-endian. The file table stores a length and raw path bytes per entry.
The site table then stores a file index and a packed `line << 12 | column`
per entry. Site zero is the unknown site.

Each 64-byte event stores sequence (starting at 1), monotonic nanoseconds,
allocation ID, arena ID, address, bytes, site index, and operation. The low
byte of the operation is the memory event code defined by `MemOp`. Bit 8
on ArenaCreate identifies a default thread arena. Operation 255 is the
end marker. Heap chunk events have both their own allocation ID and a
nonzero arena ID. A chunk's free before its arena's ArenaDestroy also ends
the arena allocations that lie back to back from the chunk's start. On a lexical ArenaCreate event, the address slot carries
the enclosing arena's ID, or zero for an outermost scope. The default
thread arena is independent of lexical scopes. Other arena lifecycle
events have a zero address. The viewer also reads `TFMEM001`, whose
lifecycle records have zero addresses and no nesting information. A
truncated stream may still contain a usable prefix.

The engine takes the trace filename as its first argument. On stdout it
sends an 8-byte length prefix followed by metadata containing event count,
minimum address, exclusive maximum address, completeness, file bytes
consumed through the last complete record, row count, and
length-prefixed row labels. Heap is row zero. After the labels comes a
span count and that many (start, exclusive end) address pairs. The spans
cover all observed allocations on every row, sorted by address, and
retain gaps of at most 16 KiB. After the spans, each row has a parent row ID
and maximum observed scope depth. The parent is the one recorded at the
site's first execution, with zero denoting an outermost row. Heap has a zero
parent and depth. The client then sends a
length-prefixed, 40-byte frame request with event count, first row,
exclusive last row, minimum address, and exclusive maximum address.
The response contains rectangle count, event-detail count, then rectangles
(row, start, end, live flag) and event details (sequence, operation,
row, arena ID, address, bytes, timestamp). Event zero shows the empty state.

For a growing trace, the client may send a 48-byte append command with
six words. The first is zero, the second is the byte length, and the
remaining four are zero. The payload immediately follows the command
and contains up to 1 MiB of complete records. The engine validates
their sequence and returns updated metadata. A partial final record
stays in the file until its remaining bytes are available.

For block inspection, the client sends six words (1, selected event, row,
address, 0, 0). A miss returns two zero words. A hit returns 1, release
event number (zero if absent), allocation ID, arena ID, start address,
exclusive end address, and a length-prefixed owner label. The allocation
event follows, then the release event if recorded. Each lifetime event has
its sequence, operation, nanoseconds since the first trace event, and
length-prefixed source location. The query selects a live block first,
then the most recently freed block covering the address. A recorded
release later than the selected event still describes that block's lifetime.
