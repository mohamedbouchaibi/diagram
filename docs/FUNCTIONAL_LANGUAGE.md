# Writing programs in Diagram

A `.df` file contains imports, optional local type declarations, and one expression. The value of that expression is what another module imports. Export a function to accept arguments from the command line, or export a record to give a library named members.

## Run an invoice

```ocaml
import "@std/list.df" as lists;
let {fold, map, ..} = lists in
fun lines ->
    let amounts = map(fun line -> line.quantity * line.price, lines) in
    {amounts, total = fold(fun sum price -> sum + price, 0, amounts)}
```

Run the bundled file from the repository root.

```sh
python3.12 catlang.py fun-check examples/records/invoice.df
python3.12 catlang.py fun examples/records/invoice.df \
  --args '[[{"item":"tea","quantity":2,"price":3},{"item":"jam","quantity":1,"price":8}]]'
```

The result includes the inferred type and the value `{"amounts":[6,8],"total":14}`. The outer JSON array supplies positional arguments. The inner array is one list of invoice lines. An empty invoice, passed as `--args '[[]]'`, has total zero.

## Records and annotations

`{name="probe", x=2}` constructs a record. `point.x` reads a field. `{point with x=point.x+1}` creates a new record with the same fields and field types. The original value is still available. Writing `{x, y}` takes both values from the surrounding scope.

```ocaml
let move p = {p with x=p.x+1} in
let a = move({x=3, name="probe"}) in
let b = move({x=9, enabled=true}) in
(a.name, b.x)
```

The expression returns `["probe",10]`. The inferred type of `move` requires an integer `x` and preserves the other fields. A closed annotation such as `fun (p: {x: Int, y: Int}) -> p.x` accepts exactly those two fields. Record field order has no significance for type checking.

Use a pattern to unpack a value. In `let {x=left, ..} = p in left`, the local name is `left` and additional fields are allowed. `let (a, {x, y}) = pair in a+x+y` combines pair and closed-record patterns. A `let` pattern must bind successfully for every value of its inferred type. Use `match` for alternatives such as empty and nonempty lists. Each nonrecursive `let` binding, including names in a destructuring pattern, can be polymorphic.

Annotate a whole expression with `(expression : Type)` or an individual function parameter as below. Function arrows associate to the right.

```ocaml
let apply (f: Int -> Int -> Bool) x y = f(x, y) in
apply(fun a b -> a < b, 2, 3)
```

## Finite lists, recursion and operators

`[Int]` is the type of a finite list of integers. `[]` constructs an empty list, `[1,2,3]` constructs three elements and `[x, ..xs]` prepends to an existing list. All elements must have the same type. In a pattern, `[a,b]` matches exactly two elements and `[head, ..tail]` matches any nonempty list.

```ocaml
let rec sum acc xs = match xs with
    [] -> acc
  | [x, ..tail] -> sum(acc+x, tail)
end in sum(0, [2,3,5])
```

A `let rec f ... and g ... in ...` group lets both functions call each other. Tail calls, including calls from one group member to another, use the evaluator's loop. Non-tail calls use an explicit heap stack in both the reference interpreter and the functional VM, so recursion depth is bounded by memory. Evaluation is unbounded by default; `--fuel N` sets a step budget.

| Operation | Behavior |
| --- | --- |
| `+`, `-`, `*` | Integer arithmetic on `Int`, the unbounded mathematical integers |
| `/`, `%` | Floor quotient and corresponding remainder. For example, `-7/3` is `-3` and `-7%3` is `2`. A zero divisor raises an evaluation error. |
| `==`, `!=` | Equality at any type with an `Eq` instance |
| `<`, `<=`, `>`, `>=` | Ordering at any type with an `Ord` instance; `compare(a,b)` returns `-1`, `0` or `1` |
| `&&`, `\|\|` | Boolean conjunction and disjunction. The right operand runs only when needed. |

The bundled `@std/list.df` exports `map(f,xs)`, `filter(f,xs)`, `fold(f,initial,xs)`, `rev(xs)`, `append(xs,ys)` and `length(xs)`. The fold visits elements from left to right. The invoice and inventory examples both use this library.

```sh
python3.12 catlang.py fun examples/records/reorder.df \
  --args '[[{"sku":"tea","stock":2,"minimum":15,"caseSize":6},{"sku":"jam","stock":20,"minimum":10,"caseSize":4}]]'
```

Only tea is below its minimum. The program orders three cases, yielding `[{"sku":"tea","cases":3}]`.

