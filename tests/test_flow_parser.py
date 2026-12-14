"""Structural comparison of native and reference expression parsers."""
import json
import os
import random
import shutil
import subprocess
import sys
import unittest
from unittest.mock import patch

from core import DiagramError
from flow_parser import BOOTSTRAP, ROOT, SOURCE, _helper, decode, kinds, parse
from functional import Parser
from modules import evaluate, prepare, split_imports, with_arguments


class ExpressionGrammar(unittest.TestCase):
    def test_reference_default_and_unsupported_syntax(self):
        with patch.dict(os.environ, {'DIAGRAM_PARSER': 'python'}), \
                patch('flow_parser._helper', side_effect=AssertionError('unexpected helper')):
            Parser('1 + 2').parse()
        with patch.dict(os.environ, {'DIAGRAM_PARSER': 'native'}), \
                patch('flow_parser._helper', side_effect=AssertionError('unexpected helper')):
            for source in ('pub type A = A;', 'pub type T = A | B;'):
                self.assertIsNone(parse(Parser(source)))
                Parser(source).parse()

    def test_reject_malformed_events(self):
        parser = Parser('x + 1')
        for payload in ('', 'v0;v0;', 'l0;', 'v0;o1;', 'v3;', 'v0;?', 'r0;', 'v0;o2;'):
            with self.subTest(payload=payload), self.assertRaisesRegex(DiagramError, 'invalid Diagram'):
                decode(parser, 'v+l', payload)

    def test_diagram_reference_parser_and_vm(self):
        unit = prepare(SOURCE.read_text())
        for stream, result in [('v+l*l','v0;e0;l2;e2;l4;e4;o3;o1;'), ('l+', '!2'), ('(v', '!2'),
                               ('FvAv', 'v3;e3;f1;'), ('v(l,)', '!4'), ('', '!0')]:
            for engine in ('interpreter','vm'):
                self.assertEqual(evaluate(with_arguments(unit, [stream]), engine=engine), result)


