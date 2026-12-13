"""Typed immutable diagrams with resource-local effects and a partial tensor.

Pure diagrams admit ordinary independent composition. Shared effects require a
noninterference certificate. Every wire is consumed exactly once. This runtime
is a state-transition simulator, not an OS or an I/O sandbox.
"""
from __future__ import annotations
from dataclasses import dataclass
from concurrent.futures import ThreadPoolExecutor
from collections import defaultdict
import random
import re
from typing import Callable
from effects import (Cell, Outcome, Fragment, Footprint, EMPTY, EFFECT_OPS,
                     footprint, execute as execute_effect)


import permissions as caps
from scalar import decimal_text, decimal_int

LANGUAGE_VERSION = '3.10.0-alpha43'


class DiagramError(ValueError):
    pass


TYPES = frozenset({'Int', 'Text', 'Bool', 'Path', 'Permit', 'File', 'Cell', 'Outcome', 'Rights', 'Authority'})
UNRESTRICTED = frozenset({'Int', 'Text', 'Bool', 'Path', 'Cell', 'Outcome'})


@dataclass(frozen=True)
class Permit:
    token: str


@dataclass(frozen=True)
class Path:
    name: str
    content: str  # Immutable virtual filesystem snapshot.


@dataclass(frozen=True)
class File:
    permit: Permit
    path: Path
    offset: int = 0


@dataclass(frozen=True)
class Port:
    wire: int
    type: str
    name: str = ''


@dataclass(frozen=True)
class Node:
    id: int
    op: str
    inputs: tuple[int, ...]
    outputs: tuple[Port, ...]
    literal: object = None


@dataclass(frozen=True)
class Primitive:
    inputs: tuple[str, ...]
    outputs: tuple[str, ...]
    evaluate: Callable | None
    cost: int = 1


def _read(f: File):
    return File(f.permit, f.path, len(f.path.content)), f.path.content[f.offset:]


PRIMITIVES = {
    'inc': Primitive(('Int',), ('Int',), lambda x: (x + 1,)),
    'dec': Primitive(('Int',), ('Int',), lambda x: (x - 1,)),
    'double': Primitive(('Int',), ('Int',), lambda x: (2 * x,)),
    'add': Primitive(('Int', 'Int'), ('Int',), lambda x, y: (x + y,)),
    'mul': Primitive(('Int', 'Int'), ('Int',), lambda x, y: (x * y,)),
    'eq': Primitive(('Int', 'Int'), ('Bool',), lambda x, y: (x == y,)),
    'not': Primitive(('Bool',), ('Bool',), lambda x: (not x,)),
    'upper': Primitive(('Text',), ('Text',), lambda x: (x.upper(),)),
    'reverse': Primitive(('Text',), ('Text',), lambda x: (x[::-1],)),
    'concat': Primitive(('Text', 'Text'), ('Text',), lambda x, y: (x + y,), 2),
    'length': Primitive(('Text',), ('Int',), lambda x: (len(x),)),
    'to_text': Primitive(('Int',), ('Text',), lambda x: (decimal_text(x),)),
    'open': Primitive(('Permit', 'Path'), ('File',), lambda p, path: (File(p, path),), 3),
    'read': Primitive(('File',), ('File', 'Text'), _read, 4),
    'close': Primitive(('File',), ('Permit',), lambda f: (f.permit,), 2),
    'cell': Primitive(('Text',), ('Cell',), lambda x: (Cell(x),)),
    'is_ok': Primitive(('Outcome',), ('Bool',), lambda x: (x.ok,)),
    'value_or': Primitive(('Outcome', 'Int'), ('Int',), lambda x, default: (x.value if x.ok else default,)),
    'get_cell': Primitive(('Cell',), ('Outcome',), None),
    'put_cell': Primitive(('Cell', 'Int'), ('Outcome',), None),
    'add_cell': Primitive(('Cell', 'Int'), ('Outcome',), None),
    'alloc_cell': Primitive(('Cell', 'Int'), ('Outcome',), None),
    'free_cell': Primitive(('Cell',), ('Outcome',), None),
}
PRIMITIVES.update({op: Primitive(ins, outs, None) for op, (ins, outs) in caps.SIGNATURES.items()})
WORLD_OPS = EFFECT_OPS | caps.STATEFUL
GENERIC = frozenset({'id', 'copy', 'drop', 'const'})