## Equality and ordering

`==` and `!=` have type `Eq a => a -> a -> Bool`. `<`, `<=`, `>`, `>=` and `compare` need `Ord a`. `Eq` and `Ord` are compiler-known classes, not user-defined traits. A function that compares its arguments gets the constraint in its inferred type: `fun x y -> x < y` has type `Ord 'a => ('a -> ('a -> Bool))`. The constraint is checked wherever the variable is solved, including in other modules.

| Type | `Eq` | `Ord` |
| --- | --- | --- |
| `Int`, `Int64`, `Word64`, `Bool` (`false < true`), `Unit` | yes | yes |
| `Text` | yes | Unicode code point order, which matches UTF-8 byte order |
| `[a]`, `(a, b)`, records | when every element or field has it | lexicographic. Records compare fields in label order. |
| A declared type | with `deriving Eq` | with `deriving Eq, Ord` |
| Functions, `Hom`, `Plan`, resources (`File`, `Permit`, ...) | no | no |

```ocaml
type Tree<a> = Leaf | Node(Tree<a>, a, Tree<a>) deriving Eq, Ord;
Node(Leaf, 1, Leaf) == Node(Leaf, 1, Leaf)
```

A derived instance compares constructors by their position in the declaration, then their fields from left to right. `Tree<a>` has `Eq` exactly when `a` does, and every field is checked when the type is declared. `deriving Ord` requires `Eq`, so the two always agree. A type without a `deriving` clause cannot be compared. Morphisms have no `Eq` because equality of diagrams depends on the theory they are interpreted in, and structural equality would claim more than it can know. That comparison belongs to the graph tools, not `==`.

Every instance satisfies these laws, and `tests/test_equality.py` checks them:

- `==` is reflexive, symmetric and transitive.
- `compare` is a total order: antisymmetric, transitive and total. `compare(a,b) == 0` exactly when `a == b`.
- Each operator agrees with `compare`, so `a < b` is `compare(a,b) < 0`.

The interpreter and VM compare any `Eq` or `Ord` value without using the host stack. Native flow supports `==`, `!=`, `<`, `<=`, `>`, `>=` and `compare` on `Int`, `Int64`, `Word64`, `Bool`, `Unit` and `Text`, and on pairs, closed records and nonrecursive derived data types built from supported fields. Native flow does not yet represent lists or recursive data types; it rejects comparisons it cannot lower at build time.

## Integers

`Int` is the mathematical integers. The interpreter and VM compute exactly at any size, and `fun` reads and prints integers of any length. Native executables support the signed 64-bit subset of `Int`. A constant outside that range is rejected at build time, and an operation whose exact result leaves the range stops the program with `integer overflow`. Native code never wraps.

Fixed-width integers are separate types with their own operations, so no value changes meaning between backends:

| Type | Range | Behavior | Operations |
| --- | --- | --- | --- |
| `Int64` | -2^63 to 2^63-1 | Checked: a result outside the range is an error | `int64.from_int`, `to_int`, `add`, `sub`, `mul`, `neg`, `div`, `mod`, `min`, `max` |
| `Word64` | 0 to 2^64-1 | Modular: results are reduced modulo 2^64 | `word64.from_int`, `to_int`, `add`, `sub`, `mul`, `neg`, `div`, `mod`, `max` |

`word64.from_int(0 - 1)` is `word64.max`, and `int64.add(int64.max, int64.from_int(1))` is an error. The operators `+`, `-` and `*` stay on `Int`. JSON arguments for an `Int64` or `Word64` parameter must already be in range. Native executables implement these fixed-width types and check command-line arguments against their ranges. A native `word64.to_int` stops with `integer overflow` when its result exceeds the native signed 64-bit subset of `Int`.

## Reversibility (decided, not implemented yet)

The owner decided these rules on 2026-12-09. The full specification is in [REVERSIBILITY.md](REVERSIBILITY.md).

