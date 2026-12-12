# Contributor tracker

<!-- Generated from docs/progress.json by scripts/render_progress.py; edit the JSON, not this file. -->

Release 3.10.0-alpha43, updated 2026-12-12. Status of the items listed here, judged by executable evidence in this repository. It is not a percentage of the roadmap.

**29 tracked items: 17 done, 5 partial, 7 open.** See [progress.svg](progress.svg) or the interactive [progress.html](progress.html) dashboard.

| Area | Done | Partial | Open |
|---|---:|---:|---:|
| [Core language](#core-language) | 6 | 0 | 0 |
| [Execution engines](#execution-engines) | 5 | 0 | 1 |
| [Self-hosting compiler](#self-hosting-compiler) | 1 | 1 | 2 |
| [Tooling](#tooling) | 4 | 0 | 1 |
| [Semantics and verification](#semantics-and-verification) | 1 | 1 | 2 |
| [Systems (experimental)](#systems-experimental) | 0 | 3 | 1 |

## Core language

Functional .df source: syntax, types, evaluation.

| Item | Status | Evidence | Next step |
|---|---|---|---|
| Syntax, ADTs, records, pattern matching | done | [`tests/test_v3.py`](../tests/test_v3.py) | — |
| Unbounded evaluation (fuel opt-in, deep non-tail recursion) | done | [`tests/test_fundamentals.py`](../tests/test_fundamentals.py) | — |
| Large modules (10,000 top-level definitions) | done | [`tests/test_fundamentals.py`](../tests/test_fundamentals.py) | Type checking is still recursive; it runs on a large-stack thread. |
| Eq and Ord classes with deriving | done | [`tests/test_equality.py`](../tests/test_equality.py) | — |
| Compile-time exhaustiveness and redundant-arm checks | done | [`tests/test_fundamentals.py`](../tests/test_fundamentals.py) | fun and fun-check warn with file:line:col; runtime match failures name the match. |
| One meaning for Int | done | [`tests/test_equality.py`](../tests/test_equality.py) | Int is the integers; Int64 (checked) and Word64 (modular) are explicit types. Native runs the checked 64-bit subset of Int. |

## Execution engines

Interpreter, functional VM, native flow executables.

| Item | Status | Evidence | Next step |
|---|---|---|---|
| Reference interpreter with explicit continuation stack | done | [`tests/test_fundamentals.py`](../tests/test_fundamentals.py) | — |
| Functional stack VM | done | [`tests/test_functional_vm.py`](../tests/test_functional_vm.py) | — |
| Standalone native Int/Bool/Unit/Text executables | done | [`tests/test_flow_native.py`](../tests/test_flow_native.py) | — |
| Native fuel opt-in and stack-budget call depth | done | [`tests/test_fundamentals.py`](../tests/test_fundamentals.py) | — |
| Native lists, closures and garbage collection | open | — | Multi-release effort; needs a runtime value representation first. |
| Native Eq/Ord for supported scalar and aggregate types; Int64/Word64 | done | [`tests/test_flow_native_eq_ord.py`](../tests/test_flow_native_eq_ord.py) | — |

## Self-hosting compiler

Compiler stages written in Diagram.

| Item | Status | Evidence | Next step |
|---|---|---|---|
| C emitters (case, scaffold, interface) as native helpers | done | [`tests/test_flow_diagram_scaffold.py`](../tests/test_flow_diagram_scaffold.py) | — |
| Diagram-authored native lexer (opt-in, bounded) | partial | [`tests/test_flow_lexer.py`](../tests/test_flow_lexer.py) | Python remains the default. DIAGRAM_LEXER=native uses one helper process; the 16 MiB Text budget and helper timeout can trigger Python fallback. |
| Parser and type checker in Diagram | open | — | Depends on structural equality and a faster VM. |
| Build driver without Python | open | — | — |

## Tooling

Everyday developer experience.

| Item | Status | Evidence | Next step |
|---|---|---|---|
| Formatter | done | [`tests/test_ecosystem.py`](../tests/test_ecosystem.py) | — |
| REPL and branching debugger | done | [`tests/test_ecosystem.py`](../tests/test_ecosystem.py) | — |
| Local dependencies and lock file | done | [`tests/test_ecosystem.py`](../tests/test_ecosystem.py) | — |
| Language server and editor support | done | [`tests/test_language_server.py`](../tests/test_language_server.py) | — |
| Package registry | open | — | — |

## Semantics and verification

Specifications and checked evidence.

| Item | Status | Evidence | Next step |
|---|---|---|---|
| Finite core specification | done | [`docs/CORE_SPEC_1_0.md`](../docs/CORE_SPEC_1_0.md) | — |
| Lean proofs of selected finite models | partial | [`proofs/Core.lean`](../proofs/Core.lean) | Requires a Lean toolchain to check. |
| Refinement from model to implementation | open | — | — |
| Reversibility grades, invert, atomic and saga | open | — | Decided 2026-12-09 in docs/REVERSIBILITY.md. Stage 1: grades in Hom/Plan types, no evaluation change. |

## Systems (experimental)

Kernel, VM and distribution research.

| Item | Status | Evidence | Next step |
|---|---|---|---|
| RV64 guests under QEMU | partial | [`tests/test_rv64_toolchain.py`](../tests/test_rv64_toolchain.py) | Requires QEMU and an RV64 toolchain. |
| Capability system VM | partial | [`tests/test_system_vm.py`](../tests/test_system_vm.py) | — |
| Distributed plans over loopback RPC | partial | [`tests/test_distributed.py`](../tests/test_distributed.py) | — |
| Physical hardware run | open | — | — |

## Updating this tracker

Change `docs/progress.json`, then run:

```sh
python3.12 scripts/render_progress.py
```

This regenerates `docs/progress.svg`, `docs/progress.html`, and `docs/TRACKER.md`. An item is `done` only when the evidence column names a test or document that exercises it. The script rejects evidence paths that do not exist, and `--check` fails when any generated file is stale.
