import random
import unittest

from core import INVERSES, Node, PRIMITIVES, eval_node


class RegisteredInverses(unittest.TestCase):
    def test_reference_roundtrips(self):
        rng = random.Random(419)
        samples = {
            'Int': [0, -1, 1] + [rng.randrange(-(1 << 256), 1 << 256) for _ in range(32)],
            'Text': ['', 'A\0B', 'e\u0301🙂', 'a' * 1000],
            'Bool': [False, True],
        }
        for forward, backward in INVERSES:
            with self.subTest(forward=forward, backward=backward):
                self.assertIn((backward, forward), INVERSES)
                op, inverse = PRIMITIVES[forward], PRIMITIVES[backward]
                self.assertEqual((op.inputs, op.outputs), (inverse.outputs, inverse.inputs))
                domain, = op.inputs
                for value in samples[domain]:
                    result = eval_node(Node(0, forward, (), ()), (value,))
                    restored, = eval_node(Node(1, backward, (), ()), result)
                    self.assertIs(type(restored), type(value))
                    self.assertEqual(restored, value)

    def test_partial_inverse_images(self):
        from core import DiagramError, Port, recover_inputs, value_type
        for op, inputs, literal, outside in [
            ('copy', ('x',), None, [('x', 'y')]),
            ('const', (), 3, [(4,), (True,)]),
            ('double', (-(1 << 256),), None, [(-1,), (3,)]),
            ('to_text', (-(10 ** 5000),), None,
             [(x,) for x in ('+1', '00', '-0', ' 1', '١', '1\n', '')]),
        ]:
            with self.subTest(op=op):
                node = Node(0, op, (), (), literal)
                result = eval_node(node, inputs)
                ports = tuple(Port(i, value_type(v)) for i, v in enumerate(result))
                node = Node(0, op, (), ports, literal)
                self.assertEqual(recover_inputs(node, result), inputs)
                for invalid in outside:
                    with self.assertRaises(DiagramError):
                        recover_inputs(node, invalid)

    def test_concrete_graph_grades(self):
        from core import Builder, reversibility_grade
        for ops, expected in [((), 'invertible'), (('inc', 'dec'), 'invertible'),
                              (('inc', 'double'), 'partial_inverse'),
                              (('double', 'to_text', 'upper'), 'logged')]:
            b = Builder([('x', 'Int')])
            value, = b.inputs
            for op in ops:
                value, = b.emit(op, (value,))
            self.assertEqual(reversibility_grade(b.finish('chain', (value,))), expected)

    def test_generated_composition_and_tensor_grades(self):
        from core import Builder, Machine, recover_inputs, reversibility_grade
        rng = random.Random(6141)
        grades = ('invertible', 'partial_inverse', 'logged')

        def chain():
            ops = rng.choices(('inc', 'dec', 'double', 'id'), k=rng.randrange(12))
            if rng.randrange(3) == 0:
                ops += ['to_text'] + rng.choices(('reverse', 'upper'), k=rng.randrange(4))
            builder = Builder([('x', 'Int')])
            port, = builder.inputs
            for op in ops:
                port, = builder.emit(op, (port,))
            grade = 2 if 'upper' in ops else int('double' in ops or 'to_text' in ops)
            return builder.finish('chain', (port,)), grade

        for _ in range(500):
            first, g = chain()
            second, h = chain()
            expected = grades[max(g, h)]
            self.assertEqual(reversibility_grade(first.tensor(second)), expected)
            if first.codomain == second.domain:
                self.assertEqual(reversibility_grade(first.then(second)), expected)
            if g < 2:
                x = rng.randrange(-10**50, 10**50)
                result = tuple(Machine(first, (x,)).run())
                for node in reversed(first.nodes):
                    result = recover_inputs(node, result)
                self.assertEqual(result, (x,))
