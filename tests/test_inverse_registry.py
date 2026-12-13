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
