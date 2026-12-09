# Reversibility (draft)

**Status: draft for the owner's review. Nothing here is implemented or decided.** Once the owner approves, the decisions go into `docs/FUNCTIONAL_LANGUAGE.md` and a `decision` item in `docs/progress.json`, as `AGENTS.md` requires. Open questions are in section 9.

## 1. Goal

The vision says reversal should not be forced on every computation. Diagram should tell apart four kinds of operation:

1. operations that are genuinely invertible,
2. operations that need extra information to be reversed,
3. operations that can be undone by a compensating action,
4. interactions with the outside world that cannot be undone.

Failure should be part of the semantics: a program can describe partial execution, recovery and transaction boundaries, and still compose.

This document proposes what each class means exactly, how the class of a composite is computed, what `invert`, `undo` and transactions may do with each class, and in what order to build it.

## 2. What exists today

- **Causal rollback** (`docs/SEMANTICS.md` §5, `core.py` `Machine.undo`). Each executed node keeps its exact inputs, outputs and before/after world fragments. Undo restores them for an upward-closed set of nodes. Without `--cascade` it rejects nodes that have executed dependents. Proposition 4 shows this matches running the history without the undone nodes.
- **Everything is modeled.** Cells, the pool, the vault, capabilities and files are all in-memory state owned by the machine (`effects.py`, `permissions.py`, `core.py`). The docs say rollback "does not reverse real I/O" because there is none yet.
- **Certified inverse pairs.** `(inc, dec)`, `(dec, inc)`, `(reverse, reverse)` and `(not, not)` appear twice in `core.py`: in `optimize` (line 481) and as `INVERSES` (line 537), which `--preserve-history` contraction and `certificates.py` use.
- **Failure is a value.** World operations return `Outcome(False, None, error)` instead of throwing, and a failed operation does not change the world (`docs/SEMANTICS.md` §2).
- **Two kinds of graph value** in the functional language: `Hom<a, b>` (`Morphism`), which only allows pure Int/Bool/Text diagrams, and `Plan<a, b>`, which may have effects and runs only on an explicitly supplied world.

So class 2 below is what the machine does today for every operation. Classes 1, 3 and 4 are new.

## 3. The four classes

Write a step as a map from (inputs, world fragment before) to (outputs, world fragment after). Its *observers* are everything outside the machine that can see the step's effect.

| Class | Name | Exact meaning | How it is reversed |
|---|---|---|---|
| 0 | `invertible` | Pure, and injective on its inputs. There is a known partial inverse `g` with `g(f(x)) = x` for every `x`. | Apply `g`. Nothing is stored. |
| 1 | `logged` | Every effect stays inside the machine's world, but the step loses information, so its inverse needs the residue (consumed inputs and the before fragment). | Restore from the log (today's undo). Exact. |
| 2 | `compensable` | The effect reaches observers outside the machine, so exact restoration is impossible. A declared compensating action `c` exists such that `f; c` leaves the resource *equivalent* to its starting state under a declared equivalence. | Run `c`. This may fail, and observers may have seen the intermediate state. |
| 3 | `irreversible` | The effect reaches outside observers, and no compensation is declared. | Not possible. |

The classes are ordered `invertible < logged < compensable < irreversible`. Each class promises at least as much as every class above it:

- Any invertible step can also be undone from a log.
- An exact restore is also a compensation, where the equivalence is equality.

Notes on the definitions:

- **Injective, not bijective.** Class 0 needs only a left inverse. Injective partial maps form an *inverse category*, the usual setting for reversible programming. In an inverse category the dagger `f†` is the partial inverse, and `f ∘ f† ∘ f = f` holds. A bijection is the special case where `f†` is total. Section 5 uses this.
- **A logged step's residue is private runtime state**, exactly as `docs/SEMANTICS.md` §5 says for today's log. It is never a program value, so it cannot copy a linear resource.
- **Compensation is weaker than undo on purpose.** Refunding a charge restores the balance, but the ledger now shows both entries. The equivalence must be declared per resource (section 6.2). With equality as the equivalence, a compensation is an exact restore.

## 4. Classes of primitives and composites

### 4.1 Current primitives