def value_type(x):
    if type(x) is bool: return 'Bool'
    if type(x) is int: return 'Int'
    if type(x) is str: return 'Text'
    if isinstance(x, Cell) and type(x.name) is str: return 'Cell'
    if isinstance(x, Outcome) and type(x.ok) is bool and ((x.ok and type(x.value) is int and x.error is None) or (not x.ok and x.value is None and x.error in ('missing', 'exists', 'exhausted', 'denied', 'stale', 'invalid_name', 'invalid_ratio'))): return 'Outcome'
    if type(x) is caps.Rights: return 'Rights'
    if type(x) is caps.Authority: return 'Authority'
    if isinstance(x, Permit) and type(x.token) is str and x.token: return 'Permit'
    if isinstance(x, Path) and type(x.name) is str and type(x.content) is str: return 'Path'
    if isinstance(x, File) and value_type(x.permit) == 'Permit' and value_type(x.path) == 'Path' and type(x.offset) is int and 0 <= x.offset <= len(x.path.content): return 'File'
    raise DiagramError(f'not a well-formed runtime value: {x!r}')


def signature(op, ins, literal=None):
    ins = tuple(ins)
    if op == 'const':
        if ins or type(literal) not in (bool, int, str):
            raise DiagramError('const needs one Int, Text or Bool literal and no wires')
        return (value_type(literal),)
    if op in ('id', 'copy', 'drop'):
        if len(ins) != 1:
            raise DiagramError(f'{op} expects exactly one input')
        if op != 'id' and ins[0] not in UNRESTRICTED:
            raise DiagramError(f'cannot {op} linear resource {ins[0]}')
        return ins if op == 'id' else ins * 2 if op == 'copy' else ()
    if op not in PRIMITIVES:
        raise DiagramError(f'unknown primitive {op}')
    p = PRIMITIVES[op]
    if ins != p.inputs:
        raise DiagramError(f'{op} expects {p.inputs}, got {ins}')
    return p.outputs


def eval_node(n, args):
    if n.op == 'const': return (n.literal,)
    if n.op == 'id': return args
    if n.op == 'copy': return args * 2
    if n.op == 'drop': return ()
    if n.op in WORLD_OPS: raise DiagramError('shared effects require a machine world')
    if n.op in caps.SIGNATURES: return caps.execute(n.op, args)[0]
    return PRIMITIVES[n.op].evaluate(*args)


def node_cost(n):
    return PRIMITIVES[n.op].cost if n.op in PRIMITIVES else (0 if n.op == 'id' else 1)


def analyse_node(n, known):
    """Abstract interpretation: only propagate provably constant names."""
    args = tuple(known.get(w) for w in n.inputs)
    name = args[0].name if n.op in EFFECT_OPS and isinstance(args[0], Cell) else None
    effect = caps.footprint(n.op, args) if n.op in caps.SIGNATURES else footprint(n.op, name)
    if n.op == 'const': out = (n.literal,)
    elif n.op == 'id': out = args
    elif n.op == 'copy': out = args * 2
    elif n.op == 'cell' and type(args[0]) is str: out = (Cell(args[0]),)
    else: out = (None,) * len(n.outputs)
    known.update((p.wire, v) for p, v in zip(n.outputs, out))
    return effect


