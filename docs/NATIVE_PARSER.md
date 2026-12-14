# Native expression parser

[parse_expr.df](../compiler/parse_expr.df) implements an opt-in expression parser in Diagram. The compiler builds it as a standalone executable. Its input is a stream of token kinds. Python splits imports, parses declarations, classifies tokens, and reconstructs the existing syntax tree from parser events. For a pattern or annotation, the Diagram code locates the fragment and the adapter calls the reference pattern or type parser. Python still checks types and coordinates the build.

## Try it

From the repository root, with Python 3.12 and a C11 compiler available, run

```sh
DIAGRAM_LEXER=native DIAGRAM_PARSER=native python3.12 catlang.py fun-check compiler/parse_expr.df
python3.12 -m unittest tests.test_flow_parser
```

The parser has type `Text -> Text`. The two environment switches are independent. The reference lexer and parser remain the defaults. The first native parse in a process compiles [bootstrap/parse_expr.c](../bootstrap/parse_expr.c) and checks the embedded Flow digest against the Diagram source. This initial check uses the reference parser. Each subsequent native parse sends one token stream over standard input to the helper.

A standalone example without Python after compilation is

```sh
cc -std=c11 -O2 -pthread bootstrap/parse_expr.c -o /tmp/diagram-parser
/tmp/diagram-parser 'v+l*l'
```

The stream represents `x + 2 * 3`. The executable prints `{"values":["v0;e0;l2;e2;l4;e4;o3;o1;"]}`. Each event ends with a zero-based token index and a semicolon. `o3` reduces the multiplication before `o1` reduces the addition. The original spellings and Unicode offsets stay with the caller. A result beginning with `!` carries a token position for a failed parse.

## Grammar and compatibility

- Literals, names, parentheses, pairs, unary minus, arithmetic, comparisons, text concatenation, and short-circuit operators.
- Calls with zero or more arguments, chained applications and field selection.
- Lambdas, typed parameters, type ascriptions, local bindings, nested structural bindings, and single or mutually recursive functions.
- List literals and tails, record literals, shorthand, field selection and updates.
- Conditionals, qualified constructors, and nested `match` expressions including arm locations for coverage diagnostics.

The parser uses precedence climbing and emits postfix events. The [adapter](../flow_parser.py) checks event shapes, stack arities and source indices. It shares operator desugaring with the reference frontend. The final expression tree is used by the ordinary checker and engines.

The adapter falls back to the reference expression parser on a grammar miss, when no C compiler is available, on a timeout, or on explicit Text memory exhaustion. For example, the kind stream reserves `and` for recursive groups, so an ordinary variable named `and` can require fallback. Failed fragment checks also return control to the reference parser to preserve diagnostics. A malformed helper response or a stale bootstrap digest raises an error. Deeply nested syntax can reach the native stack limit. The opt-in path has process startup costs and carries no speed guarantee.

## Reproduction and evidence

The parser accepts its own source. The test disables the reference expression parser after the bootstrap helper is ready and compares the compiled Flow program against the one produced from a reference parse. This leaves a dependency on the existing compiler for the initial build.

```sh
CC=/nonexistent-cc python3.12 catlang.py flow-native-c compiler/parse_expr.df --no-diagram-fold > /tmp/parser-reference.c
DIAGRAM_LEXER=native DIAGRAM_PARSER=native python3.12 catlang.py flow-native-c compiler/parse_expr.df --no-diagram-fold > /tmp/parser-native.c
cmp bootstrap/parse_expr.c /tmp/parser-reference.c
cmp bootstrap/parse_expr.c /tmp/parser-native.c
```

[Tests](../tests/test_flow_parser.py) compare trees and source locations on generated expressions and repository files, compare diagnostics for rejected inputs, run a chain of 2,048 operators, and exercise short-circuiting in both the interpreter and VM. In this review snapshot the frontend parsed all 56 files under `compiler`, `examples`, and `stdlib` with the reference expression parser disabled after bootstrap. The test separately compares match-arm source locations. These checks cover the repository corpus and leave declarations, pattern internals and type syntax in Python.