| Class | Primitives | Reason |
|---|---|---|
| `invertible`, total inverse | `id`, `inc`, `dec`, `not`, `reverse`, `cell` | Bijections. `Int` is ℤ, so `inc` and `dec` never overflow. |
| `invertible`, partial inverse | `copy`, `const`, `double`, `to_text` | Injective but not onto. The inverse of `copy` accepts two equal values. `const` has no input wires, so its inverse accepts only its own literal and consumes it. The inverse of `double` accepts even numbers. The inverse of `to_text` accepts canonical decimal text. |
| `logged` (pure) | `drop`, `add`, `mul`, `eq`, `upper`, `concat`, `length`, `is_ok`, `value_or` | Not injective: different inputs give the same output. |
| `logged` (modeled resources) | `get_cell`, `put_cell`, `add_cell`, `alloc_cell`, `free_cell`, `open`, `read`, `close`, every op in `permissions.SIGNATURES` | The world, files and capabilities are all modeled, and the log restores them exactly (Proposition 4). Some of these steps are injective, but their linear values (`File`, `Permit`, `Rights`) can never enter a `Hom`, so treating them as `logged` loses nothing. |
| `compensable`, `irreversible` | none yet | There is no real I/O. Section 6.4 adds modeled resources so these can be tested. |

Pure `logged` steps cost almost nothing to undo, because the log only holds their inputs. Their class matters for `invert` (section 5), not for `undo`.

### 4.2 Composites

For graphs, `Hom` and `Plan`, the class is computed from the nodes the same way footprints are today:

- `class(f ; g) = max(class f, class g)`
- `class(f ⊗ g) = max(class f, class g)`
- Structural wiring (identity, swaps, regrouping of tuples) is `invertible`.
- An unknown or untrusted primitive is `irreversible`. The analysis stays conservative, like `Unknown` footprints in `plan_effects.py`.

A single class per plan is too coarse for transactions. Section 6.3 therefore also uses a plan's *profile*: the ordered list of node classes along its dependency order.

## 5. `invert` on `Hom`

Proposed builtin: `invert : Hom<a, b> -> Hom<b, a>`. It is defined only when every node is class 0. Otherwise it is a compile-time error that names the first non-invertible node.

- **Construction.** Reverse the graph and replace each node with its registered inverse. The inverse of `copy` merges two equal values, and the inverse of `const` checks its literal and consumes it. One table replaces both copies of the inverse-pair set in `core.py`, and contraction uses that table too.
- **Partiality.** If every node has a total inverse, the result is total. Otherwise the result can fail on inputs outside the original's image. Such failure is a runtime error with a location, like a failed `match`, because `Hom` carries pure Int/Bool/Text values and has no `Outcome` type. See open question Q2.
- **Laws.** For all invertible `f` and `g`:
  - `invert(invert f) = f`
  - `invert(f ; g) = invert g ; invert f`
  - `invert(f ⊗ g) = invert f ⊗ invert g`
  - `invert(id) = id`
  - `f ; invert f ; f = f`
  - `f ; invert f = id` on all inputs; `invert f ; f = id` when every inverse is total.

  `=` means equal results for every input, the only notion available, since `Hom` equality is not decidable (`functional.py`). Tests check these laws on random inputs against the reference interpreter. For the inverse-of-inverse law they also compare the normalized graphs.
- `invert` is not offered for `Plan`. Reversing an effectful plan means `undo` or a transaction (section 6), not a new graph.

## 6. Undo, compensation and transactions

### 6.1 Undo with classes

`Machine.undo(node, cascade)` keeps its current meaning for classes 0 and 1. With classes:

- A cascade set containing an executed `irreversible` node is rejected before anything changes. The error names that node.
- A cascade set containing `compensable` nodes runs their compensations in reverse dependency order, after the logged nodes that depend on them have been restored. Undo then reports which compensations ran.
- If a compensation fails, undo stops. Nodes already restored or compensated stay that way. The machine records the state as *stuck* and lists the remaining nodes. It never claims success (section 6.3).

### 6.2 Declaring compensations

A compensable primitive declares three things, trusted in the same way its footprint is:

1. Its compensating action, as a primitive or plan, and what data from the forward step that action needs. That data goes in the step's log.
2. The equivalence it restores, for example "balance equal; ledger may grow by a matching reversal entry".
3. Whether the compensation is idempotent, so a retry after an unclear failure is safe.

In tests, the modeled resource checks the declared equivalence after every compensation.

### 6.3 Transactions

Proposed construct (the name is open):

```
atomic p
```

It runs plan `p` and returns one of three results, with the same shape for every engine:

- `Committed(result)`: every step succeeded.
- `Aborted(error)`: some step failed. Every executed step was reversed by inverse, log or compensation, and the world is equivalent to the start.
- `Stuck(error, remaining)`: a step failed and then a compensation failed too. The world is *not* equivalent to the start, and `remaining` says what was left. The program must handle this case. It is never folded into `Aborted`.

What counts as failure is an open question (Q4).

Static rule, checked on `p`'s profile, following the standard pivot rule for sagas: along every path, at most one `irreversible` step (the *pivot*) may appear. Every step that can still execute after the pivot must be retriable, meaning it is declared to eventually succeed when repeated, because nothing before the pivot can be reversed once the pivot has run. `atomic` rejects a plan that breaks this rule at compile time and names both nodes.

Independent branches inside `atomic` still use today's tensor rules. A failure in one branch reverses the executed steps of both branches. That is today's cascade, computed over the whole region.

### 6.4 Modeled external resources for testing

Classes 2 and 3 need resources with outside observers before real I/O exists. Proposal: two modeled resources, both in the world and both reported in `world_json`.

- **Outbox.** `send : Text -> Outcome` appends to a log that observers can read. Class `irreversible`.
- **Ledger.** `charge : (Text, Int) -> Outcome` with compensation `refund`. Equivalence: per-account balance equal. Class `compensable`. A test switch makes chosen calls to `charge` or `refund` fail, so tests can force aborts and stuck states.

The machine still restores everything else in the world exactly. Only these two resources are treated as externally visible. That is enough to test every rule in sections 5 and 6 against the reference interpreter before any real file or network I/O.

## 7. What this does not claim

- No isolation. Observers can see compensable effects before compensation.
- No distributed atomicity. `docs/DISTRIBUTED.md` still applies: a remote peer may already have committed.
- Classes of real I/O primitives, when they arrive, are trusted declarations, like footprints. A wrong declaration breaks the guarantees.
- Programs are not checked against the declared equivalences in general. Only the modeled resources check them in tests.

## 8. Implementation stages

These are for Antigravity after approval. Each stage lands through a `review/` branch, with differential tests against the reference interpreter.

1. **Classes only.** Add a class table for every primitive, inferred classes for graphs, `Hom` and `Plan`, and a way to see them (`pretty` of plan types and a CLI query). Unify the two inverse-pair sets in `core.py`. Nothing about evaluation changes.
2. **`invert` on `Hom`.** Test the laws in section 5 on random inputs, including inputs outside the image.
3. **Undo with classes.** Add the outbox and ledger resources and compensation in `Machine.undo`. Fault-injection tests make every step and every compensation fail once and check the result against section 6.1.
4. **`atomic`.** Add the three results and the pivot rule. Run the same fault-injection tests through `atomic`, and check each graph executor gives the same results.
5. **Optional.** Lean statements for the composition rule in section 4.2 and the pivot rule, alongside `proofs/Core.lean`.

## 9. Questions for the owner

- **Q1. Class in the type, or a property beside it?** Should the class be part of `Hom`/`Plan` types (for example `Plan[logged]<a, b>`), or inferred and checked only where needed (`invert`, `atomic`), like footprints are today?
  - Recommendation: inferred first. Grading the types can come later without breaking programs.
- **Q2. `invert` on partial inverses?**
  - Allow injective nodes, so `invert` can fail at runtime outside the image (as proposed); or
  - allow only bijections, so `invert` never fails, but `copy`, `double` and `to_text` are excluded.
  - Recommendation: allow injective nodes. That matches the inverse-category semantics, and `copy` is needed for most real graphs.
- **Q3. Names.** `invertible`, `logged`, `compensable`, `irreversible`, `atomic`, `Committed`, `Aborted`, `Stuck`. Your vision says "require additional information to be reversed". `logged` is the short form of that; `restorable` is another option.
- **Q4. What fails a transaction?**
  - Only a runtime error;
  - also any `Outcome(False, …)` result; or
  - only failures the program marks.
  - Recommendation: runtime errors plus `Outcome` failures that are not handled inside the region. The current cell operations report failure as values, and ignoring them is the common mistake.
- **Q5. Scope of the first version.** Confirm modeled resources only (section 6.4), with real files and network after stage 4.

Once these are answered, I'll revise this document and record the decisions as `AGENTS.md` requires.
