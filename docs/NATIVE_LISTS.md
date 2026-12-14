# Native lists and garbage collection

The `review/native-list-heap` branch adds heap-backed immutable lists to checked Flow and to standalone executables. Python still coordinates the build. The executable contains the checked program, the list runtime and the command-line interface.

## Run a bounded working set

Build [the example](../examples/native-list-heap.df) with Python 3.12 and a C11 compiler.

```sh
python3.12 catlang.py flow-native-build examples/native-list-heap.df /tmp/diagram-window
DIAGRAM_HEAP_CELLS=6 DIAGRAM_HEAP_STATS=1 /tmp/diagram-window 1000000 '[7,8]'
```

Standard output contains three output ports in record field order.

```json
{"values":[[11,7,8],[22,7,8],[1,2]]}
```

The first two lists share the input suffix. A helper runs one million iterations while the caller keeps both lists. In this build the run allocates 2,000,003 cells and reclaims 1,999,997. The last two window entries plus the four cells retained by the caller fit in six slots. Five slots cause a resource error without a partial JSON result. Heap statistics go to standard error when `DIAGRAM_HEAP_STATS` is set.

## Supported programs

- `[Int]`, `[Bool]`, `[Unit]`, `[Int64]`, and `[Word64]` are distinct Flow port types. One list occupies one port. A list argument is one JSON array. Use JSON booleans and `null` for Unit. Native Int and Int64 elements must fit signed 64 bits, and Word64 elements must fit unsigned 64 bits. Scalar Text arguments still use raw strings.
- List literals evaluate elements from left to right, followed by the optional tail. The compiler then constructs the prefix in reverse, sharing the tail. Exact patterns and prefix patterns such as `[h, ..rest]` use empty tests and projections. Native matches require static coverage.
- List equality and order inspect elements lexicographically. A shared suffix ends the comparison immediately. Word64 comparisons use unsigned order.
- Lists can travel through direct calls, recursive calls, tail jumps, branches, pairs, and closed records. Text and supported lists can coexist in one program. Lists of Text, nested lists, general heap-allocated algebraic data and closures remain outside this implementation. Functions must have concrete Flow layouts. An annotation can resolve a polymorphic element type.

## Runtime contract

A checked Flow program can create a handle only through typed list operations or a typed input. Each operation name starts with `list_`, followed by the element type and an operation suffix.

| Suffix | Input | Result |
| --- | --- | --- |
| `nil` | none | `[a]` |
| `cons` | `a`, `[a]` | `[a]` |
| `empty` | `[a]` | `Bool` |
| `head` | nonempty `[a]` | `a` |
| `tail` | nonempty `[a]` | `[a]` |
| `compare` | `[a]`, `[a]` | `Int` |

A hand-written artifact that projects an empty list fails at execution. The verifier checks operand types, result types and register indices across all blocks. There is no integer-to-list conversion. Older Flow readers reject the additional types or operations.

The [root analysis](../flow_list_heap.py) propagates parameter use over block edges to a fixed point. It then walks each block backward and emits root maps for allocation and non-tail calls. An allocation protects its tail before it can trigger collection. A suspended call protects the caller's live references. Arguments needed in the callee are protected there. Returning and transferring registers do not allocate. The command-line input builder protects all list arguments while it links new input cells.

The [runtime](../runtime/list_heap.h) uses stable slot numbers. Zero denotes the empty list. Each cell contains a scalar head, a tail reference, and a mark bit. The collector walks tails iteratively, stops at previously marked cells, then links unmarked slots into a free list. It never traces scalar heads. Programs without lists omit the list runtime. The Text collector has its own memory budget and the two heaps share no references.

The default allocation limit is 1,048,576 cells. Set `DIAGRAM_HEAP_CELLS` to a decimal integer between 1 and 4,194,304. Storage is reserved at startup. A full heap triggers a sweep before an allocation fails. Frequent full sweeps can be expensive when little space is free. The compiler rejects more than 1,024 list roots at one collection point. Flow fuel counts instructions and transfers, so it does not bound the cost of a list comparison or a sweep.

## Evidence

```sh
python3.12 -m unittest tests.test_flow_native_lists
python3.12 -m unittest discover -s tests
python3.12 scripts/render_progress.py --check
```

[Tests](../tests/test_flow_native_lists.py) compare the reference evaluator, functional VM, checked Flow before and after optimization, and standalone binaries. The suite includes malformed register uses, invalid JSON elements, empty projections, aliasing, collection during calls, ordered comparisons, overflow, fuel and exhaustion. The sanitizer job also runs the list tests. This is experimental runtime evidence. It leaves the general heap and implementation refinement work open.