- Every `Hom` and `Plan` type carries a reversibility grade: `invertible < partial_inverse < logged < compensable < irreversible`. A lower grade is a stronger guarantee.
- Grades are inferred, like other types. Annotations such as `Plan[logged]<a, b>` are optional upper bounds. Grade variables generalize at `let` and cross module boundaries.
- Composing plans joins their grades. A stronger grade can stand in for a weaker one.
- `invert` accepts `Hom` values graded up to `partial_inverse`. A partial inverse may fail on inputs outside the original's image. Inverses come only from a registry of executable inverses, never from injectivity alone.
- `atomic` accepts plans graded up to `logged` and restores the exact state on failure, with isolation. `saga` runs compensations and may end `Stuck`. `abort` fails the innermost region. A compensable operation never qualifies for `atomic`.
- A region fails on a runtime error, an `abort`, or a failed `Outcome` left unhandled. Whether an `Outcome` is handled is decided statically. Silently discarding a failure will eventually be a compile-time error.
- The first version uses modeled resources only (an outbox, a ledger, a shared counter, failure injection). Real files and network come after the laws are tested.

## Lazy-tail streams

The bundled `@std/stream.df` defines `Stream<a> = Empty | Cons(a, Unit -> Stream<a>)`. A stream node computes its head when constructed and stores its tail in a function. The tail is called only when a consumer advances. Tails are not memoized: advancing the same node more than once recomputes its successor. This is call-by-name for the tail, rather than call-by-need.

The library exports `singleton`, `from`, `iterate`, `map`, `filter`, `take`, `drop` and `zipWith`. `from` and `iterate` can produce unbounded streams; `take` is the boundary for materializing a finite list. Its accumulator uses tail calls, and it does not force the next tail once it has collected the requested last element. A filter must keep advancing until it finds a matching head, so filtering a stream with no later match may run until the evaluation fuel limit.

```sh
python3.12 catlang.py fun examples/streams.df
python3.12 catlang.py fun examples/streams.df --engine vm
```

The example generates even numbers, squares, skips a prefix and combines two infinite streams. Both engines return the same finite results. `tests/test_streams.py` also places a failing computation behind a tail: reading the head succeeds, while asking for the second element evaluates the failure.

## Compiling a functional program

```sh
python3.12 catlang.py fun examples/records/invoice.df --engine vm \
  --args '[[{"quantity":2,"price":3},{"quantity":1,"price":8}]]'
```

`fun` uses the reference interpreter by default. With `--engine vm`, the module loader checks the source, builds the typed functional expression IR, and the compiler emits stack instructions for that IR across the entry expression and imported modules. The VM executes closures, branches, recursive groups, records, lists, local algebraic constructors and pattern matches. A tail call replaces the current frame. Other calls save a frame on the VM's call stack, so deeply recursive computations can return through thousands of calls. Both engines use the same source-expression fuel accounting and evaluate function arguments from left to right. The graph lowerer receives the same typed tree and then restricts specialization to its existing straight-line subset. General control-flow lowering is not implemented.

Functional instructions are compiled in memory for each invocation. The serializable scalar graph bytecode and native C backend take graph programs as input. A `.df` program needs to meet the graph compiler's restrictions below to reach those targets.

## Calling from JSON

JSON integers, Booleans, strings and null supply `Int`, `Bool`, `Text` and `Unit` respectively. Integers may have any number of digits. A JSON integer also supplies an `Int64` or `Word64` parameter when it is in that type's range. Objects supply records with source-language field names. Arrays supply homogeneous lists. For a parameter explicitly or implicitly constrained to a pair, a two-element array supplies its two components. Constraints are checked before the program executes. Public algebraic inputs use tagged JSON objects with constructor and fields keys. Functions and live capabilities have no JSON input representation.

## Compiling a record function

The `advance.df` example imports `@std/vector2.df` and destructures its argument into position and velocity. Both vectors have a closed two-integer record type. The interpreter returns a record. The compiler recursively visits each record's fields in alphabetical order to assign graph wires, so its inputs are position.x, position.y, velocity.x and velocity.y.

```sh
python3.12 catlang.py fun examples/records/advance.df \
  --args '[{"position":{"x":1,"y":2},"velocity":{"x":3,"y":-1}}]'
graph_file=$(mktemp)
python3.12 catlang.py lower examples/records/advance.df > "$graph_file"
python3.12 catlang.py graph-run "$graph_file" --args '[1,2,3,-1]'
```

The functional result is `{"x":4,"y":1}`. The graph's output wires carry `[4,1]`. Imported functions are specialized with the same rules as the entry module. Graph boundaries must be monomorphic and contain scalar, unit, pair or closed record types. The graph compiler accepts straight-line field access, updates, structural destructuring and supported scalar operations. Lists, recursive calls, runtime branches, ordering comparisons and division can run through either functional engine. Use `pub type` to share a declaration. See [public types and plan effects](ALPHA2_LANGUAGE.md).
