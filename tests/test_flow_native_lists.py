"""Typed list ports, heap pressure and caller roots in standalone Flow."""
import json
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import tempfile
import unittest

from core import DiagramError
from flow_diagram_fold import fold
from flow_functional import compile_unit
from flow_ir import Program
from flow_native import build_executable
from functional import encode
from modules import evaluate, prepare, with_arguments

ROOT = Path(__file__).resolve().parents[1]
WINDOW = (ROOT / 'examples/native-list-heap.df').read_text()
SUM = '''let rec sum xs acc = match xs with
    [] -> acc | [x,..tail] -> sum(tail,acc+x) end in sum'''


def program(params, ops, results, returns):
    return Program.from_data({'format': 'diagram-flow-v1', 'results': results,
                              'blocks': [{'params': params, 'ops': ops,
                                          'end': ['return', returns]}]})


class ListFlow(unittest.TestCase):
    def test_handles_cannot_be_forged_or_reinterpreted(self):
        for params, ops, result in (
            (['Int'], [['list_Int_tail', 0]], '[Int]'),
            (['[Bool]'], [['list_Int_empty', 0]], 'Bool'),
            (['Bool','[Int]'], [['list_Int_cons', 0, 1]], '[Int]'),
            (['[Int]'], [['add', 0, 0]], 'Int'),
            (['[Int]'], [], 'Int'),
            (['[[Int]]'], [], '[[Int]]'),
        ):
            with self.subTest(params=params, ops=ops), self.assertRaises(DiagramError):
                program(params, ops, [result], [len(params)+len(ops)-1])

    def test_types_and_demanded_projection(self):
        p = compile_unit(prepare(SUM))
        self.assertEqual(Program.loads(p.dumps()).run([[1,2,3], 4]), (10,))
        for xs in ([True], [None], [1.5], False, 0, '[]'):
            with self.assertRaisesRegex(DiagramError, 'flow arguments'):
                p.run([xs, 1])
        with self.assertRaisesRegex(DiagramError, 'empty list projection'):
            program(['[Int]'], [['list_Int_head', 0]], ['Int'], [1]).run([[]])
        with self.assertRaisesRegex(DiagramError, 'exhaustive'):
            compile_unit(prepare('fun (xs:[Int]) -> match xs with [x,..t] -> x end'))
        with self.assertRaisesRegex(DiagramError, 'exhaustive'):
            compile_unit(prepare('fun (xs:[Int]) -> match xs with [] -> 0 | [1,..t] -> 1 end'))
        with self.assertRaisesRegex(DiagramError, 'monomorphic scalar'):
            compile_unit(prepare('fun (xs:[Text]) -> xs'))

    def test_empty_list_is_distinct_from_unit(self):
        p = compile_unit(prepare('fun (xs:[Unit]) -> [(),..xs]'))
        self.assertEqual(p.run([[None, None]]), ([None, None, None],))
        with self.assertRaises(DiagramError):
            p.run([[[]]])

    def test_non_tail_recursion(self):
        p = compile_unit(prepare('let rec map xs = match xs with [] -> [] '
                                 '| [h,..t] -> [h+1,..map(t)] end in map'))
        self.assertEqual(p.run([list(range(2000))]), (list(range(1,2001)),))


