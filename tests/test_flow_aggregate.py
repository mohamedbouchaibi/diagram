"""Native flow erasure of immediately destructured pair and record values."""
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from core import DiagramError
from flow_functional import compile_unit
from flow_native import build_executable
from functional import encode
from modules import evaluate, prepare, with_arguments


class AggregateFlow(unittest.TestCase):
    def compare(self, source, samples):
        unit = prepare(source)
        flow = compile_unit(unit)
        for arguments in samples:
            applied = with_arguments(unit, list(arguments))
            expected = encode(evaluate(applied))
            self.assertEqual(encode(evaluate(applied, engine='vm')), expected)
            self.assertEqual(flow.run(list(arguments)), (expected,))
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'aggregate')
                for arguments in samples:
                    expected = flow.run(list(arguments))[0]
                    native_args = [str(arg).lower() if isinstance(arg, bool) else str(arg)
                                   for arg in arguments]
                    result = subprocess.run([binary, *native_args],
                                            capture_output=True, text=True, check=True)
                    self.assertEqual(json.loads(result.stdout)['values'], [expected])
        return flow

    def compare_returns(self, source, samples):
        unit = prepare(source)
        flow = compile_unit(unit)
        for arguments, source_value, ports in samples:
            applied = with_arguments(unit, list(arguments))
            self.assertEqual(encode(evaluate(applied)), source_value)
            self.assertEqual(encode(evaluate(applied, engine='vm')), source_value)
            self.assertEqual(flow.run(list(arguments)), ports)
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'aggregate-return')
                for arguments, _, ports in samples:
                    native_args = [str(arg).lower() if isinstance(arg, bool) else str(arg)
                                   for arg in arguments]
                    result = subprocess.run([binary, *native_args], capture_output=True,
                                            text=True, check=True)
                    self.assertEqual(json.loads(result.stdout)['values'], list(ports))
        return flow

    def compare_inputs(self, source, samples):
        unit = prepare(source)
        flow = compile_unit(unit)
        for source_args, input_ports, source_value, output_ports in samples:
            applied = with_arguments(unit, list(source_args))
            for engine in ('interpreter', 'vm'):
                self.assertEqual(encode(evaluate(applied, engine=engine)), source_value)
            self.assertEqual(flow.run(list(input_ports)), output_ports)
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'aggregate-input')
                for _, input_ports, _, output_ports in samples:
                    args = [str(arg).lower() if isinstance(arg, bool) else str(arg)
                            for arg in input_ports]
                    result = subprocess.run([binary, *args], capture_output=True,
                                            text=True, check=True)
                    self.assertEqual(json.loads(result.stdout)['values'], list(output_ports))
        return flow

    def test_pair_record_nested_open_and_shadowed_bindings(self):
        samples = [(3, 4), (-7, 2), (0, 0)]
        for source in (
            'fun x y -> let (a,b) = (x+1,y+2) in a*b',
            'fun x y -> let {left=a,right=b} = {left=x+1,right=y+2} in a*b',
            'fun x y -> let (a,{right=b,..}) = '
            '(x+1,{right=y+2,other=x-y}) in a*b',
            'fun x y -> let x = x+1 in '
            'let {x, y, ..} = {x=x+2,y=y+3,ignored=0} in x+y',
            'fun x y -> let x = x+1 in '
            'let z = let (x,y) = (x+2,y+3) in x+y in x+z',
        ):
            with self.subTest(source=source):
                self.compare(source, samples)

    def test_branching_field_and_tail_recursion(self):
        self.compare('fun n -> let (x,y) = '
                     '(if n < 0 then -n else n,n+1) in x+y',
                     [(-4,), (0,), (7,)])
        source = ('let rec sum n acc = if n <= 0 then acc else '
                  'let (next,total) = (n-1,acc+n) in sum(next,total) in sum')
        flow = self.compare(source, [(n, 3) for n in (0, 1, 8, 100)])
        self.assertEqual(flow.run([5000, 0]), (12502500,))
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'tail')
                result = subprocess.run([binary, '5000', '0'], capture_output=True,
                                        text=True, check=True)
                self.assertEqual(json.loads(result.stdout)['values'], [12502500])

    def test_text_fields_use_value_register_path(self):
        self.compare('fun s -> let {left,right} = '
                     '{left=upper(s),right=s} in left ++ right',
                     [('hello',), ('',), ('abc',)])

    def test_ignored_field_is_still_evaluated(self):
        source = 'fun n -> let {x,..} = {x=1,ignored=1/n} in x'
        unit = prepare(source)
        flow = compile_unit(unit)
        with self.assertRaisesRegex(DiagramError, 'division by zero'):
            evaluate(with_arguments(unit, [0]))
        with self.assertRaisesRegex(DiagramError, 'division by zero'):
            flow.run([0])
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'ignored')
                result = subprocess.run([binary, '0'], capture_output=True, text=True)
                self.assertEqual(result.returncode, 3)
                self.assertIn('division by zero', result.stderr)

    def test_local_aggregate_alias_and_projection(self):
        source = 'fun n -> let pair = (n,n+1) in let (a,b) = pair in a+b'
        self.compare(source, [(0,), (4,), (-7,)])
        self.compare('fun n -> let r={x=n+1,y=n+2} in '
                     'if n<0 then r.x else r.y', [(-4,), (0,), (7,)])
        self.compare('fun n -> let p=(n,n+1) in fst(p)+snd(p)',
                     [(0,), (4,), (-7,)])

    def test_nested_aliases_and_top_level_capture(self):
        self.compare('fun n -> let (p,z)=((n,n+1),n+2) in '
                     'fst(p)+snd(p)+z', [(0,), (4,), (-7,)])
        self.compare('fun n -> let p=(n,n+1) in let q=(p,n+2) in '
                     'fst(fst(q))+snd(fst(q))+snd(q)', [(0,), (4,), (-7,)])
        self.compare('fun n -> let r={inner={x=n+1,y=n+2},z=n+3} in '
                     'let {x,y}=r.inner in x+y+r.z', [(0,), (4,), (-7,)])
        self.compare('let {x,y}={x=4,y=5} in fun n -> n+x+y',
                     [(0,), (3,), (-7,)])
        self.compare('let pair=(4,5) in fun n -> '
                     'let (x,y)=pair in n+x+y', [(0,), (3,), (-7,)])

    def test_aggregate_across_nontail_match_and_shadow(self):
        self.compare('fun n -> let r={a=n+5,b=if n<0 then -n else n} '
                     'in r.a+r.b', [(0,), (4,), (-7,)])
        self.compare('fun n -> let p=(n,n+1) in '
                     'let z=match n with 0 -> fst(p) | _ -> snd(p) end in '
                     'fst(p)+z', [(0,), (4,), (-7,)])
        self.compare('fun n -> let p=(n,n+1) in '
                     'let z=let p=(n+2,n+3) in fst(p) in fst(p)+z',
                     [(0,), (4,), (-7,)])

    def test_whole_aggregate_if_joins_and_field_order(self):
        self.compare('fun n -> let p=if n<0 then (n+1,n+2) '
                     'else (n+3,n+4) in fst(p)+snd(p)',
                     [(-4,), (0,), (7,)])
        source = ('fun n -> let r=if n<0 then {x=n+1,y=n+2} '
                  'else {y=n+4,x=n+3} in r.x+r.y')
        self.compare(source, [(-4,), (0,), (7,)])
        self.compare('fun n -> let {x,y}=if n<0 then {x=n+1,y=n+2} '
                     'else {y=n+4,x=n+3} in x+y',
                     [(-4,), (0,), (7,)])
        self.compare('fun n -> let p=if n<0 then '
                     'let (a,b)=(n+1,n+2) in (a,b) else (n+3,n+4) '
                     'in fst(p)+snd(p)', [(-4,), (0,), (7,)])
        self.compare('fun n -> let r=if n<0 then '
                     '{p=(n,n+1),tag="left"} else '
                     '{tag="right",p=(n+2,n+3)} in '
                     'fst(r.p)+length(r.tag)', [(-4,), (0,), (7,)])

    def test_mixed_fields_and_only_selected_branch_runs(self):
        self.compare('fun s -> let pair=if eq_text(s,"") then ("empty",0) '
                     'else (upper(s),length(s)) in fst(pair) ++ to_text(snd(pair))',
                     [('',), ('abc',), ('Dia',)])
        source = 'fun n -> let p=if n<0 then (1,2) else (1/0,3) in fst(p)'
        unit = prepare(source)
        flow = compile_unit(unit)
        self.assertEqual(encode(evaluate(with_arguments(unit, [-1]))), 1)
        self.assertEqual(flow.run([-1]), (1,))
        for engine in ('interpreter', 'vm'):
            with self.assertRaisesRegex(DiagramError, 'division by zero'):
                evaluate(with_arguments(unit, [1]), engine=engine)
        with self.assertRaisesRegex(DiagramError, 'division by zero'):
            flow.run([1])
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'branch')
                ok = subprocess.run([binary, '-1'], capture_output=True, text=True,
                                    check=True)
                self.assertEqual(json.loads(ok.stdout)['values'], [1])
                failure = subprocess.run([binary, '1'], capture_output=True, text=True)
                self.assertEqual(failure.returncode, 3)
                self.assertIn('division by zero', failure.stderr)

    def test_whole_aggregate_match_joins(self):
        self.compare('fun n -> let p=match n with 0 -> (n+1,n+2) '
                     '| _ -> (n+3,n+4) end in fst(p)+snd(p)',
                     [(0,), (4,), (-3,)])
        self.compare('fun b -> let p=match b with true -> (1,2) '
                     '| false -> (3,4) end in fst(p)+snd(p)',
                     [(True,), (False,)])
        self.compare('fun n -> let r=match n with 0 -> {x=n+1,y=n+2} '
                     '| _ -> {y=n+4,x=n+3} end in r.x+r.y',
                     [(0,), (4,), (-3,)])

    def test_aggregate_match_nested_text_and_shadowing(self):
        self.compare('fun s -> let r=match s with "go" -> '
                     '{x=1,y="yes"} | _ -> {y="no",x=2} end in '
                     'r.y ++ to_text(r.x)', [('go',), ('hey',), ('',)])
        self.compare('fun n -> let r=match n with 0 -> '
                     '{p=(n,n+1),tag="yes"} | _ -> '
                     '{tag="no",p=(n+2,n+3)} end in '
                     'fst(r.p)+length(r.tag)', [(0,), (4,), (-3,)])
        self.compare('fun n -> let p=(n,n+1) in let q=match n with '
                     '0 -> p | p -> (p,p+1) end in '
                     'fst(q)+snd(q)+fst(p)', [(0,), (4,), (-3,)])

    def test_aggregate_match_only_selected_arm_runs(self):
        source = ('fun n -> let p=match n with 0 -> (1,2) '
                  '| _ -> (1/0,3) end in fst(p)')
        unit = prepare(source)
        flow = compile_unit(unit)
        for engine in ('interpreter', 'vm'):
            self.assertEqual(encode(evaluate(with_arguments(unit, [0]), engine=engine)), 1)
            with self.assertRaisesRegex(DiagramError, 'division by zero'):
                evaluate(with_arguments(unit, [1]), engine=engine)
        self.assertEqual(flow.run([0]), (1,))
        with self.assertRaisesRegex(DiagramError, 'division by zero'):
            flow.run([1])
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'match')
                ok = subprocess.run([binary, '0'], capture_output=True, text=True, check=True)
                self.assertEqual(json.loads(ok.stdout)['values'], [1])
                failure = subprocess.run([binary, '1'], capture_output=True, text=True)
                self.assertEqual(failure.returncode, 3)
                self.assertIn('division by zero', failure.stderr)

    def test_exported_pair_and_record_results_are_scalar_ports(self):
        flow = self.compare_returns('fun n -> (n+1,n+2)', [
            ((-3,), [-2, -1], (-2, -1)),
            ((3,), [4, 5], (4, 5)),
        ])
        self.assertEqual(flow.results, ('Int', 'Int'))
        self.compare_returns('fun n -> {right=n+2,left=n+1}', [
            ((-3,), {'right': -1, 'left': -2}, (-2, -1)),
            ((3,), {'right': 5, 'left': 4}, (4, 5)),
        ])
        self.compare_returns('fun n -> ("a\\u0000b",n+0)', [
            ((0,), ['a\0b', 0], ('a\0b', 0)),
        ])
        self.compare_returns('let make n = (n,n+1) in make', [
            ((-3,), [-3, -2], (-3, -2)),
            ((3,), [3, 4], (3, 4)),
        ])
        self.compare_returns('let base={x=4,y="tag"} in '
                             'fun n -> {y=base.y,x=n+base.x}', [
            ((-3,), {'y': 'tag', 'x': 1}, (1, 'tag')),
            ((3,), {'y': 'tag', 'x': 7}, (7, 'tag')),
        ])

    def test_nested_aggregate_results_across_if_and_match(self):
        self.compare_returns('fun n -> if n<0 then '
                             '{pair=(n,n+1),tag="neg"} else '
                             '{tag="pos",pair=(n+2,n+3)}', [
            ((-3,), {'pair': [-3, -2], 'tag': 'neg'}, (-3, -2, 'neg')),
            ((3,), {'tag': 'pos', 'pair': [5, 6]}, (5, 6, 'pos')),
        ])
        self.compare_returns('fun n -> match n with '
                             '0 -> {right=n+2,left=n+1} '
                             '| _ -> {left=n+3,right=n+4} end', [
            ((0,), {'right': 2, 'left': 1}, (1, 2)),
            ((3,), {'left': 6, 'right': 7}, (6, 7)),
        ])

    def test_tail_recursive_aggregate_return(self):
        source = ('let rec loop n = if n<=0 then (n,"done") '
                  'else loop(n-1) in loop')
        flow = self.compare_returns(source, [
            ((0,), [0, 'done'], (0, 'done')),
            ((50,), [0, 'done'], (0, 'done')),
        ])
        self.assertEqual(flow.run([5000]), (0, 'done'))
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'tail-aggregate')
                result = subprocess.run([binary, '5000'], capture_output=True,
                                        text=True, check=True)
                self.assertEqual(json.loads(result.stdout)['values'], [0, 'done'])

    def test_aggregate_return_runs_only_selected_arm(self):
        source = 'fun n -> if n<0 then (1,2) else (1/0,3)'
        unit = prepare(source)
        flow = compile_unit(unit)
        for engine in ('interpreter', 'vm'):
            self.assertEqual(encode(evaluate(with_arguments(unit, [-1]), engine=engine)),
                             [1, 2])
            with self.assertRaisesRegex(DiagramError, 'division by zero'):
                evaluate(with_arguments(unit, [1]), engine=engine)
        self.assertEqual(flow.run([-1]), (1, 2))
        with self.assertRaisesRegex(DiagramError, 'division by zero'):
            flow.run([1])
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'chosen')
                ok = subprocess.run([binary, '-1'], capture_output=True,
                                    text=True, check=True)
                self.assertEqual(json.loads(ok.stdout)['values'], [1, 2])
                failure = subprocess.run([binary, '1'], capture_output=True, text=True)
                self.assertEqual(failure.returncode, 3)
                self.assertIn('division by zero', failure.stderr)

    def test_pair_and_record_input_ports(self):
        flow = self.compare_inputs('fun p -> fst(p)+snd(p)', [
            (([3, 4],), (3, 4), 7, (7,)),
            (([-8, 2],), (-8, 2), -6, (-6,)),
        ])
        self.assertEqual(flow.params, ('Int', 'Int'))
        source = ('fun (r: {tag: Text, pair: {right: Int, left: Int}}) -> '
                  '(r.pair.left+r.pair.right,upper(r.tag))')
        flow = self.compare_inputs(source, [
            (({'tag': 'go', 'pair': {'right': 5, 'left': 3}},),
             (3, 5, 'go'), [8, 'GO'], (8, 'GO')),
            (({'pair': {'left': -2, 'right': 7}, 'tag': 'aé'},),
             (-2, 7, 'aé'), [5, 'AÉ'], (5, 'AÉ')),
        ])
        self.assertEqual(flow.params, ('Int', 'Int', 'Text'))
        self.assertEqual(flow.results, ('Int', 'Text'))

    def test_internal_aggregate_arguments_preserve_order(self):
        self.compare_inputs('let combine p = fst(p)+snd(p) in '
                            'fun n -> combine((n+1,n+2))*2', [
            ((4,), (4,), 22, (22,)),
            ((-4,), (-4,), -10, (-10,)),
        ])
        self.compare_inputs('let f p q = fst(p)+snd(p)+q in '
                            'fun n -> f((n+1,n+2),if n<0 then 3 else 4)', [
            ((-4,), (-4,), -2, (-2,)),
            ((4,), (4,), 15, (15,)),
        ])
        self.compare_inputs('let f x p = x+fst(p)+snd(p) in '
                            'fun n -> f(n+1,if n<0 then (n,1) else (n,2))', [
            ((-4,), (-4,), -6, (-6,)),
            ((4,), (4,), 11, (11,)),
        ])

    def test_tail_recursive_pair_parameter_and_return(self):
        source = ('let rec step n p = if n<=0 then p else '
                  'step(n-1,(fst(p)+1,snd(p)+2)) in fun n -> step(n,(0,0))')
        flow = self.compare_inputs(source, [
            ((0,), (0,), [0, 0], (0, 0)),
            ((50,), (50,), [50, 100], (50, 100)),
        ])
        self.assertEqual(flow.run([5000]), (5000, 10000))
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'pair-tail')
                result = subprocess.run([binary, '5000'], capture_output=True,
                                        text=True, check=True)
                self.assertEqual(json.loads(result.stdout)['values'], [5000, 10000])

    def test_non_tail_aggregate_helpers(self):
        self.compare_inputs('let make n=(n+1,n+2) in '
                            'fun n -> let p=make(n) in fst(p)+snd(p)', [
            ((3,), (3,), 9, (9,)),
            ((-4,), (-4,), -5, (-5,)),
        ])
        self.compare_inputs('let make n={right=n+2,left=n+1} in '
                            'let sum (r:{left:Int,right:Int})=r.left+r.right in '
                            'fun n -> sum(make(n))', [
            ((3,), (3,), 9, (9,)),
            ((-4,), (-4,), -5, (-5,)),
        ])
        self.compare_inputs('let make n=(n+0,"tag") in '
                            'fun n -> let p=make(n) in to_text(fst(p))++snd(p)', [
            ((3,), (3,), '3tag', ('3tag',)),
            ((-4,), (-4,), '-4tag', ('-4tag',)),
        ])
        self.compare_inputs('let make n={x=n+1} in '
                            'fun n -> let r=make(n) in r.x+1', [
            ((3,), (3,), 5, (5,)),
        ])
        self.compare_inputs('let delta=3 in let make n=(n+delta,n+1) in '
                            'fun n -> let p=make(n) in fst(p)+snd(p)', [
            ((4,), (4,), 12, (12,)),
        ])

    def test_non_tail_aggregate_call_failure_propagates(self):
        source = 'let make n=(1/n,n+1) in fun n -> let p=make(n) in fst(p)'
        unit = prepare(source)
        flow = compile_unit(unit)
        for engine in ('interpreter', 'vm'):
            with self.assertRaisesRegex(DiagramError, 'division by zero'):
                evaluate(with_arguments(unit, [0]), engine=engine)
        with self.assertRaisesRegex(DiagramError, 'division by zero'):
            flow.run([0])
        if shutil.which('cc'):
            with tempfile.TemporaryDirectory() as directory:
                binary = build_executable(flow, Path(directory) / 'bad-call')
                failure = subprocess.run([binary, '0'], capture_output=True, text=True)
                self.assertEqual(failure.returncode, 3)
                self.assertIn('division by zero', failure.stderr)

    def test_unsupported_dynamic_aggregate_boundaries_remain_explicit(self):
        self.assertEqual(compile_unit(prepare('fun n -> [n,n+1]')).run([3]), ([3, 4],))
        with self.assertRaisesRegex(DiagramError, 'monomorphic scalar'):
            compile_unit(prepare('fun n -> [[n,n+1]]'))
        with self.assertRaisesRegex(DiagramError, 'monomorphic scalar'):
            compile_unit(prepare('fun pair -> fst(pair)'))
        with self.assertRaisesRegex(DiagramError, 'closed record'):
            compile_unit(prepare('fun r -> r.x'))
        with self.assertRaisesRegex(DiagramError, 'closed record'):
            compile_unit(prepare('let get r=r.x in fun n -> get({x=n})'))


if __name__ == '__main__':
    unittest.main()
