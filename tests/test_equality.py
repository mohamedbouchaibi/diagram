"""Eq and Ord: compiler-known classes, derived instances, Int, Int64 and Word64.

The laws are instance contracts (docs/FUNCTIONAL_LANGUAGE.md): == is an
equivalence, compare is a total order consistent with ==, and every backend
that accepts a comparison computes the same result.
"""
import json
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import unittest

from core import DiagramError
from flow_functional import compile_unit
from flow_native import build_executable, emit_c
from functional import EMPTY_LIST, INT64_MAX, INT64_MIN, Cons, compare_values, encode, pretty
from modules import evaluate, prepare, with_arguments
from scalar import decimal_int, exact_json

ROOT = Path(__file__).resolve().parents[1]
ENGINES = ('interpreter', 'vm')
TREE = '''type Tree<a> = Leaf | Node(Tree<a>, a, Tree<a>) deriving Eq, Ord;
let rec insert x t = match t with
  | Leaf -> Node(Leaf, x, Leaf)
  | Node(l, y, r) -> if x < y then Node(insert(x, l), y, r)
                     else if y < x then Node(l, y, insert(x, r)) else t
  end in
let rec build xs = match xs with [] -> Leaf | [x, ..rest] -> insert(x, build(rest)) end in
'''


def run(source, *args, engine='interpreter'):
    unit = prepare(source)
    if args:
        unit = with_arguments(unit, list(args))
    return encode(evaluate(unit, engine=engine))


def both(test, source, *args):
    """Evaluate on the interpreter and the VM and require the same answer."""
    results = [run(source, *args, engine=engine) for engine in ENGINES]
    test.assertEqual(results[0], results[1], source)
    return results[0]


def type_of(source):
    return pretty(prepare(source).type)


def literal(value):
    """Diagram source for a Python test value: int, str, bool, tuple pair, list."""
    if type(value) is bool:
        return 'true' if value else 'false'
    if type(value) is int:
        return str(value) if value >= 0 else f'(0 - {-value})'
    if type(value) is str:
        return json.dumps(value)
    if type(value) is tuple:
        return f'({literal(value[0])}, {literal(value[1])})'
    return '[' + ', '.join(map(literal, value)) + ']'


def sign(a, b):
    return (a > b) - (a < b)


class Inference(unittest.TestCase):
    def test_comparison_operators_carry_class_constraints(self):
        self.assertEqual(type_of('fun x y -> x == y'), "Eq 'a => ('a -> ('a -> Bool))")
        self.assertEqual(type_of('fun x y -> x != y'), "Eq 'a => ('a -> ('a -> Bool))")
        for operator in ('<', '<=', '>', '>='):
            self.assertEqual(type_of(f'fun x y -> x {operator} y'),
                             "Ord 'a => ('a -> ('a -> Bool))")
        self.assertEqual(type_of('compare'), "Ord 'a => ('a -> ('a -> Int))")

    def test_constraints_generalize_and_resolve_per_use(self):
        source = 'let eq x y = x == y in (eq(1, 1), (eq("a", "b"), eq([(1, true)], [(1, true)])))'
        self.assertEqual(both(self, source), [True, [False, True]])

    def test_comparing_lists_constrains_only_the_element_type(self):
        self.assertEqual(type_of('fun xs y -> xs == [y]'), "Eq 'a => (['a] -> ('a -> Bool))")

    def test_functions_morphisms_plans_and_resources_have_no_instances(self):
        rejected = {
            '(fun x -> x) == (fun x -> x)': 'functions cannot be compared',
            'let eq x y = x == y in eq(fun x -> x, fun x -> x)': 'functions cannot be compared',
            '[fun x -> x + 1] < []': 'no Ord instance',
            '{f = fun x -> x} == {f = fun x -> x}': 'functions cannot be compared',
            'fun (h : Hom<Int, Int>) -> h == h': 'morphisms',
            'fun (p : Plan<Int, Int>) -> p == p': 'plans',
            'fun (p : Permit) -> p == p': 'resources',
            'fun (f : File) -> f < f': 'no Ord instance for File',
        }
        for source, message in rejected.items():
            with self.subTest(source=source), self.assertRaisesRegex(DiagramError, message):
                prepare(source)

    def test_constraint_is_checked_when_a_polymorphic_variable_is_solved(self):
        # Accepted: f's type stays a constrained variable until it is applied.
        self.assertEqual(type_of('fun f -> f == f'), "Eq 'a => ('a -> Bool)")
        with self.assertRaisesRegex(DiagramError, 'functions cannot be compared'):
            prepare('let same f = f == f in same(fun x -> x)')

    def test_open_records_keep_the_constraint_on_their_row(self):
        source = 'let eq r s = r.a == s.a && r == s in eq({a = 1, b = "x"}, {a = 1, b = "x"})'
        self.assertEqual(both(self, source), True)
        with self.assertRaisesRegex(DiagramError, 'functions cannot be compared'):
            prepare('let eq r s = r.a == s.a && r == s in eq({a = 1, f = fun x -> x}, {a = 1, f = fun x -> x})')