@dataclass(frozen=True)
class Diagram:
    name: str
    inputs: tuple[Port, ...]
    nodes: tuple[Node, ...]
    outputs: tuple[Port, ...]
    orders: tuple[tuple[int, int], ...] = ()
    # Inferred edges are re-derived when a graph is inlined in a more precise
    # constant context. All remaining edges are explicit, persistent constraints.
    inferred_orders: tuple[tuple[int, int], ...] = ()

    @property
    def domain(self): return tuple(p.type for p in self.inputs)

    @property
    def codomain(self): return tuple(p.type for p in self.outputs)

    def validate(self):
        live = {}
        seen = set()
        ids = set()
        def introduce(p):
            if type(p.wire) is not int or p.wire < 0 or type(p.name) is not str or p.type not in TYPES or p.wire in seen:
                raise DiagramError(f'invalid or repeated wire {p}')
            seen.add(p.wire)
            live[p.wire] = p.type
        for p in self.inputs: introduce(p)
        for n in self.nodes:
            if type(n.id) is not int or n.id < 0 or n.id in ids: raise DiagramError(f'invalid or repeated node ID {n.id}')
            if n.op != 'const' and n.literal is not None: raise DiagramError('unexpected literal on nonconstant node')
            ids.add(n.id)
            types = []
            for w in n.inputs:
                if type(w) is not int or w not in live: raise DiagramError(f'node {n.id}: unavailable or already consumed wire {w}')
                types.append(live.pop(w))
            expected = signature(n.op, types, n.literal)
            if tuple(p.type for p in n.outputs) != expected:
                raise DiagramError(f'node {n.id}: invalid output signature')
            for p in n.outputs: introduce(p)
        for p in self.outputs:
            if type(p.wire) is not int or live.pop(p.wire, None) != p.type:
                raise DiagramError(f'invalid or repeated output wire {p.wire}')
        if live: raise DiagramError(f'unconsumed wires: {live}')
        # Explicit precedence is forward in the stored topological order.
        pos = {n.id: i for i, n in enumerate(self.nodes)}
        if len(set(self.orders)) != len(self.orders) or any(
            type(a) is not int or type(b) is not int or a not in pos or b not in pos or pos[a] >= pos[b] for a, b in self.orders
        ): raise DiagramError('invalid effect precedence edges')
        effects = self.effects()
        if any(effect.writes for effect in effects.values()):
            # Propagate reachability through every node, but assign bits only
            # to effectful nodes. Pure ancestry cannot participate in a conflict.
            pred = self.predecessors()
            reachable = {}
            effect_nodes = []
            writes_exact = defaultdict(int)
            writes_wild = defaultdict(int)
            writes_by_kind = defaultdict(int)
            accesses_exact = defaultdict(int)
            accesses_wild = defaultdict(int)
            accesses_by_kind = defaultdict(int)
            for node in self.nodes:
                mask = 0
                for parent in pred[node.id]:
                    mask |= reachable[parent]
                effect = effects[node.id]
                if effect.locations:
                    candidate_mask = 0
                    for kind, name in effect.locations:
                        if name is None:
                            candidate_mask |= writes_by_kind[kind]
                        else:
                            candidate_mask |= writes_exact[kind, name] | writes_wild[kind]
                    if effect.writes:
                        for kind, name in effect.writes:
                            if name is None:
                                candidate_mask |= accesses_by_kind[kind]
                            else:
                                candidate_mask |= accesses_exact[kind, name] | accesses_wild[kind]
                    # Ignore all candidates already ordered before this node in
                    # one bigint operation; inspect only potentially unordered
                    # effects, then apply the exact alias predicate.
                    unordered = candidate_mask & ~mask
                    while unordered:
                        bit = unordered & -unordered
                        previous = effect_nodes[bit.bit_length() - 1]
                        if effects[previous].conflicts(effect):
                            raise DiagramError(f'unordered interference between nodes {previous} and {node.id}')
                        unordered ^= bit
                    bit = 1 << len(effect_nodes)
                    effect_nodes.append(node.id)
                    mask |= bit
                    for kind, name in effect.locations:
                        accesses_by_kind[kind] |= bit
                        if name is None:
                            accesses_wild[kind] |= bit
                        else:
                            accesses_exact[kind, name] |= bit
                    for kind, name in effect.writes:
                        writes_by_kind[kind] |= bit
                        if name is None:
                            writes_wild[kind] |= bit
                        else:
                            writes_exact[kind, name] |= bit
                reachable[node.id] = mask
        if (type(self.inferred_orders) is not tuple or len(set(self.inferred_orders))!=len(self.inferred_orders)
                or not set(self.inferred_orders)<=set(self.orders)
                or any(not effects[a].conflicts(effects[b]) for a,b in self.inferred_orders)):
            raise DiagramError('invalid inferred effect precedence')
        return self

    def effects(self):
        known = {}
        return {n.id: analyse_node(n, known) for n in self.nodes}

    def predecessors(self):
        producer = {p.wire: n.id for n in self.nodes for p in n.outputs}
        pred = {n.id: {producer[w] for w in n.inputs if w in producer} for n in self.nodes}
        for a, b in self.orders: pred[b].add(a)
        return pred

    def then(self, other, name=None):
        if self.codomain != other.domain:
            raise DiagramError(f'composition mismatch: {self.codomain} != {other.domain}')
        b = Builder([(p.name, p.type) for p in self.inputs])
        mid = b.inline(self, b.inputs)
        result = b.inline(other, mid)
        return b.finish(name or f'{self.name} >> {other.name}', result)

    def tensor(self, other, name=None):
        self.validate(); other.validate()
        for i, a in self.effects().items():
            for j, c in other.effects().items():
                if a.conflicts(c):
                    raise DiagramError(f'tensor interference: {self.name}[{i}] and {other.name}[{j}]; use sequential composition or prove disjoint named cells')
        b = Builder([(p.name, p.type) for p in self.inputs + other.inputs])
        a = b.inline(self, b.inputs[:len(self.inputs)])
        c = b.inline(other, b.inputs[len(self.inputs):])
        return b.finish(name or f'{self.name} ** {other.name}', a + c)

    def cost(self):
        """Toy weighted work/span; no claim about wall-clock latency."""
        finish = {p.wire: 0 for p in self.inputs}
        depth = {p.wire: 0 for p in self.inputs}
        work = span = 0
        layers = defaultdict(list)
        times, depths = {}, {}
        preds = self.predecessors()
        for n in self.nodes:
            t = max((times[p] for p in preds[n.id]), default=0) + node_cost(n)
            d = max((depths[p] for p in preds[n.id]), default=0) + 1
            times[n.id], depths[n.id] = t, d
            work += node_cost(n)
            span = max(span, t)
            layers[d].append(n.id)
            for p in n.outputs:
                finish[p.wire] = t
                depth[p.wire] = d
        return {'nodes': len(self.nodes), 'work': work, 'span': span,
                'layers': [layers[i] for i in sorted(layers)]}

    def interpret(self, algebra, inputs):
        """Fold a diagram into a user-supplied algebra: (Node, tuple) -> tuple.

        The handler is trusted, and must obey its arities. A handler that has
        hidden effects or ignores equations is not necessarily a monoidal
        interpretation. Inputs and outputs are values of the chosen algebra,
        rather than necessarily runtime values of the source language.
        """
        self.validate()
        inputs = tuple(inputs)
        if len(inputs) != len(self.inputs):
            raise DiagramError(f'interpretation expects {len(self.inputs)} inputs')
        live = {p.wire: v for p, v in zip(self.inputs, inputs)}
        for n in self.nodes:
            values = tuple(algebra(n, tuple(live.pop(w) for w in n.inputs)))
            if len(values) != len(n.outputs):
                raise DiagramError(f'interpretation returned wrong arity at node {n.id}')
            live.update((p.wire, v) for p, v in zip(n.outputs, values))
        return tuple(live[p.wire] for p in self.outputs)

    def dependencies(self):
        """Wire-only syntactic input-to-output dependency interpretation.

        Shared world reads/writes and effect precedence are reported separately
        by effects() and predecessors(); this is NOT a full information-flow analysis."""
        def algebra(n, args):
            deps = frozenset().union(*args)
            return (deps,) * len(n.outputs)
        result = self.interpret(algebra, (frozenset((i,)) for i in range(len(self.inputs))))
        return [{'output': i, 'inputs': sorted(deps)} for i, deps in enumerate(result)]

    def symbolic(self):
        """Expression interpretation; not an equivalence prover."""
        def algebra(n, args):
            if n.op == 'const': return (repr(n.literal),)
            if n.op == 'id': return args
            if n.op == 'copy': return args * 2
            if n.op == 'drop': return ()
            term = n.op + '(' + ', '.join(args) + ')'
            return tuple(term if len(n.outputs) == 1 else f'{term}[{i}]' for i in range(len(n.outputs)))
        return self.interpret(algebra, (f'x{i}' for i in range(len(self.inputs))))

    def canonical(self):
        """Exact port-graph isomorphism key, not equational equivalence."""
        from graph import canonical
        return canonical(self)

    def digest(self):
        from graph import digest
        return digest(self)

    def serialize(self):
        from graph import serialize
        return serialize(self)

    def dot(self):
        import json
        def q(x): return json.dumps(str(x), ensure_ascii=True)
        lines = ['digraph diagram {', '  rankdir=LR;', '  node [shape=box];']
        producer = {}
        for i, p in enumerate(self.inputs):
            lines.append(f'  i{i} [shape=oval,label={q((p.name or str(i)) + ": " + p.type)}];')
            producer[p.wire] = (f'i{i}', p.type, 0)
        for n in self.nodes:
            label = f'{n.id}: {n.op}' + (f' {n.literal!r}' if n.op == 'const' else '')
            lines.append(f'  n{n.id} [label={q(label)}];')
            for j, w in enumerate(n.inputs):
                src, t, k = producer[w]
                lines.append(f'  {src} -> n{n.id} [label={q(f"w{w}: {t} (out {k}, in {j})")}];')
            for j, p in enumerate(n.outputs): producer[p.wire] = (f'n{n.id}', p.type, j)
        for i, p in enumerate(self.outputs):
            lines.append(f'  o{i} [shape=oval,label={q(str(i) + ": " + p.type)}];')
            src, t, k = producer[p.wire]
            lines.append(f'  {src} -> o{i} [label={q(f"w{p.wire}: {t} (out {k})")}];')
        for a,b in self.orders: lines.append(f'  n{a} -> n{b} [style=dashed,label="effect order"];')
        return '\n'.join(lines + ['}']) + '\n'


