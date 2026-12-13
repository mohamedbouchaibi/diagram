"""Ordinary programs must run: no default fuel, deep recursion, large modules."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest import mock

import functional
from core import DiagramError
from flow_functional import compile_unit
from flow_native import build_executable
from functional import Cons, EMPTY_LIST, Evaluator, Scope, encode, execute
from functional_vm import Compiler, FunctionalVM, OP_ADD, OP_CLOSURE, OP_SUB, OP_TICK, _BINARY_OPS
from modules import evaluate, prepare, with_arguments
from scalar import decimal_text, exact_json

ROOT = Path(__file__).resolve().parents[1]
ENGINES = ('interpreter', 'vm')
FIB = 'let rec fib n = if n < 2 then n else fib(n - 1) + fib(n - 2) in fib'
SUM = 'let rec sum n = if n == 0 then 0 else n + sum(n - 1) in sum'


def run(source, *args, engine='interpreter', fuel=None):
    unit = prepare(source)
    if args:
        unit = with_arguments(unit, list(args))
    return encode(evaluate(unit, fuel, engine=engine))


class FuelIsOptIn(unittest.TestCase):
    def test_programs_beyond_the_old_default_run_without_fuel(self):
        # fib(22) needs about 600,000 steps; the old default was 100,000.
        for engine in ENGINES:
            with self.subTest(engine=engine):
                self.assertEqual(run(FIB, 22, engine=engine), 17711)

    def test_explicit_fuel_still_bounds_evaluation(self):
        for engine in ENGINES:
            with self.subTest(engine=engine), self.assertRaisesRegex(DiagramError, 'fuel exhausted'):
                run(FIB, 22, engine=engine, fuel=1000)

    def test_invalid_fuel_is_rejected(self):
        for fuel in (0, -1, 1.5, '10'):
            with self.subTest(fuel=fuel), self.assertRaisesRegex(DiagramError, 'fuel must be'):
                evaluate(prepare('1'), fuel)
        self.assertEqual(execute('1 + 1')[1], 2)

    def test_cli_runs_without_fuel_flag(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'fib.df'
            source.write_text(FIB + '\n')
            result = subprocess.run([sys.executable, str(ROOT / 'catlang.py'), 'fun', str(source),
                                     '--args', '[21]'], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)['value'], 10946)


class DeepRecursion(unittest.TestCase):
    def test_non_tail_recursion_is_bounded_by_memory_not_host_stack(self):
        # The interpreter previously failed near depth 1,000.
        for engine in ENGINES:
            with self.subTest(engine=engine):
                self.assertEqual(run(SUM, 100_000, engine=engine), 5_000_050_000)

    def test_deep_structural_evaluation(self):
        source = ('let rec build n = if n == 0 then [] else [n, ..build(n - 1)] in '
                  'let rec total xs = match xs with [] -> 0 | [x, ..rest] -> x + total(rest) end in '
                  'fun n -> total(build(n))')
        for engine in ENGINES:
            with self.subTest(engine=engine):
                self.assertEqual(run(source, 50_000, engine=engine), 1_250_025_000)

    def test_deep_result_encoding_and_json_output(self):
        source = ('type Chain = End | Link(Int, Chain); '
                  'let rec build n = if n == 0 then End else Link(n, build(n - 1)) in '
                  'fun n -> build(n)')
        unit = prepare(source)
        for engine in ENGINES:
            with self.subTest(engine=engine):
                value = evaluate(with_arguments(unit, [1500]), engine=engine)
                encoded = encode(value)
                node = encoded
                for number in range(1500, 0, -1):
                    self.assertEqual(node['constructor'], 'Link')
                    self.assertEqual(node['fields'][0], number)
                    node = node['fields'][1]
                self.assertEqual(node, {'constructor': 'End', 'fields': []})
                output = exact_json({'value': encoded})
                self.assertEqual(output.count('"constructor"'), 1501)

    def test_deep_json_with_unbounded_int(self):
        number = 10 ** 5000
        value = number
        for _ in range(1200):
            value = [value]
        output = exact_json(value)
        self.assertEqual(output, '[' * 1200 + decimal_text(number) + ']' * 1200)

    def test_large_and_nested_list_output(self):
        flat = EMPTY_LIST
        for number in range(99_999, -1, -1):
            flat = Cons(number, flat)
        encoded = encode(flat)
        self.assertEqual(len(encoded), 100_000)
        self.assertEqual((encoded[0], encoded[-1]), (0, 99_999))

        nested = EMPTY_LIST
        for _ in range(1500):
            nested = Cons(nested, EMPTY_LIST)
        encoded = encode(nested)
        for _ in range(1500):
            self.assertEqual(len(encoded), 1)
            encoded = encoded[0]
        self.assertEqual(encoded, [])


@unittest.skipUnless(shutil.which(os.environ.get('CC', 'cc')), 'C compiler required')
class NativeLimits(unittest.TestCase):
    def native(self, source, *args, fuel=None):
        with tempfile.TemporaryDirectory() as directory:
            binary = build_executable(compile_unit(prepare(source)), Path(directory) / 'program')
            env = {k: v for k, v in os.environ.items() if k != 'DIAGRAM_FUEL'}
            if fuel is not None:
                env['DIAGRAM_FUEL'] = str(fuel)
            return subprocess.run([binary, *map(str, args)], capture_output=True, text=True,
                                  env=env, timeout=120)

    def test_hundred_million_step_loop(self):
        loop = 'let rec go i acc = if i == 0 then acc else go(i - 1, acc + i % 7) in fun n -> go(n, 0)'
        result = self.native(loop, 100_000_000)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), {'values': [299_999_997]})

    def test_deep_native_recursion_and_clean_overflow(self):
        # Previously limited to 1,024 nested calls.
        result = self.native(SUM, 1_000_000)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), {'values': [500_000_500_000]})
        result = self.native(SUM, 100_000_000)
        self.assertEqual(result.returncode, 3)
        self.assertIn('call depth exceeded', result.stderr)

    def test_native_text_recursion_beyond_old_limit(self):
        # Text programs were limited to 256 nested calls.
        source = 'let rec pad n = if n == 0 then "" else "a" ++ pad(n - 1) in fun n -> length(pad(n))'
        result = self.native(source, 5000)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), {'values': [5000]})


class Scoping(unittest.TestCase):
    def test_let_rec_does_not_leak_into_the_enclosing_scope(self):
        source = ('let f x = x + 100 in '
                  'let g = (let rec f n = if n == 0 then 0 else f(n - 1) in f) in '
                  '(f(1), g(3))')
        for engine in ENGINES:
            with self.subTest(engine=engine):
                self.assertEqual(run(source, engine=engine), [101, 0])

    def test_closures_capture_lexical_bindings(self):
        source = 'let x = 1 in let f y = x + y in let x = 10 in (f(0), x)'
        for engine in ENGINES:
            with self.subTest(engine=engine):
                self.assertEqual(run(source, engine=engine), [1, 10])

    def test_shadowing_across_flattened_scopes(self):
        depth = Scope.FLATTEN * 5
        source = 'let x = 0 in ' + 'let x = x + 1 in ' * depth + 'x'
        for engine in ENGINES:
            with self.subTest(engine=engine):
                self.assertEqual(run(source, engine=engine), depth)

    def test_mutual_recursion(self):
        source = ('let rec even n = if n == 0 then true else odd(n - 1) '
                  'and odd n = if n == 0 then false else even(n - 1) in (even(10001), odd(10001))')
        for engine in ENGINES:
            with self.subTest(engine=engine):
                self.assertEqual(run(source, engine=engine), [False, True])

    def test_scope_is_a_read_only_mapping(self):
        scope = Scope({'a': 1}).bind('b', 2).child({'a': 3})
        self.assertEqual((scope['a'], scope['b'], scope.get('c', 4)), (3, 2, 4))
        self.assertEqual(dict(scope.items()), {'a': 3, 'b': 2})
        self.assertIn('b', scope)
        self.assertNotIn('c', scope)

    def test_engines_accept_plain_dict_environments(self):
        unit = prepare('fun x -> x + 1')
        for engine in (Evaluator(), FunctionalVM()):
            fn = engine.eval(unit.expr, dict(unit.values))
            self.assertEqual(Evaluator().eval(('app', ('var', 'f'), ('lit', 4)), {'f': fn}), 5)


class LargeModules(unittest.TestCase):
    def test_ten_thousand_top_level_definitions(self):
        count = 10_000
        source = ''.join(f'let d{i} x = x + {i} in\n' for i in range(count)) + f'd{count - 1}(1)\n'
        unit = prepare(source)
        for engine in ENGINES:
            with self.subTest(engine=engine):
                self.assertEqual(evaluate(unit, engine=engine), count)

    def test_excessive_nesting_is_a_diagnostic(self):
        source = '(' * 200_000 + '1' + ')' * 200_000
        with self.assertRaisesRegex(DiagramError, 'nested too deeply'):
            prepare(source)

    def test_excessive_nesting_from_the_cli_is_not_a_traceback(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'deep.df'
            source.write_text('(' * 200_000 + '1' + ')' * 200_000)
            result = subprocess.run([sys.executable, str(ROOT / 'catlang.py'), 'fun', str(source)],
                                    capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 1)
            self.assertIn('nested too deeply', result.stderr)
            self.assertNotIn('Traceback', result.stderr)

    def test_deep_falls_back_when_platform_rejects_large_stack_size(self):
        attempts = []
        cap = 64 * 1024 * 1024
        real_stack_size = threading.stack_size
        limit_before = sys.getrecursionlimit()

        def fake_stack_size(*args):
            if not args:
                return real_stack_size()
            size = args[0]
            attempts.append(size)
            if size > cap:
                raise ValueError(f'size not valid: {size} bytes')
            return real_stack_size(size)

        with mock.patch.object(functional.threading, 'stack_size', side_effect=fake_stack_size):
            observed_limit = functional.deep(sys.getrecursionlimit)()
        expected_limit = max(limit_before, functional.DEEP_RECURSION_LIMIT * cap // functional.DEEP_STACK_BYTES)
        self.assertEqual(observed_limit, expected_limit)
        self.assertLess(observed_limit, functional.DEEP_RECURSION_LIMIT)
        self.assertEqual(sys.getrecursionlimit(), limit_before)
        self.assertEqual(attempts[0], functional.DEEP_STACK_BYTES)
        self.assertIn(cap, attempts)
        self.assertEqual(attempts[-1], real_stack_size())

    def test_deep_leaves_recursion_limit_alone_on_default_stack_fallback(self):
        real_stack_size = threading.stack_size
        limit_before = sys.getrecursionlimit()

        def reject_custom_sizes(*args):
            if not args:
                return real_stack_size()
            if args[0] > 0:
                raise ValueError(f'size not valid: {args[0]} bytes')
            return real_stack_size(args[0])

        with mock.patch.object(functional.threading, 'stack_size', side_effect=reject_custom_sizes):
            observed_limit = functional.deep(sys.getrecursionlimit)()
        self.assertEqual(observed_limit, limit_before)
        self.assertEqual(sys.getrecursionlimit(), limit_before)

    def test_deep_falls_back_when_worker_start_fails_on_large_stack(self):
        real_start = threading.Thread.start
        calls = []

        def flaky_start(thread):
            calls.append(1)
            if len(calls) == 1:
                raise RuntimeError("can't start new thread")
            return real_start(thread)

        with mock.patch.object(functional.threading.Thread, 'start', autospec=True, side_effect=flaky_start):
            self.assertEqual(functional.deep(lambda: 'ok')(), 'ok')
        self.assertEqual(len(calls), 2)

    def test_deep_restores_recursion_limit_if_worker_cannot_start(self):
        limit_before = sys.getrecursionlimit()
        limits_before = list(functional._deep_limits)
        with mock.patch.object(functional.threading.Thread, 'start', side_effect=RuntimeError('boom')):
            with self.assertRaisesRegex(RuntimeError, 'boom'):
                functional.deep(lambda: None)()
        self.assertEqual(sys.getrecursionlimit(), limit_before)
        self.assertEqual(functional._deep_limits, limits_before)


PARTIAL = """type Shape = Circle(Int) | Square(Int) | Triangle(Int);
let area s =
  match s with
  | Circle(r) -> 3 * r * r
  | Square(w) -> w * w
  | Circle(_) -> 0
  end in