@unittest.skipUnless(shutil.which(os.environ.get('CC','cc')), 'C compiler required')
class NativeParser(unittest.TestCase):
    def setUp(self):
        patcher = patch.dict(os.environ, {'DIAGRAM_PARSER':'python'})
        patcher.start()
        self.addCleanup(patcher.stop)

    def compare(self, source):
        with self.subTest(source=source):
            reference = Parser(source)
            expected = reference.parse()
            native = Parser(source)
            _helper()
            with patch.dict(os.environ, {'DIAGRAM_PARSER': 'native'}), \
                    patch.object(Parser, 'expr', side_effect=AssertionError('reference fallback')):
                actual = native.parse()
            self.assertEqual(actual, expected)
            self.assertEqual(list(reference.match_sites.values()), list(native.match_sites.values()))
            stack = [(actual, expected)]
            while stack:
                a, b = stack.pop()
                if isinstance(a, tuple):
                    self.assertEqual(getattr(a, 'offset', None), getattr(b, 'offset', None))
                    stack.extend(zip(a, b))

    def test_standalone_and_reproducible_bootstrap(self):
        generated = subprocess.run(
            [sys.executable, str(ROOT/'catlang.py'), 'flow-native-c', str(SOURCE),
             '--no-diagram-fold'], capture_output=True, text=True, check=True,
            env={**os.environ, 'CC':'/nonexistent-cc'})
        self.assertEqual(generated.stdout, BOOTSTRAP.read_text())
        binary = _helper()[1]
        output = subprocess.run([binary, 'Bvv=v+lNv(l)'], capture_output=True, text=True,
                                env={'PYTHONHOME':'/no-python-runtime'}, check=True)
        self.assertEqual(json.loads(output.stdout)['values'], ['v4;e4;l6;e6;o5;f2;v8;l10;e10;a10;e11;b1;'])

    def test_bindings_calls_and_conditionals(self):
        for source in (
                'fun a b -> a(b)(b)', 'fun a -> fun b -> a.b(c,d).value',
                'let rec loop a b=if a == 0 then b else loop(a-1,b*a) in loop(10,1)',
                'let x = () in let y = (x,2) in fst(y)',
                '(f)(1)', '((a+b)).x', 'f()()','-f(-a,b.c).x', 'if x then if y then a else b else c',
                '// café\n"λ🙂" ++ "x"', 'f(1, fun a -> (a,a))',
                'x < y && y <= z || z != 1', '((a + b) * c) / 5 % 2'):
            self.compare(source)

    def test_parser_reads_itself_and_reproduces_its_compiled_program(self):
        from flow_functional import compile_unit
        source = SOURCE.read_text()
        self.compare(source)
        reference = compile_unit(prepare(source)).dumps()
        with patch.dict(os.environ, {'DIAGRAM_PARSER':'native'}), \
                patch.object(Parser, 'expr', side_effect=AssertionError('reference fallback')):
            self.assertEqual(compile_unit(prepare(source)).dumps(), reference)

    def test_nested_groups_and_pair_bindings(self):
        self.compare('let (x,y)=(1,2) in x+y')
        self.compare('let rec a x=b(x) and b y=let rec f z=z in f(y) in a(3)')
        self.compare('let rec a x=x and b y=a(y) in let rec g z=b(z) in g(1)')
        with self.assertRaisesRegex(DiagramError, 'duplicate name'):
            parse(Parser('let rec a x=x and a y=y in a'))
        self.compare('let (_,y)=(0,1) in y')
        self.compare('let {a=(x,y),..}=r in x+y')

    def test_typed_lambdas_and_ascriptions(self):
        for source in ('fun (n:Int) -> n', '(1:Int)', '(a,b: (Int,Int))',
                       'let id (x: [Bool]) = x in id([])',
                       'let rec f (x:Int) y = f(x,y) in f',
                       'fun (f: Int -> Int) (x: Int) -> f(x)',
                       'fun (s: {p:{x:Int},y:Text}) -> s.p.x'):
            self.compare(source)

    def test_lists_records_and_updates(self):
        for source in ('[]', '[1,2,..xs]', '[..f(1)]', '[[1,2],[],[3]]',
                       '{x,z={a=1,b=y},y}', '{}', '{x with z=[1,2],y}',
                       '{make(x) with a=1}.a', '[{x=1},{x=2}]',
                       '[1,2](x)', '{ {a=1} with a=2 }'):
            self.compare(source)

    def test_match_arms_and_pattern_diagnostics(self):
        self.compare('match xs with | [] -> 0 | [x,..rest] -> x end')
        self.compare('match x with a::Ok(y) -> a::Ok(y) | _ -> a::Err end')
        source = ('type T = A(Bool) | B; fun x -> match x with '
                  'A(z) -> match z with true -> 1 end | B -> 2 | B -> 3 end')
        expected = prepare(source, check_patterns=True)
        self.assertEqual(len(expected.pattern_issues), 2)
        with patch.dict(os.environ, {'DIAGRAM_PARSER':'native'}), \
                patch.object(Parser, 'expr', side_effect=AssertionError('reference fallback')):
            actual = prepare(source, check_patterns=True)
        self.assertEqual(actual.expr, expected.expr)
        self.assertEqual(actual.pattern_issues, expected.pattern_issues)

    def test_random_precedence(self):
        rng = random.Random(431)
        ops = '|| && == != <= >= < > + - ++ * / %'.split()
        for _ in range(60):
            source = 'x' + ''.join(' '+rng.choice(ops)+' '+rng.choice(
                ['x', '1', '-x', '(x+y)', 'a(b,c)', 'a.x']) for _ in range(rng.randrange(1,10)))
            self.compare(source)

    def test_repository_expressions(self):
        files = [path for folder in ('compiler', 'examples', 'stdlib')
                 for path in (ROOT/folder).rglob('*.df')]
        self.assertGreaterEqual(len(files), 56)
        for path in files:
            with self.subTest(path=path.relative_to(ROOT)):
                _, source = split_imports(path.read_text())
                self.compare(source)

    def test_long_left_associative_chain(self):
        payload = subprocess.run([_helper()[1], 'l' + '-l'*2048],
                                 capture_output=True, text=True, check=True)
        tree = json.loads(payload.stdout)['values'][0]
        self.assertEqual(tree, 'l0;e0;' + ''.join(f'l{i+1};e{i+1};o{i};' for i in range(1,4096,2)))

    def test_reference_diagnostics_on_malformed_or_out_of_subset_source(self):
        for source in ('x+', 'a(b,)', 'let rec f = in f', 'fun -> a', '(a,)',
                       'match x with | -> x end', 'match x with _ -> end',
                       'let (x,0)=(1,0) in x', 'a::lower', 'fun (x:) -> x', '(x:)', 'if true then 1', 'a.', 'x y', '1 | 2', '[1,]', '[..xs,2]', '{x with}', '{a,a}', '{a=2,}', 'if x then else 0'):
            with self.subTest(source=source):
                self.assertIsNone(parse(Parser(source)))
                with self.assertRaises(DiagramError) as expected:
                    Parser(source).parse()
                with patch.dict(os.environ, {'DIAGRAM_PARSER':'native'}), \
                        self.assertRaises(DiagramError) as actual:
                    Parser(source).parse()
                self.assertEqual(str(actual.exception), str(expected.exception))

    def test_frontend_selects_native_and_short_circuits(self):
        source = 'let rec f n = n == 0 || f(n-1) in f(60) && (true || 1 / 0 == 2)'
        _helper()
        with patch.dict(os.environ, {'DIAGRAM_PARSER':'native'}), \
                patch.object(Parser, 'expr', side_effect=AssertionError('reference fallback')):
            unit = prepare(source)
            for engine in ('interpreter','vm'):
                self.assertIs(evaluate(unit, engine=engine), True)
        self.assertEqual(kinds(Parser('if true then x else 1').ts[:-1]), 'IlTvEl')