class Builder:
    def __init__(self, inputs):
        self.next_wire = 0
        self.nodes = []
        self.orders = set()
        self.forced_orders = set()
        self.inferred_orders = set()
        self.known = {}
        self.effects = {}
        self.inputs = tuple(self.port(t, name) for name, t in inputs)

    def port(self, t, name=''):
        p = Port(self.next_wire, t, name)
        self.next_wire += 1
        return p

    def emit(self, op, args, literal=None, names=None):
        types = signature(op, [p.type for p in args], literal)
        if names is not None and len(names) != len(types):
            raise DiagramError(f'{op} returns {len(types)} value(s), got {len(names)} bindings')
        outs = tuple(self.port(t, names[i] if names else '') for i, t in enumerate(types))
        n = Node(len(self.nodes), op, tuple(p.wire for p in args), outs, literal)
        effect = analyse_node(n, self.known)
        inferred={(i, n.id) for i, old in self.effects.items() if old.conflicts(effect)}
        self.inferred_orders.update(inferred); self.orders.update(inferred)
        self.effects[n.id] = effect
        self.nodes.append(n)
        return outs

    def inline(self, d, args):
        if tuple(p.type for p in args) != d.domain:
            raise DiagramError(f'{d.name} expects {d.domain}, got {tuple(p.type for p in args)}')
        d.validate()
        wires = {p.wire: arg for p, arg in zip(d.inputs, args)}
        ids = {}
        for n in d.nodes:
            ids[n.id] = len(self.nodes)
            out = self.emit(n.op, [wires[w] for w in n.inputs], n.literal, [p.name for p in n.outputs])
            wires.update((old.wire, new) for old, new in zip(n.outputs, out))
        # Inferred edges depend on the current abstract input environment.
        # Re-derive them through emit; transport only explicit constraints.
        forced={(ids[a],ids[b]) for a,b in d.orders if (a,b) not in d.inferred_orders}
        self.forced_orders.update(forced); self.orders.update(forced)
        return tuple(wires[p.wire] for p in d.outputs)

    def finish(self, name, outs):
        return Diagram(name, self.inputs, tuple(self.nodes), tuple(outs), tuple(sorted(self.orders)),
                       tuple(sorted((self.orders & self.inferred_orders)-self.forced_orders))).validate()


