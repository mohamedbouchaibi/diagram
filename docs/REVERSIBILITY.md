# Reversibility

**Status: decided by the owner on 2026-12-09. The reference runtime implements primitive inverse rules and concrete graph grades. Functional grade inference is pending.** The decisions are also summarized in `docs/FUNCTIONAL_LANGUAGE.md` and tracked in `docs/progress.json`. Implementation follows the stages in section 9.

Guiding principle, in the owner's words: *Diagram never promises more than it can mathematically guarantee, but expresses everything it can guarantee through its language and type system.*

## 1. Goal

Reversal is not forced on every computation. Diagram distinguishes:

- operations with a total inverse,
- operations with an inverse only on their image,
- operations that need retained information to be reversed,
- operations that can only be counteracted by a compensating action,
- interactions that cannot be reversed at all.

Failure is a first-class part of the semantics. A program can express partial execution, recovery and transaction boundaries, and still compose.

## 2. What exists today

- **Causal rollback** (`docs/SEMANTICS.md` §5, `core.py` `Machine.undo`). Each executed node keeps its exact inputs, outputs and before/after world fragments. Undo restores them for an upward-closed set of nodes (Proposition 4). Without `--cascade` it rejects nodes that have executed dependents.
- **Everything is modeled.** Cells, the pool, the vault, capabilities and files are all in-memory state owned by the machine (`effects.py`, `permissions.py`, `core.py`). There is no real I/O.
- **Certified inverse pairs.** `(inc, dec)`, `(dec, inc)`, `(reverse, reverse)` and `(not, not)`. The optimizer, history-preserving contraction and certificate checker all read the same set of total unary inverse pairs from `core.INVERSES`.
- **Failure is a value.** World operations return `Outcome(False, None, error)` instead of throwing, and a failed operation does not change the world (`docs/SEMANTICS.md` §2).
- **Two graph types** in the functional language: `Hom<a, b>` (`Morphism`), which allows only pure Int/Bool/Text diagrams, and `Plan<a, b>`, which may have effects and runs only on an explicitly supplied world.

Today every operation is effectively `logged`: undo works by restoring from the log.

## 3. Grades

Write a step as a map from (inputs, world fragment before) to (outputs, world fragment after). Its *observers* are everything outside the machine that can see its effect.

| Grade | Meaning | How it is reversed |
|---|---|---|
| `invertible` | Pure, with a registered inverse `g` such that `g(f(x)) = x` for every `x` and `f(g(y)) = y` for every `y`. | Apply `g`. Always succeeds. |
| `partial_inverse` | Pure, with a registered inverse `g` such that `g(f(x)) = x` for every `x`. `g` may fail on inputs outside the image of `f`. | Apply `g`. Succeeds on every output `f` can produce. |
| `logged` | Every effect stays inside the machine's world, but reversal needs retained information: the consumed inputs and the before fragment. | Restore from the log. Exact. |
| `compensable` | The effect reaches observers outside the machine. A declared compensating action restores the resource to a state *equivalent* to the start, under a declared equivalence. | Run the compensation. It can fail, and observers may have seen the effect. |
| `irreversible` | The effect reaches outside observers, and no compensation exists. | Not possible. |

The grades form a chain:

`invertible < partial_inverse < logged < compensable < irreversible`

A lower grade is a stronger guarantee and implies every grade above it:

- A total inverse is also a partial inverse.
- An inverse can also be replaced by restoring from a log.
- An exact restore is a compensation whose equivalence is equality.

**Inverses must be executable.** Injectivity only proves that an inverse exists on the image; it does not provide one. A primitive gets grade `invertible` or `partial_inverse` only when the registry (section 5.1) supplies an implementation of its inverse. Otherwise it is `logged`, even if it is injective.

A logged step's residue is private runtime state, as `docs/SEMANTICS.md` §5 says for today's log. It is never a program value, so it cannot duplicate a linear resource.

## 4. Grades in the type system

The grade is part of the semantic type of every `Hom` and `Plan`. It is inferred, like other types. Annotations are optional.