class Deriving(unittest.TestCase):
    def test_types_compare_only_when_they_derive(self):
        with self.assertRaisesRegex(DiagramError, 'add "deriving Eq"'):
            prepare('type T = A | B; A == B')
        with self.assertRaisesRegex(DiagramError, 'add "deriving Eq, Ord"'):
            prepare('type T = A | B; A < B')
        with self.assertRaisesRegex(DiagramError, 'derives Eq only; add Ord to its deriving clause'):
            prepare('type T = A | B deriving Eq; A < B')
        self.assertEqual(both(self, 'type T = A | B deriving Eq; (A == B, B == B)'), [False, True])

    def test_derived_order_is_constructor_position_then_fields(self):
        source = ('type Shape = Circle(Int) | Rect(Int, Int) deriving Eq, Ord;'
                  '(Circle(100) < Rect(0, 0), (compare(Rect(1, 3), Rect(1, 2)), Rect(1, 2) <= Rect(1, 2)))')
        self.assertEqual(both(self, source), [True, [1, True]])

    def test_derivation_is_checked_against_every_field(self):
        with self.assertRaisesRegex(DiagramError, 'cannot derive Eq for T: constructor B'):
            prepare('type T = A(Int) | B(Int -> Int) deriving Eq; 1')
        with self.assertRaisesRegex(DiagramError, 'derives Ord without Eq'):
            prepare('type T = A deriving Ord; 1')
        with self.assertRaisesRegex(DiagramError, 'only Eq and Ord'):
            prepare('type T = A deriving Show; 1')
        with self.assertRaisesRegex(DiagramError, 'only Eq and Ord'):
            prepare('type T = A deriving Eq, Eq; 1')
        with self.assertRaisesRegex(DiagramError, 'cannot derive Ord for U'):
            prepare('type T = A deriving Eq; type U = U(T) deriving Eq, Ord; 1')

    def test_parameterized_instances_require_the_parameter_class(self):
        self.assertEqual(both(self, 'type Box<a> = Box(a) deriving Eq; Box([1]) == Box([1])'), True)
        with self.assertRaisesRegex(DiagramError, 'functions cannot be compared'):
            prepare('type Box<a> = Box(a) deriving Eq; Box(fun x -> x) == Box(fun x -> x)')

    def test_recursive_structural_comparison(self):
        source = TREE + '(build([1, 3, 2]) == build([3, 1, 2]), (build([1]) < build([2]), Leaf < build([0])))'
        # build inserts from the end: both lists give root 2 with children 1 and 3.
        self.assertEqual(both(self, source), [True, [True, True]])
        self.assertEqual(both(self, TREE + 'build([2, 3, 1]) == build([2, 1, 3])'), False)
        chain = ('type Tree<a> = Leaf | Node(Tree<a>, a, Tree<a>) deriving Eq, Ord;'
                 'let rec chain k = if k == 0 then Leaf else Node(Leaf, k, chain(k - 1)) in '
                 'fun n -> (chain(n) == chain(n), compare(chain(n), chain(n + 1)))')
        for engine in ENGINES:
            with self.subTest(engine=engine):
                # 50,000-deep values: comparison must not use the host stack.
                self.assertEqual(run(chain, 50000, engine=engine), [True, -1])

    def test_instances_cross_module_boundaries(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            (folder / 'shapes.df').write_text(
                'pub type Shape = Circle(Int) | Rect(Int, Int) deriving Eq, Ord;\n'
                'pub type Box<a> = Box(a) deriving Eq;\n'
                'let same x y = x == y in {same = same, smaller = fun x y -> x < y}\n', encoding='utf-8')
            cases = {
                's.smaller(s::Circle(9), s::Rect(0, 0))': (0, 'true'),
                's.same(s::Box([1]), s::Box([1]))': (0, 'true'),
                's.same(fun x -> x, fun x -> x)': (1, 'functions cannot be compared'),
                's::Box(1) < s::Box(2)': (1, 'no Ord instance'),
            }
            for body, (status, expected) in cases.items():
                with self.subTest(body=body):
                    (folder / 'use.df').write_text(f'import "shapes.df" as s;\n{body}\n', encoding='utf-8')
                    result = subprocess.run([sys.executable, str(ROOT / 'catlang.py'), 'fun', str(folder / 'use.df')],
                                            capture_output=True, text=True, timeout=120)
                    self.assertEqual(result.returncode, status, result.stderr)
                    self.assertIn(expected, result.stdout + result.stderr)

    def test_json_arguments_build_values_with_their_rank(self):
        source = 'pub type T = A | B(Int) deriving Eq, Ord; fun x -> x < B(0)'
        self.assertEqual(run(source, {'constructor': 'A', 'fields': []}), True)
        self.assertEqual(run(source, {'constructor': 'B', 'fields': [1]}), False)


class Laws(unittest.TestCase):
    """Eq is an equivalence; compare is a total order agreeing with ==."""

    def values(self, rng, depth=0):
        kind = rng.randrange(5 if depth < 2 else 3)
        if kind == 0:
            return rng.choice([-2, -1, 0, 1, 2, INT64_MIN, INT64_MAX, 1 << 70, -(1 << 70)])
        if kind == 1:
            return rng.choice(['', 'a', 'b', 'ab', 'é', 'z', '🙂', 'é', 'A'])
        if kind == 2:
            return rng.choice([True, False])
        if kind == 3:
            return (self.values(rng, depth + 1), self.values(rng, depth + 1))
        return [self.values(rng, depth + 1) for _ in range(rng.randrange(3))]

    def same_shape(self, rng):
        # Values of one type: vary the leaves of a fixed shape.
        template = self.values(rng)

        def vary(x):
            if type(x) is bool:
                return rng.choice([True, False])
            if type(x) is int:
                return rng.choice([-1, 0, 1, INT64_MIN, 1 << 70])
            if type(x) is str:
                return rng.choice(['', 'a', 'ab', 'é', '🙂'])
            if type(x) is tuple:
                return (vary(x[0]), vary(x[1]))
            item = x[0] if x else 0
            return [vary(item) for _ in range(rng.randrange(3))]
        return [vary(template) for _ in range(3)]

    def test_compare_matches_lexicographic_reference_on_both_engines(self):
        rng = random.Random(7)
        checked = 0
        while checked < 25:
            a, b, c = self.same_shape(rng)
            # Python orders tuples, lists, str (by code point) and bool the same
            # way Diagram does, so it serves as the reference here.
            source = (f'let a = {literal(a)} in let b = {literal(b)} in let c = {literal(c)} in '
                      '(compare(a, b), (a == b, (a < b, (a == a, (compare(b, c), compare(a, c))))))')
            try:
                prepare(source)
            except DiagramError:
                continue  # an empty list literal with no element type to infer
            checked += 1
            ab, bc, ac = sign(a, b), sign(b, c), sign(a, c)
            with self.subTest(a=a, b=b, c=c):
                result = both(self, source)
                self.assertEqual(result, [ab, [ab == 0, [ab < 0, [True, [bc, ac]]]]])
                if ab <= 0 and bc <= 0:
                    self.assertLessEqual(ac, 0)  # transitivity

    def test_reference_comparison_is_antisymmetric_and_iterative(self):
        rng = random.Random(11)

        def value(x):
            if type(x) is tuple:
                return (value(x[0]), value(x[1]))
            if type(x) is list:
                result = EMPTY_LIST
                for item in reversed(x):
                    result = Cons(value(item), result)
                return result
            return x
        for _ in range(200):
            a, b, _ = self.same_shape(rng)
            self.assertEqual(compare_values(value(a), value(b)), sign(a, b))
            a, b = value(a), value(b)
            self.assertEqual(compare_values(a, b), -compare_values(b, a))
            self.assertEqual(compare_values(a, a), 0)

    def test_text_order_is_code_point_order(self):
        # UTF-8 byte order and code point order agree, so a native byte
        # comparison can implement the same order later.
        words = ['', 'a', 'z', 'é', 'é', '🙂', 'ｚ', 'A']
        for x in words:
            for y in words:
                self.assertEqual(sign(x.encode(), y.encode()), sign(x, y))
                self.assertEqual(both(self, f'compare({json.dumps(x)}, {json.dumps(y)})'), sign(x, y))


@unittest.skipUnless(shutil.which(os.environ.get('CC', 'cc')), 'C compiler required')
class CrossBackend(unittest.TestCase):
    def native(self, program, *args):
        with tempfile.TemporaryDirectory() as directory:
            binary = build_executable(program, Path(directory) / 'compare')
            env = {**os.environ, 'PYTHONHOME': '/no-python-runtime'}
            env.pop('DIAGRAM_FUEL', None)
            return subprocess.run([binary, *map(str, args)], capture_output=True, text=True, env=env)

    def test_int_comparisons_agree_on_every_backend(self):
        source = 'fun (x : Int) (y : Int) -> (x == y, (x != y, (x < y, (x <= y, (x > y, x >= y)))))'
        program = compile_unit(prepare(source))
        boundary = (INT64_MIN, INT64_MIN + 1, -1, 0, 1, INT64_MAX - 1, INT64_MAX)
        pairs = [(a, b) for a in boundary for b in boundary]
        for a, b in pairs:
            expected = [a == b, [a != b, [a < b, [a <= b, [a > b, a >= b]]]]]
            with self.subTest(a=a, b=b):
                self.assertEqual(both(self, source, a, b), expected)
                flat = [a == b, a != b, a < b, a <= b, a > b, a >= b]
                self.assertEqual(list(program.run([a, b])), flat)
        # One native build, checked on a sample of the boundary pairs.
        for a, b in pairs[::5]:
            with self.subTest(native=(a, b)):
                result = self.native(program, a, b)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(json.loads(result.stdout)['values'], list(program.run([a, b])))

    def test_text_equality_agrees_on_every_backend(self):
        source = 'fun (x : Text) y -> x == y'
        program = compile_unit(prepare(source))
        for a, b in (('', ''), ('é', 'é'), ('🙂', '🙂'), ('ab', 'a')):
            with self.subTest(a=a, b=b):
                self.assertEqual(both(self, source, a, b), a == b)
                self.assertEqual(list(program.run([a, b])), [a == b])
                result = self.native(program, a, b)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(json.loads(result.stdout)['values'], [a == b])

    def test_list_equality_agrees_on_every_backend(self):
        source = 'fun (x : Int) y -> [x] == [y]'
        program = compile_unit(prepare(source))
        for a, b in ((INT64_MIN, INT64_MAX), (-5, -5)):
            self.assertEqual(both(self, source, a, b), a == b)
            self.assertEqual(program.run([a,b]), (a == b,))
            result = self.native(program, a, b)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)['values'], [a == b])

    def test_native_rejects_comparisons_it_cannot_compute(self):
        unsupported = {
            'fun (x : Text) y -> [x] == [y]': 'not support == on \\[Text\\]',
            'type Tree = Leaf | Node(Tree, Int, Tree) deriving Eq, Ord; fun x -> Leaf == Node(Leaf, x, Leaf)': 'recursive data type',
            'type Color = Red | Blue deriving Eq, Ord; fun (c : Color) -> c == Red': 'entry boundary does not support data type',
        }
        for source, message in unsupported.items():
            with self.subTest(source=source), self.assertRaisesRegex(DiagramError, message):
                compile_unit(prepare(source))