def identity(types):
    b = Builder([('', t) for t in types])
    return b.finish('identity', b.inputs)


def permutation(types, order):
    if sorted(order) != list(range(len(types))):
        raise DiagramError('not a permutation')
    b = Builder([('', t) for t in types])
    return b.finish('permute', tuple(b.inputs[i] for i in order))


def optimize(d):
    """Local, type-preserving equations on the idealized value semantics.

    Remove id and inverse unary pairs; fold pure constant operations. No resource
    operation is removed, and cost/debug traces are not required to be preserved.
    """
    d.validate()
    # This destructive optimizer has no history-preservation contract.
    # Do not rebuild effectful or explicitly ordered diagrams.
    if d.orders or any(n.op in WORLD_OPS or n.op in caps.SIGNATURES for n in d.nodes): return d
    current = d
    while True:
        producers = {p.wire: n for n in current.nodes for p in n.outputs}
        skip = set()
        aliases = {}
        folded = {}
        for n in current.nodes:
            if n.id in skip: continue
            if n.op == 'id':
                skip.add(n.id); aliases[n.outputs[0].wire] = n.inputs[0]
                continue
            if len(n.inputs) == len(n.outputs) == 1:
                prev = producers.get(n.inputs[0])
                if prev and prev.id not in skip and prev.id not in folded and (prev.op, n.op) in INVERSES:
                    skip.update((prev.id, n.id))
                    aliases[n.outputs[0].wire] = prev.inputs[0]
                    continue
            if n.op in PRIMITIVES and len(n.outputs) == 1 and n.op not in ('open', 'read', 'close', 'cell', 'is_ok', 'value_or'):
                prevs = [producers.get(w) for w in n.inputs]
                if all(p and p.op == 'const' and p.id not in skip for p in prevs):
                    try:
                        value, = eval_node(n, tuple(p.literal for p in prevs))
                    except (ValueError, OverflowError):
                        continue
                    skip.update(p.id for p in prevs)
                    folded[n.id] = value
        if not skip and not folded: return current
        b = Builder([(p.name, p.type) for p in current.inputs])
        wires = {p.wire: q for p, q in zip(current.inputs, b.inputs)}
        def resolve(w):
            while w in aliases: w = aliases[w]
            return wires[w]
        for n in current.nodes:
            if n.id in skip: continue
            if n.id in folded:
                outs = b.emit('const', (), folded[n.id])
            else:
                outs = b.emit(n.op, tuple(resolve(w) for w in n.inputs), n.literal)
            wires.update((p.wire, q) for p, q in zip(n.outputs, outs))
        current = b.finish(d.name + ' [optimized]', tuple(resolve(p.wire) for p in current.outputs))