fun n -> area(Triangle(n))
"""


class PatternCoverage(unittest.TestCase):
    def test_cli_warns_about_missing_and_unreachable_cases(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'shapes.df'
            source.write_text(PARTIAL)
            result = subprocess.run([sys.executable, str(ROOT / 'catlang.py'), 'fun-check', str(source)],
                                    capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('warning: match is missing a case for Triangle(_)\n  --> shapes.df:3:3', result.stderr)
            self.assertIn('warning: case 3 is covered by earlier cases\n  --> shapes.df:6:5', result.stderr)

    def test_runtime_match_failure_is_located(self):
        for engine in ENGINES:
            with self.subTest(engine=engine), self.assertRaisesRegex(
                    DiagramError, r'<expression>: at offset 71: non-exhaustive match'):
                run(PARTIAL, 2, engine=engine)

    def test_cli_shows_runtime_failure_in_source(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'shapes.df'
            source.write_text(PARTIAL)
            for engine in ENGINES:
                result = subprocess.run([sys.executable, str(ROOT / 'catlang.py'), 'fun', str(source),
                                         '--engine', engine, '--args', '[2]'],
                                        capture_output=True, text=True, timeout=120)
                self.assertEqual(result.returncode, 1)
                self.assertIn('error: non-exhaustive match', result.stderr)
                self.assertIn('shapes.df:3:3\n  3 |   match s with', result.stderr)


class VMCode(unittest.TestCase):
    def code(self, source, ticks):
        found = []
        def walk(code):
            for instruction in code.ops:
                found.append(instruction[0])
                if instruction[0] == OP_CLOSURE:
                    walk(instruction[1])
        walk(Compiler(track_fuel=ticks).finish(prepare(source).ir))
        return found

    def test_unfueled_code_has_no_ticks_and_fuses_primitives(self):
        ops = self.code(FIB, ticks=False)
        self.assertNotIn(OP_TICK, ops)
        self.assertEqual(sum(op in _BINARY_OPS.values() for op in ops), 4)
        self.assertEqual(sum(op in (OP_ADD, OP_SUB) for op in ops), 3)
        self.assertIn(OP_TICK, self.code(FIB, ticks=True))

    def test_fuel_accounting_matches_the_interpreter(self):
        unit = with_arguments(prepare(FIB), [6])
        for fuel in range(1, 400, 7):
            outcomes = []
            for engine in ENGINES:
                try:
                    outcomes.append(encode(evaluate(unit, fuel, engine=engine)))
                except DiagramError as error:
                    outcomes.append(str(error))
            self.assertEqual(outcomes[0], outcomes[1], fuel)


if __name__ == '__main__':
    unittest.main()