class Integers(unittest.TestCase):
    """Int is the mathematical integers; fixed widths are explicit types."""

    def test_int_is_arbitrary_precision_on_both_engines(self):
        source = 'let rec pow b e = if e == 0 then 1 else b * pow(b, e - 1) in fun e -> (pow(2, e) - 1, pow(2, e) > 9223372036854775807)'
        self.assertEqual(both(self, source, 200), [(1 << 200) - 1, True])

    def test_native_never_truncates_int(self):
        # Native Int is the signed 64-bit subset: out-of-range constants are
        # rejected at build time and overflow stops the program (status 1).
        with self.assertRaisesRegex(DiagramError, '64-bit'):
            emit_c(compile_unit(prepare(f'fun x -> x + {1 << 64}')))
        program = compile_unit(prepare('fun x y -> x * y'))
        self.assertEqual(list(program.run([1 << 40, 1 << 40])), [1 << 80])
        if shutil.which(os.environ.get('CC', 'cc')):
            self.assertIn('overflow', CrossBackend.native(None, program, 1 << 40, 1 << 40).stderr)

    def test_very_large_results_print_and_parse_exactly(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'double.df'
            source.write_text('fun x -> x * 2\n', encoding='utf-8')
            big = 7 ** 9000  # 7606 digits, beyond Python's default 4300-digit limit
            argument = exact_json([big])
            result = subprocess.run([sys.executable, str(ROOT / 'catlang.py'), 'fun', str(source),
                                     '--args', argument], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            printed = json.loads(result.stdout, parse_int=decimal_int)
            self.assertEqual(printed['value'], 2 * big)

    def test_int64_is_checked(self):
        self.assertEqual(both(self, 'int64.add(int64.max, int64.neg(int64.from_int(1)))'), INT64_MAX - 1)
        self.assertEqual(both(self, '(int64.min, int64.to_int(int64.max) + 1)'), [INT64_MIN, INT64_MAX + 1])
        self.assertEqual(both(self, 'int64.div(int64.from_int(0 - 7), int64.from_int(2))'), -4)
        overflowing = ('int64.add(int64.max, int64.from_int(1))',
                       'int64.sub(int64.min, int64.from_int(1))',
                       'int64.mul(int64.max, int64.from_int(2))',
                       'int64.neg(int64.min)',
                       'int64.div(int64.min, int64.from_int(0 - 1))',
                       'int64.from_int(9223372036854775808)')
        for source in overflowing:
            for engine in ENGINES:
                with self.subTest(source=source, engine=engine), \
                        self.assertRaisesRegex(DiagramError, 'Int64 overflow'):
                    run(source, engine=engine)
        with self.assertRaisesRegex(DiagramError, 'division by zero'):
            run('int64.mod(int64.from_int(1), int64.from_int(0))')

    def test_word64_is_modular(self):
        cases = {
            'word64.add(word64.max, word64.from_int(1))': 0,
            'word64.sub(word64.from_int(0), word64.from_int(1))': (1 << 64) - 1,
            'word64.mul(word64.from_int(4294967296), word64.from_int(4294967296))': 0,
            'word64.neg(word64.from_int(1))': (1 << 64) - 1,
            'word64.from_int(0 - 1)': (1 << 64) - 1,
            'word64.to_int(word64.from_int(18446744073709551617))': 1,
            'word64.div(word64.max, word64.from_int(2))': (1 << 63) - 1,
        }
        for source, expected in cases.items():
            with self.subTest(source=source):
                self.assertEqual(both(self, source), expected)

    def test_fixed_width_types_are_distinct_and_ordered(self):
        with self.assertRaisesRegex(DiagramError, 'Int64 versus Int'):
            prepare('int64.from_int(1) == 1')
        with self.assertRaisesRegex(DiagramError, 'Word64 versus Int64'):
            prepare('word64.from_int(1) == int64.from_int(1)')
        self.assertEqual(both(self, '(int64.min < int64.from_int(0), word64.from_int(0) < word64.max)'),
                         [True, True])

    def test_fixed_width_arguments_are_range_checked(self):
        source = 'fun (x : Int64) (y : Word64) -> (int64.to_int(x), word64.to_int(y))'
        self.assertEqual(run(source, INT64_MIN, (1 << 64) - 1), [INT64_MIN, (1 << 64) - 1])
        with self.assertRaisesRegex(DiagramError, 'outside the Int64 range'):
            run(source, INT64_MAX + 1, 0)
        with self.assertRaisesRegex(DiagramError, 'outside the Word64 range'):
            run(source, 0, -1)


if __name__ == '__main__':
    unittest.main()
