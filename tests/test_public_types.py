from pathlib import Path
import tempfile
import unittest

from core import DiagramError
from functional import encode, Plan
from modules import ModuleLoader, prepare, evaluate, with_arguments
from repl import Session

ROOT = Path(__file__).resolve().parents[1]


class PublicTypes(unittest.TestCase):
    def test_ledger_inputs_and_errors(self):
        path = ROOT / 'examples/ledger/main.df'
        unit = ModuleLoader.for_file(path).functional(path)
        for engine in ('vm','interpreter'):
            for n, tag in ((2,'Ok'),(7,'Err')):
                events = [{'constructor':'Receive','fields':[5]}, {'constructor':'Ship','fields':[n]}]
                value = encode(evaluate(with_arguments(unit,[events]),engine=engine))
                self.assertEqual(value['constructor'],'@std/result.df::'+tag)
            with self.assertRaises(DiagramError):
                with_arguments(unit, [[{'constructor':'Receive','fields':[True]}]])

    def test_nominal_identity_and_visibility(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name in ['a','b']:
                (root/(name+'.df')).write_text('pub type Item = Item(Int);')
            main = root/'main.df'
            main.write_text('import "a.df" as a; import "b.df" as b; (a::Item(1) : b::Item)')
            with self.assertRaisesRegex(DiagramError,'type mismatch'):
                ModuleLoader.for_file(main).functional(main)
            main.write_text(main.read_text().replace('"b.df"','"a.df"'))
            self.assertEqual(encode(evaluate(ModuleLoader.for_file(main).functional(main)))['fields'], [1])
            session = Session()
            session.load(root/'a.df','a')
            self.assertIn('= 5',session.command('match a::Item(5) with a::Item(x) -> x end'))
        with self.assertRaisesRegex(DiagramError,'private'):
            prepare('type Hidden=H; pub type Outer=W(Hidden);')

    def test_match_witness_and_redundancy(self):
        u=prepare('pub type T = A(Bool) | B; fun t -> match t with A(true) -> 1 | B -> 2 | B -> 3 end',check_patterns=True)
        self.assertEqual([i['kind'] for i in u.pattern_issues],['missing-case','unreachable-case'])
        self.assertIn('A(false)',u.pattern_issues[0]['message'])
        self.assertTrue(prepare('match [] with [x] -> x end',check_patterns=True).pattern_issues)

    def test_operators_and_static_tensor(self):
        path=ROOT/'examples/permissions.cat'
        ds=ModuleLoader.for_file(path).cat(path)
        plans={n:Plan.import_diagram(ds['write_'+n]) for n in ('left','right')}
        with self.assertRaisesRegex(DiagramError,'static tensor interference'):
            prepare('let p=left in tensor_plan(p,left)',plans)
        with self.assertRaisesRegex(DiagramError,'static tensor interference'):
            prepare('let both f g=tensor_plan(f,g) in both(left,left)',plans)
        prepare('tensor_plan(left,right)',plans)
        branch = prepare('let choose b = if b then left else right in choose(true)',
                         plans)
        self.assertIsNotNone(branch.plan_info)
        self.assertEqual(branch.plan_info.writes,
                         plans['left'].footprint().writes | plans['right'].footprint().writes)
        with self.assertRaisesRegex(DiagramError, 'static tensor interference'):
            prepare('let choose b = if b then left else right in tensor_plan(choose(true),left)',
                    plans)
        with self.assertRaisesRegex(DiagramError, 'static tensor interference'):
            prepare('let {left=a,..}={left=left,right=right} in tensor_plan(a,left)',plans)
        with self.assertRaisesRegex(DiagramError, 'static tensor interference'):
            prepare('let pair=(left,right) in let (a,b)=pair in tensor_plan(a,left)',plans)
        prepare('let {left=a,..}={left=left,right=right} in tensor_plan(a,right)',plans)
        prepare('let bundle={plan=left} in let changed={bundle with plan=right} in tensor_plan(changed.plan,left)',plans)
        with self.assertRaisesRegex(DiagramError, 'static tensor interference'):
            prepare('let bundle={plan=left} in let changed={bundle with plan=right} in tensor_plan(changed.plan,right)',plans)
        for engine in ('vm','interpreter'):
            self.assertEqual(evaluate(prepare('let add x y=true in (add(1,2),1+2)'),engine=engine),(True,3))

    def test_imported_record_preserves_plan_function_summaries(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            permissions = root/'permissions.cat'
            permissions.write_text((ROOT/'examples/permissions.cat').read_text())
            # Exercise summaries through two .df module boundaries and record projection.
            (root/'plans.df').write_text(
                'import "permissions.cat" as vault; '
                'let both a b = tensor_plan(a,b) in '
                '{combine=both, left=vault.write_left, right=vault.write_right}')
            (root/'api.df').write_text(
                'import "plans.df" as p; '
                'let select b = if b then p.left else p.right in '
                '{combine=p.combine, select}')
            main = root/'main.df'
            main.write_text(
                'import "api.df" as api; '
                'api.select(true)')
            loader = ModuleLoader.for_file(main)
            u = loader.functional(main)
            self.assertIsNotNone(u.plan_info)
            self.assertEqual(u.plan_info.writes,
                             Plan.import_diagram(
                                 ModuleLoader.for_file(permissions).cat(permissions)['write_left']
                             ).footprint().writes |
                             Plan.import_diagram(
                                 ModuleLoader.for_file(permissions).cat(permissions)['write_right']
                             ).footprint().writes)
            # The branch choices share the same two possible write locations,
            # so their parallel composition must be rejected.
            (root/'main.df').write_text(
                'import "api.df" as api; '
                'api.combine(api.select(true),api.select(false))')
            with self.assertRaisesRegex(DiagramError, 'static tensor interference'):
                ModuleLoader.for_file(root/'main.df').functional(root/'main.df')

    def test_function_result_substitutes_plan_footprints_inside_aggregates(self):
        path = ROOT / 'examples/permissions.cat'
        ds = ModuleLoader.for_file(path).cat(path)
        plans = {name: Plan.import_diagram(ds['write_' + name]) for name in ('left', 'right')}
        for wrapper in (
            'let wrap p={item=p} in let r=wrap(left) in let a=r.item in ',
            'let wrap p=(p,p) in let (a,b)=wrap(left) in ',
            'let wrap p={items=(p,p)} in let r=wrap(left) in let (a,b)=r.items in ',
        ):
            with self.subTest(wrapper=wrapper):
                with self.assertRaisesRegex(DiagramError, 'static tensor interference'):
                    prepare(wrapper + 'tensor_plan(a,left)', plans)
                unit = prepare(wrapper + 'tensor_plan(a,right)', plans)
                self.assertEqual(unit.plan_info, evaluate(unit).footprint())