### 4.1 Syntax

```
Hom[g]<a, b>
Plan[g]<a, b>
```

`g` is one of:
- a grade constant (`invertible`, `partial_inverse`, `logged`, `compensable`, `irreversible`),
- a grade variable (`'g`, like a type variable),
- a join `g1 | g2`, the larger of two grades.

`Hom` is pure, so its grade is at most `logged`. Writing `Hom` or `Plan` without a grade means "infer it".

### 4.2 Typing rules

- **Primitives:** a primitive's grade comes from the table in section 5.2. An unknown or untrusted primitive is `irreversible`.
- **Composition and tensor:** `p >> q` and `p ** q` both have grade `grade(p) | grade(q)`.
- **Structural wiring** (identity, swaps, regrouping of tuples) is `invertible`.
- **Branches:** `if c then p else q` and `match` arms join the grades of their plans, like footprints today (`plan_effects.join`).
- **Subsumption:** a stronger grade can stand in for a weaker one. `Plan[g1]<a, b>` can be used where `Plan[g2]<a, b>` is expected whenever `g1 <= g2`.
- **Annotations are upper bounds.** `(p : Plan[logged]<a, b>)` accepts any plan whose grade is at most `logged`. From then on `p` has type `Plan[logged]<a, b>`. Annotating at an abstraction boundary deliberately hides a stronger grade.
- **Polymorphism:** grade variables are generalized at `let` like type variables. A function can therefore pass a plan's grade through unchanged:
  ```
  let twice (p : Plan['g]<a, a>) = p >> p   // : Plan['g]<a, a> -> Plan['g]<a, a>
  ```
- **Bounds:** a type scheme can require a maximum grade, written like the existing class constraints:
  ```
  invert : ('g <= partial_inverse) => Hom['g]<a, b> -> Hom['g]<b, a>
  atomic : ('g <= logged) => Plan['g]<a, b> -> Plan[logged]<a, Atomic<b>>
  ```
- **Diagnostics** name the grade that was inferred, the bound it broke, and the node that raised the grade. For example: "`atomic` needs grade at most `logged`, but this plan is `compensable` because of `charge` at line 12."

Grades form a five-element chain, so checking reduces to inequalities between grade variables and constants on that chain. This is decidable, and every plan has a least grade. Inference keeps joins symbolic until generalization. It reports the first bound that cannot be met.

### 4.3 Interaction with existing features

- Grades do not change evaluation. A program with all grade annotations erased computes the same result.
- `Hom` and `Plan` keep their existing rules: no `Eq` or `Ord` instance (`NO_INSTANCE`), and `Hom` stays pure.
- Grades are preserved across modules. Exported types carry their grades and bounds, the same way `Eq`/`Ord` constraints already cross module boundaries (`Infer.stamp` and `fresh_type`).

## 5. Primitives and inverses

### 5.1 The inverse registry

The reference runtime uses one registry for primitive inverses. `catlang.py inspect FILE NAME` reports the join of the grades of the nodes in that graph. Empty wiring has grade `invertible`. Each entry gives:
- the forward primitive and its grade (`invertible` or `partial_inverse`),
- the executable inverse,
- for a partial inverse, the domain on which the inverse succeeds.

`--preserve-history` contraction, `certificates.py` and `invert` all use this registry. Each entry has a property test against the reference interpreter: `g(f(x)) = x` on random `x`, and for `invertible` also `f(g(y)) = y` on random `y`.

### 5.2 Grades of current primitives