@dataclass(frozen=True)
class Step:
    node: int
    inputs: tuple[object, ...]
    outputs: tuple[object, ...]
    effect: Footprint = EMPTY
    before: Fragment = Fragment()
    after: Fragment = Fragment()


def tokens(values):
    return [v.token if isinstance(v, Permit) else v.permit.token for v in values if isinstance(v, (Permit, File))]


def _partial_inverse(node, outputs):
    if node.op == 'copy' and outputs[0] == outputs[1]:
        return outputs[:1]
    if node.op == 'const' and outputs == (node.literal,):
        return ()
    if node.op == 'double' and outputs[0] % 2 == 0:
        return (outputs[0] // 2,)
    if node.op == 'to_text' and re.fullmatch(r'0|-?[1-9][0-9]*', outputs[0]):
        return (decimal_int(outputs[0]),)
    raise DiagramError(f'outside the image of {node.op}')


@dataclass(frozen=True)
class InverseRule:
    grade: str
    recover: Callable
    opposite: str | None = None


def _named_inverse(opposite):
    return InverseRule('invertible', lambda node, outputs: PRIMITIVES[opposite].evaluate(*outputs),
                       opposite)


_INVERSE_RULES = {
    'inc': _named_inverse('dec'),
    'dec': _named_inverse('inc'),
    'reverse': _named_inverse('reverse'),
    'not': _named_inverse('not'),
    'id': InverseRule('invertible', lambda node, outputs: outputs),
    'cell': InverseRule('invertible', lambda node, outputs: (outputs[0].name,)),
    **{op: InverseRule('partial_inverse', _partial_inverse)
       for op in ('copy', 'const', 'double', 'to_text')},
}
INVERSES = frozenset((op, rule.opposite) for op, rule in _INVERSE_RULES.items()
                     if rule.opposite is not None)


_LOGGED_OPS = frozenset({
    'drop', 'add', 'mul', 'eq', 'upper', 'concat', 'length', 'is_ok', 'value_or',
    'get_cell', 'put_cell', 'add_cell', 'alloc_cell', 'free_cell', 'open', 'read', 'close',
}) | frozenset(caps.SIGNATURES)
_GRADES = ('invertible', 'partial_inverse', 'logged', 'compensable', 'irreversible')


def reversibility_grade(diagram):
    """Join the primitive grades of a validated concrete graph."""
    grade = 0
    for node in diagram.nodes:
        rule = _INVERSE_RULES.get(node.op)
        step = rule.grade if rule else 'logged' if node.op in _LOGGED_OPS else 'irreversible'
        grade = max(grade, _GRADES.index(step))
    return _GRADES[grade]


def recover_inputs(node, outputs):
    """Recover inputs of a validated primitive node from typed output values."""
    rule = _INVERSE_RULES.get(node.op)
    if rule is None:
        raise DiagramError(f'no executable inverse for {node.op}')
    outputs = tuple(outputs)
    if tuple(value_type(x) for x in outputs) != tuple(p.type for p in node.outputs):
        raise DiagramError(f'inverse of {node.op}: output boundary mismatch')
    return rule.recover(node, outputs)


class Machine:
    """Finite deterministic dataflow machine with explicit shared resource state.

    Independent ready nodes evaluate against a single immutable snapshot; their
    disjoint-write patches are committed transactionally one at a time. Undo
    follows both data dependencies and conservative effect precedence edges.
    """
    def __init__(self, d, inputs, world=None):
        self.diagram = d.validate()
        inputs = tuple(inputs)
        if tuple(value_type(v) for v in inputs) != d.domain:
            raise DiagramError(f'input values do not match {d.domain}')
        self.initial_tokens = sorted(tokens(inputs))
        if len(set(self.initial_tokens)) != len(self.initial_tokens):
            raise DiagramError('duplicate linear capability token at host boundary')
        self.live = {p.wire: v for p, v in zip(d.inputs, inputs)}
        self.nodes = {n.id: n for n in d.nodes}
        self.history = {}
        self.consumers = {w: n.id for n in d.nodes for w in n.inputs}
        self.pred = d.predecessors()
        self.static_effects = d.effects()
        self.world = Fragment.world() if world is None else world
        if not isinstance(self.world, Fragment) or self.world.free is None:
            raise DiagramError('machine needs a full resource world')
        self.initial_world = self.world
        self.capacity = self.world.capacity
        # Older host-created worlds may lack the new coordinate. Normalize
        # only an empty legacy vault; an incomplete nonempty vault is invalid.
        if self.world.vault_free is None:
            if self.world.vault: raise DiagramError('missing protected pool')
            self.world = Fragment(self.world.cells, self.world.free, (), 0)
            self.initial_world = self.world
        self.vault_capacity = self.world.vault_capacity
        self.fused_pairs = []
        self._check_resources(self.live, self.world)

    def _check_resources(self, live, world):
        if sorted(tokens(live.values())) != self.initial_tokens:
            raise DiagramError('linear capability invariant violated')
        if world.capacity != self.capacity or world.vault_capacity != self.vault_capacity:
            raise DiagramError('pool conservation invariant violated')
        try: caps.check_ledger(live.values(), world)
        except ValueError as exc: raise DiagramError(str(exc)) from exc

    def ready(self):
        return [n.id for n in self.diagram.nodes if n.id not in self.history and self.pred[n.id] <= self.history.keys() and all(w in self.live for w in n.inputs)]

    def _validate_step(self, step):
        n = self.nodes[step.node]
        if tuple(value_type(v) for v in step.outputs) != tuple(p.type for p in n.outputs):
            raise DiagramError(f'primitive {n.op} violated its signature')
        if sorted(tokens(step.inputs)) != sorted(tokens(step.outputs)):
            raise DiagramError('primitive violated local capability conservation')
        if n.op in caps.SIGNATURES:
            actual = caps.footprint(n.op, step.inputs, actual=True)
            if step.effect != actual:
                raise DiagramError('invalid capability footprint')
            expected, after = caps.execute(n.op, step.inputs, step.before)
            if step.outputs != expected or step.after != after:
                raise DiagramError('invalid capability transition')
        elif n.op in EFFECT_OPS:
            actual = footprint(n.op, step.inputs[0].name)
            if step.effect != actual:
                raise DiagramError('invalid shared-cell footprint')
            expected, after = execute_effect(n.op, step.inputs, step.before)
            if step.outputs != expected or step.after != after:
                raise DiagramError('invalid shared-cell transition')
        else:
            if step.effect != EMPTY or step.before != Fragment() or step.after != Fragment():
                raise DiagramError('unexpected world fragment on local operation')
            if any(type(v) in (caps.Rights, caps.Authority) for v in step.inputs + step.outputs):
                if n.op != 'id' or step.inputs != step.outputs:
                    raise DiagramError('invalid transport of protected permissions')
        if not self.static_effects[n.id].covers(step.effect):
            raise DiagramError('runtime effect outside static certificate')
        unchanged = step.effect.locations - step.effect.writes
        if step.before.project(unchanged) != step.after.project(unchanged):
            raise DiagramError('primitive wrote outside its write footprint')
        if step.before.project(step.effect.locations) != step.before or step.after.project(step.effect.locations) != step.after:
            raise DiagramError('primitive accessed an out-of-region fragment')

    def _evaluate(self, i):
        n = self.nodes[i]
        args = tuple(self.live[w] for w in n.inputs)
        if n.op in caps.SIGNATURES:
            effect = caps.footprint(n.op, args, actual=True)
            before = self.world.project(effect.locations)
            outs, after = caps.execute(n.op, args, before)
            step = Step(i, args, tuple(outs), effect, before, after)
        elif n.op in EFFECT_OPS:
            effect = footprint(n.op, args[0].name)
            before = self.world.project(effect.locations)
            outs, after = execute_effect(n.op, args, before)
            step = Step(i, args, tuple(outs), effect, before, after)
        else:
            step = Step(i, args, tuple(eval_node(n, args)))
        self._validate_step(step)
        return step

    def _commit(self, step):
        n = self.nodes[step.node]
        if n.id not in self.ready() or tuple(self.live[w] for w in n.inputs) != step.inputs:
            raise DiagramError('stale or unavailable step inputs')
        self._validate_step(step)
        if self.world.project(step.effect.locations) != step.before:
            raise DiagramError('stale shared-resource snapshot')
        world = self.world.replace(step.effect.writes, step.after.project(step.effect.writes))
        live = dict(self.live)
        for w in n.inputs: del live[w]
        live.update((p.wire, v) for p, v in zip(n.outputs, step.outputs))
        self._check_resources(live, world)
        self.live = live
        self.world = world
        self.history[n.id] = step

    def step(self, i):
        if i not in self.ready(): raise DiagramError(f'node {i} not ready; ready={self.ready()}')
        result = self._evaluate(i)
        self._commit(result)
        return result

    def fuse_inverse(self, i):
        """Contract a certified pure inverse pair while keeping its two logical steps.

        First intermediate value is evaluated and retained; second evaluation is
        replaced by the original input. Every original node remains undoable.
        Returns False if contraction is not applicable in this configuration.
        """
        if i not in self.ready(): return False
        a = self.nodes[i]
        if len(a.inputs) != 1 or len(a.outputs) != 1: return False
        j = self.consumers.get(a.outputs[0].wire)
        if j is None or j in self.history: return False
        b = self.nodes[j]
        if (a.op,b.op) not in INVERSES or b.inputs != (a.outputs[0].wire,) or len(b.outputs) != 1:
            return False
        if not (self.pred[j] - {i}) <= self.history.keys(): return False
        first = self._evaluate(i)
        second = Step(j, first.outputs, first.inputs)
        self._validate_step(second)
        self._commit(first)
        self._commit(second)
        self.fused_pairs.append((i,j))
        return True

    def run(self, schedule='forward', seed=0, workers=4, preserve_history=False):
        if schedule not in ('forward', 'reverse', 'random', 'parallel'):
            raise DiagramError(f'unknown schedule {schedule}')
        if workers < 1: raise DiagramError('workers must be positive')
        if preserve_history and schedule == 'parallel':
            raise DiagramError('history-preserving contractions currently use a serial scheduler')
        rng = random.Random(seed)
        while len(self.history) < len(self.nodes):
            ready = self.ready()
            if not ready: raise DiagramError('no enabled node')
            if schedule == 'parallel':
                with ThreadPoolExecutor(max_workers=workers) as pool:
                    steps = list(pool.map(self._evaluate, ready))
                if any(a.effect.conflicts(b.effect) for i,a in enumerate(steps) for b in steps[i+1:]):
                    raise DiagramError('interference in parallel batch')
                for s in steps: self._commit(s)
            else:
                i = ready[0] if schedule == 'forward' else ready[-1] if schedule == 'reverse' else rng.choice(ready)
                if not preserve_history or not self.fuse_inverse(i): self.step(i)
        return self.result()

    def result(self):
        if len(self.history) != len(self.nodes): raise DiagramError('diagram not complete')
        return tuple(self.live[p.wire] for p in self.diagram.outputs)

    def undo(self, i, cascade=False):
        if i not in self.history: raise DiagramError(f'node {i} has not executed')
        blocked = set()
        pending = [i]
        while pending:
            j = pending.pop()
            for k in self.history:
                if j in self.pred[k] and k not in blocked:
                    blocked.add(k); pending.append(k)
        if blocked and not cascade:
            raise DiagramError(f'node {i} has executed dependents {sorted(blocked)}; use cascade')
        targets = blocked | {i}
        undone = []
        world = self.world
        live = dict(self.live)
        history = dict(self.history)
        for j in reversed(list(self.history)):
            if j not in targets: continue
            n = self.nodes[j]
            step = history[j]
            writes = step.effect.writes
            if world.project(writes) != step.after.project(writes):
                raise DiagramError('stale state in undo')
            world = world.replace(writes, step.before.project(writes))
            for p in n.outputs: del live[p.wire]
            live.update(zip(n.inputs, step.inputs))
            self._check_resources(live, world)
            del history[j]
            undone.append(j)
        self.world = world
        self.live = live
        self.history = history
        return undone