@unittest.skipUnless(shutil.which(os.environ.get('CC','cc')), 'C compiler required')
class NativeLists(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.path = Path(folder.name) / 'program'

    def invoke(self, *args, cells=128, extra=None):
        env = {**os.environ, 'PYTHONHOME':'/no-python-runtime',
               'DIAGRAM_HEAP_CELLS':str(cells), 'DIAGRAM_HEAP_STATS':'1'}
        env.pop('DIAGRAM_FUEL',None)
        return subprocess.run([self.path, *args], env={**env, **(extra or {})},
                              capture_output=True, text=True, timeout=30)

    def check(self, source, cases, *, multiple=False, cells=128):
        unit = prepare(source)
        flow = Program.loads(compile_unit(unit).dumps())
        optimized = fold(flow)
        build_executable(optimized, self.path)
        for args in cases:
            with self.subTest(source=source,args=args):
                applied = with_arguments(unit,args)
                ref = encode(evaluate(applied))
                self.assertEqual(encode(evaluate(applied,engine='vm')),ref)
                if isinstance(ref, dict):
                    expected = [ref[key] for key in sorted(ref)]
                else:
                    expected = ref if multiple else [ref]
                self.assertEqual(list(flow.run(args)),expected)
                self.assertEqual(list(optimized.run(args)),expected)
                argv = [x if type(x) is str else json.dumps(x) for x in args]
                run = self.invoke(*argv,cells=cells)
                self.assertEqual(run.returncode,0,run.stderr)
                self.assertEqual(json.loads(run.stdout)['values'],expected)

    def test_generated_lists_order_and_sharing(self):
        rng = random.Random(5791)
        def values():
            return [rng.randint(-100,100) for _ in range(rng.randrange(15))]
        cases = [[values(),values()] for _ in range(32)]
        cases.extend([[[],[]], [[2],[2]], [[1],[1,0]], [[1,0],[1]]])
        self.check('fun (a:[Int]) (b:[Int]) -> (a==b,compare(a,b))', cases, multiple=True)
        self.check(SUM, [[values(),rng.randrange(20)] for _ in range(24)])
        self.check('fun (a:[Bool]) -> match a with [] -> [false] | [true,..t] -> t '
                   '| [false,..t] -> [true,..t] end', [[[]],[[True]],[[False,True]]])

    def test_nested_patterns_and_branch_joins(self):
        self.check('fun (xs:[Int]) -> match (xs,true) with '
                   '| ([1,2,..t],true) -> [8,..t] | ([x],_) -> [x,x] '
                   '| ([],_) -> [] | _ -> xs end',
                   [[[]],[[1]],[[1,2,3]],[[2,3,4]]])
        self.check('fun (xs:[Int]) -> let a=if xs==[] then [4] else xs in '
                   'let b=match a with [h,..t] -> t | [] -> [5] end in [9,..b]',
                   [[[]],[[7]],[[3,1,-9]]])

    def test_suspended_caller_shared_tails_and_dead_captures(self):
        # Exactly two input cells, two shared-tail prefixes, and two cells
        # for the current window. A stale root or missed alias breaks this.
        self.check(WINDOW, [[0,[7,8]], [19,[7,8]], [321,[]]], multiple=True, cells=6)
        run = self.invoke('1000000','[7,8]',cells=6)
        self.assertEqual(run.returncode,0,run.stderr)
        self.assertEqual(json.loads(run.stdout)['values'],[[11,7,8],[22,7,8],[1,2]])
        stats = re.search(r'allocations=(\d+) collections=(\d+) reclaimed=(\d+)',run.stderr)
        self.assertIsNotNone(stats)
        total, collections, reclaimed = map(int,stats.groups())
        self.assertEqual(total,2000003)
        self.assertGreater(collections,0)
        self.assertEqual(reclaimed,total-6)
        failure = self.invoke('10','[7,8]',cells=5)
        self.assertEqual(failure.returncode,3)
        self.assertFalse(failure.stdout)
        self.assertIn('list heap exhausted',failure.stderr)
        fuel = self.invoke('10','[]',extra={'DIAGRAM_FUEL':'1'})
        self.assertIn('fuel exhausted',fuel.stderr)

    def test_call_many_results_and_non_tail_frames(self):
        self.check('let pair (xs:[Int])=([1,..xs],[2,..xs]) in '
                   'fun (xs:[Int]) -> let (a,b)=pair(xs) in ([9,..a],b)',
                   [[[]],[[4,5]]],multiple=True,cells=5)
        self.check('let rec inc xs = match xs with [] -> [] '
                   '| [h,..t] -> [h+1,..inc(t)] end in inc',
                   [[[]],[list(range(50))]],cells=50)

    def test_cli_boundaries(self):
        self.check('fun (xs:[Word64]) -> (xs < [word64.max],xs)',
                   [[[]],[[0]],[[2**63]],[[2**64-1]]],multiple=True)
        for raw in ('[-1]', '[18446744073709551616]', '[1.0]', '[true]', '["1"]',
                    '[+1]', '[01]', '[1,]', '[1]x', '[', 'null', '1'):
            with self.subTest(raw=raw):
                run = self.invoke(raw)
                self.assertEqual(run.returncode,2)
                self.assertIn('invalid list argument',run.stderr)
        for limit in ('0','-1','1x','4194305',''):
            self.assertEqual(self.invoke('[]',cells=limit).returncode,2)
        self.check('fun (xs:[Int64]) -> xs',[[[-2**63,2**63-1]]])
        self.check('fun (xs:[Unit]) -> [(),..xs]',[[[]],[[None]]])
        self.assertEqual(self.invoke('[0]').returncode,2)

    def test_multiple_input_roots_and_raw_list_arguments(self):
        self.check('fun (a:[Int]) (b:[Int]) -> ([0,..a],[1,..b])',
                   [[[33],[44,55]]], multiple=True, cells=5)
        for bad in ('[-9223372036854775809]', '[9223372036854775808]', '[01]', '[1,]'):
            self.assertEqual(self.invoke('[]',bad).returncode,2)
        self.assertIn('heap exhausted',self.invoke('[1,2]','[3,4]',cells=3).stderr)
        self.assertEqual(self.invoke('[ -7, 2 ]','[ ]').returncode,0)

    def test_empty_projection_and_overflow_fail_without_results(self):
        build_executable(program(['[Int]'],[['list_Int_tail',0]],['[Int]'],[1]),self.path)
        run = self.invoke('[]')
        self.assertEqual(run.returncode,3)
        self.assertIn('empty list projection',run.stderr)
        self.assertFalse(run.stdout)
        build_executable(compile_unit(prepare(SUM)),self.path)
        self.assertIn('integer overflow',self.invoke('[9223372036854775807,1]','0').stderr)

    def test_mixed_text_and_list_roots(self):
        self.check('fun (xs:[Int]) label -> (upper(label),[length(label),..xs])',
                   [[[1,2], 'Straße'], [[], 'λ🙂']], multiple=True, cells=3)
        self.check('let rec roll n (xs:[Int]) s = if n == 0 then (xs,s) '
                   'else roll(n-1,[n],s ++ "a") in fun n -> roll(n,[],"")',
                   [[0],[20],[200]],multiple=True,cells=1)