| Grade | Primitives | Notes |
|---|---|---|
| `invertible` | `id`, `inc`, `dec`, `not`, `reverse`, `cell` | Bijections. `Int` is ℤ, so `inc` and `dec` never overflow. |
| `partial_inverse` | `copy`, `const`, `double`, `to_text` | The inverse of `copy` accepts two equal values. `const` has no input wires, so its domain has exactly one element and it is injective. Its inverse accepts only its own literal and consumes it. The inverse of `double` accepts even numbers. The inverse of `to_text` parses canonical decimal text, so this one needs a new implementation. |
| `logged` | `drop`, `add`, `mul`, `eq`, `upper`, `concat`, `length`, `is_ok`, `value_or` | Pure but not injective. |
| `logged` | `get_cell`, `put_cell`, `add_cell`, `alloc_cell`, `free_cell`, `open`, `read`, `close`, every op in `permissions.SIGNATURES` | Modeled resources. The log restores them exactly (Proposition 4). Linear values (`File`, `Permit`, `Rights`) never enter a `Hom`, so treating these as `logged` loses nothing. |
| `compensable`, `irreversible` | none yet | Added as modeled resources first (section 8). |

## 6. The four constructs

| Construct | Guarantee |
|---|---|
| `invert` | Reverses a computation of grade at most `partial_inverse`. |
| `atomic` | On failure, restores the exact observable resource state from before the region, with isolation. |
| `saga` | On failure, attempts compensations. It guarantees only the declared equivalence, and it can end stuck. |
| `abort` | Explicitly signals failure of the innermost `atomic` or `saga`. |

A compensable operation never qualifies for `atomic`. Compensation can fail, and an effect that someone observed cannot be erased.

### 6.1 `invert`

`invert : ('g <= partial_inverse) => Hom['g]<a, b> -> Hom['g]<b, a>`

- **Construction:** reverse the graph and replace each node with its registered inverse.
- **Totality:** if the grade is `invertible`, the result never fails. If it is `partial_inverse`, the result fails on inputs outside the original's image. That failure is an ordinary failure (section 7): it aborts an enclosing region, or is a runtime error with a source location.
- **Laws, for all `f` and `g` of grade at most `partial_inverse`:**
  - `invert(invert f) = f`
  - `invert(f >> g) = invert g >> invert f`
  - `invert(f ** g) = invert f ** invert g`
  - `invert(id) = id`
  - `f >> invert f = id`
  - `f >> invert f >> f = f`
  - if both are `invertible`: `invert f >> f = id`

  Equality means equal results on every input, since `Hom` equality is not decidable. Tests check the laws on random inputs against the reference interpreter. They include inputs outside the image, which must fail rather than return a wrong value.
- `invert` does not apply to `Plan`. An effectful plan is reversed by `undo`, `atomic` or `saga`, never by building an inverse graph.

### 6.2 `atomic`

`atomic : ('g <= logged) => Plan['g]<a, b> -> Plan[logged]<a, Atomic<b>>`

The region yields `Committed(b)` or `Aborted(error)`.

- **Exact restore:** on `Aborted`, every executed step has been reversed by inverse or by log, and the world equals its state before the region. This follows from the grade bound and Proposition 4.
- **Isolation:** nothing outside the region may observe its intermediate states. In the modeled machine this means no computation that can run concurrently with the region (a tensor sibling, a distributed peer) may have a footprint that conflicts with the region's footprint. The tensor rule already rejects conflicting siblings. If the region's footprint is `Unknown`, `atomic` is rejected, because isolation cannot be proved.
- **The region is `logged` once it commits:** undo restores it from the log like any other logged step.

### 6.3 `saga`

`saga : Plan['g]<a, b> -> Plan['g]<a, Saga<b>>`

The region yields one of:
- `Committed(b)`
- `Compensated(error)`: every executed step was reversed or compensated, and each resource is equivalent to its start under its declared equivalence.
- `Stuck(error, remaining)`: a compensation failed. The world is not equivalent to the start, and `remaining` lists what was not reversed. The program must handle this case. It is never folded into `Compensated`.

Static rule, the standard pivot rule for sagas:
- Along every path, at most one `irreversible` step (the *pivot*) may appear.
- Every step that can still run after the pivot must be declared *retriable*: it eventually succeeds when repeated.

A plan that breaks the rule is rejected at compile time, and the error names both nodes.

`saga` gives no isolation. Observers can see effects before they are compensated.

### 6.4 Declaring compensations

A `compensable` primitive declares three things. They are trusted in the same way its footprint is:
1. Its compensating action, and the data from the forward step that action needs. That data goes in the step's log.
2. The equivalence that compensation restores, for example "balance equal; the ledger may also contain a matching reversal entry".
3. Whether the compensation is idempotent, so retrying it after an unclear failure is safe.

In tests, modeled resources check the declared equivalence after every compensation.

### 6.5 `abort`

`abort(message)` fails the innermost enclosing `atomic` or `saga` with that message and its source location. Outside any region, it is a runtime error with location.

## 7. Failure

A region fails when any of these happens inside it:
1. a runtime error: division by zero, a failed `match`, a failed partial inverse, a resource limit;
2. `abort`;
3. an **unhandled** failed `Outcome`.

**Handled vs unhandled is decided statically.** An `Outcome` is handled if it is consumed by an operation that inspects it: `is_ok`, `value_or`, or a `match` on it. An `Outcome` that is dropped, or that reaches the region's boundary without being inspected, sits in an unhandled position. The runtime checks only those statically known positions; it never inspects returned values in general. A failed `Outcome` in an unhandled position fails the region.

**Long-term rule:** failure must never be silently discarded. Dropping an uninspected `Outcome` becomes a compile-time error everywhere, not just inside regions (stage 6). A handled failure then stays distinguishable from an unhandled one in the types.

## 8. First version: modeled resources only

Real files and network come only after the semantics is established, its laws are tested, and its counterexamples are found. The first version adds these resources to the modeled world, all reported in `world_json`:

- **Outbox.** `send : Text -> Outcome` appends to a log that observers can read. Grade `irreversible`.
- **Ledger.** `charge : (Text, Int) -> Outcome`, compensated by `refund`. Equivalence: per-account balance equal. Grade `compensable`. The compensation is idempotent per charge id.
- **Shared counter with an observer.** A resource another plan can read concurrently. It tests the isolation claim of `atomic` (the observer must be rejected statically) and makes the lack of isolation in `saga` observable.
- **Failure injection.** A test switch makes chosen calls to any primitive or compensation fail. Tests can then force every abort and stuck path.

**Counterexamples to look for, and document if found:**
- compensations that interfere with each other when run in reverse order,
- observers that can tell a compensated state from the original,
- a grade inferred lower than an execution can justify.

## 9. Stages

Each stage lands through a `review/` branch, with differential tests against the reference interpreter. Each must pass before the next starts.

1. **Grades in types.**
   - `Hom[g]` and `Plan[g]` in the type checker, with inference, subsumption, bounds, generalization of grade variables, and grades across modules.
   - The primitive grade table and the single inverse registry.
   - Grades shown in `pretty`, the REPL and diagnostics.
   - No evaluation change. Tests check that the inferred grade of random plans equals the join of their nodes' grades.
2. **`invert` on `Hom`.** The laws in section 6.1, tested on random inputs, including inputs outside the image.
3. **Modeled resources and graded undo.**
   - The outbox, ledger, shared counter and failure injection from section 8.
   - `Machine.undo` rejects cascades that contain an `irreversible` step, runs compensations for `compensable` steps, and reports a stuck state.
4. **`atomic` and `abort`.** The isolation check, unhandled-`Outcome` positions, and exact-restore tests: fail every step once and compare the world with its state before the region.
5. **`saga`.** The pivot rule, retriable declarations, and the three results. Fault injection covers every step and every compensation.
6. **Must-use `Outcome`.** Dropping an uninspected `Outcome` becomes a compile-time error.
7. **Proofs.** Lean statements for the grade join rule, exact restore under `atomic`, and the pivot rule, alongside `proofs/Core.lean`.

## 10. What this does not claim

- No isolation for `saga`, and no isolation for `atomic` beyond what static footprints prove.
- No distributed atomicity. `docs/DISTRIBUTED.md` still applies: a remote peer may already have committed.
- Grades and compensations of future real-I/O primitives are trusted declarations, like footprints. A wrong declaration breaks the guarantees.
- Declared equivalences are checked only on modeled resources in tests, not proved for programs in general.
