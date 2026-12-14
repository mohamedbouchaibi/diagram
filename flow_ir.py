"""Portable typed control-flow blocks over unrestricted scalar and list values.

A register is local to one execution of one block. Operands can refer to its
parameters and preceding results. Edges simultaneously transfer their listed
arguments to a fresh register file. The verifier checks both arms of a branch
and every block, including those that execution does not visit.
"""
from __future__ import annotations

from dataclasses import dataclass
import json
import operator

from bytecode import MAX_BYTES, OPS as GRAPH_OPS
from core import DiagramError
from functional import Cons, EMPTY_LIST, INT64_MAX, INT64_MIN, WORD64_MODULUS, _int64_ops, _word64_ops, setup

FORMAT = 'diagram-flow-v1'
VALUE_TYPES = {int: 'Int', bool: 'Bool', str: 'Text', type(None): 'Unit'}
SCALARS = frozenset({'Int', 'Bool', 'Text', 'Unit', 'Int64', 'Word64'})


# List references are distinct register types. There is no conversion to or
# from an integer, even when the native runtime uses integer slot numbers.
LIST_TYPES = {f'[{t}]': t for t in ('Int', 'Bool', 'Unit', 'Int64', 'Word64')}
LIST_OPS = {f'list_{element}_{op}': (kind, op)
            for kind, element in LIST_TYPES.items()
            for op in ('nil', 'cons', 'empty', 'head', 'tail', 'compare')}


def _list_compare(a, b):
    while a is not b:
        if a is EMPTY_LIST:
            return -1
        if b is EMPTY_LIST:
            return 1
        if a.head != b.head:
            return -1 if a.head < b.head else 1
        a, b = a.tail, b.tail
    return 0


def _nonempty(value):
    if value is EMPTY_LIST:
        raise DiagramError('empty list projection')
    return value


def _argument(value, expected):
    if expected in LIST_TYPES:
        if type(value) is list:
            result = EMPTY_LIST
            for x in reversed(value):
                result = Cons(_argument(x, LIST_TYPES[expected]), result)
            return result
    elif expected == 'Int64':
        if type(value) is int and INT64_MIN <= value <= INT64_MAX:
            return value
    elif expected == 'Word64':
        if type(value) is int and 0 <= value < WORD64_MODULUS:
            return value
    elif VALUE_TYPES.get(type(value)) == expected:
        return value
    raise DiagramError('flow arguments do not match entry parameters')


def _operations():
    # Reuse scalar semantics while keeping artifact type checking independent
    # of the source compiler. Primitive instructions have one result.
    def scalar_result(fn):
        return lambda *args: fn(*args)[0]

    ops = {name: (domain, outputs[0], scalar_result(fn))
           for name, (domain, outputs, fn) in GRAPH_OPS.items() if len(outputs) == 1}
    functional_values = setup((), {})[2]
    for name, domain, result in (
        ('neg', ('Int',), 'Int'), ('sub', ('Int', 'Int'), 'Int'),
        ('div_int', ('Int', 'Int'), 'Int'), ('mod_int', ('Int', 'Int'), 'Int'),
        ('eq_text', ('Text', 'Text'), 'Bool'),
        ('char_at', ('Text', 'Int'), 'Text'),
        ('codepoint_at', ('Text', 'Int'), 'Int'),
        *((name, ('Int', 'Int'), 'Bool') for name in
          ('eq_int', 'lt_int', 'le_int', 'gt_int', 'ge_int')),
    ):
        ops[name] = (domain, result, functional_values[name].fn)
    ops['lt_text'] = (('Text', 'Text'), 'Bool', operator.lt)
    i64 = _int64_ops()
    w64 = _word64_ops()
    for prefix, table, typ in (('i64', i64, 'Int64'), ('w64', w64, 'Word64')):
        for op_name in ('from_int', 'to_int', 'add', 'sub', 'mul', 'neg', 'div', 'mod'):
            domain, result, fn = table[op_name]
            ops[f'{prefix}_{op_name}'] = (domain, result, fn)
        for cmp_name, fn in (('eq', operator.eq), ('lt', operator.lt),
                             ('le', operator.le), ('gt', operator.gt),
                             ('ge', operator.ge)):
            ops[f'{prefix}_{cmp_name}'] = ((typ, typ), 'Bool', fn)
    for kind, element in LIST_TYPES.items():
        prefix = 'list_' + element + '_'
        ops[prefix+'nil'] = ((), kind, lambda: EMPTY_LIST)
        ops[prefix+'cons'] = ((element, kind), kind, Cons)
        ops[prefix+'empty'] = ((kind,), 'Bool', lambda xs: xs is EMPTY_LIST)
        ops[prefix+'head'] = ((kind,), element, lambda xs: _nonempty(xs).head)
        ops[prefix+'tail'] = ((kind,), kind, lambda xs: _nonempty(xs).tail)
        ops[prefix+'compare'] = ((kind, kind), 'Int', _list_compare)
    return ops


OPS = _operations()


def _array(value, label):
    if type(value) is not list:
        raise DiagramError(f'{label} must be an array')
    return value


def _types(value, label):
    sequence = _array(value, label)
    if any(type(t) is not str or (t not in SCALARS and t not in LIST_TYPES) for t in sequence):
        raise DiagramError(f'invalid {label} scalar type')
    return tuple(sequence)


def _index(index, limit, label):
    if type(index) is not int or not 0 <= index < limit:
        raise DiagramError(f'invalid {label} index')
    return index


def _registers(values, registers, expected, label):
    refs = tuple(_array(values, label))
    actual = tuple(registers[_index(ref, len(registers), 'register')] for ref in refs)
    if actual != expected:
        raise DiagramError(f'{label} type mismatch: expected {expected}, got {actual}')
    return refs


def _tag(instruction):
    if type(instruction) is not list or not instruction or type(instruction[0]) is not str:
        raise DiagramError('invalid flow instruction')
    return instruction[0]


def operation_width(instruction):
    """Number of new registers produced by one validated operation."""
    return instruction[3] if instruction[0] == 'call_many' else 1


@dataclass(frozen=True)
class _Signature:
    params: tuple
    results: tuple
    explicit_results: bool


def _signature(block, default_results):
    if type(block) is not dict or set(block) not in (
        {'params', 'ops', 'end'}, {'params', 'results', 'ops', 'end'}
    ):
        raise DiagramError('invalid flow block fields')
    explicit = 'results' in block
    results = _types(block['results'], 'block results') if explicit else default_results
    return _Signature(_types(block['params'], 'block parameters'), results, explicit)


def _edge(target, args, registers, signatures):
    dest = signatures[_index(target, len(signatures), 'block')]
    return target, _registers(args, registers, dest.params, 'edge arguments')


def _operation(instruction, registers, signatures):
    op = _tag(instruction)
    if op == 'const' and len(instruction) == 2:
        typ = VALUE_TYPES.get(type(instruction[1]))
        if typ is None:
            raise DiagramError('invalid flow scalar constant')
        return tuple(instruction), (typ,)
    if op == 'const_i64' and len(instruction) == 2:
        value = instruction[1]
        if type(value) is not int or not INT64_MIN <= value <= INT64_MAX:
            raise DiagramError('invalid flow Int64 constant')
        return tuple(instruction), ('Int64',)
    if op == 'const_w64' and len(instruction) == 2:
        value = instruction[1]
        if type(value) is not int or not 0 <= value < WORD64_MODULUS:
            raise DiagramError('invalid flow Word64 constant')
        return tuple(instruction), ('Word64',)
    if op == 'call' and len(instruction) == 3:
        target, args = _edge(instruction[1], instruction[2], registers, signatures)
        results = signatures[target].results
        if len(results) != 1:
            raise DiagramError('a call instruction requires one result')
        return (op, target, args), results
    if op == 'call_many' and len(instruction) == 4:
        target, args = _edge(instruction[1], instruction[2], registers, signatures)
        count = instruction[3]
        results = signatures[target].results
        if type(count) is not int or count != len(results):
            raise DiagramError('call_many result count mismatch')
        return (op, target, args, count), results
    if op not in OPS:
        raise DiagramError(f'unknown or malformed flow operation {op}')
    domain, result, _ = OPS[op]
    return (op, *_registers(instruction[1:], registers, domain, op)), (result,)


def _terminator(end, registers, signatures, results):
    op = _tag(end)
    if op == 'return' and len(end) == 2:
        return op, _registers(end[1], registers, results, 'return values')

    def transfer(target, args):
        dest, refs = _edge(target, args, registers, signatures)
        if signatures[dest].results != results:
            raise DiagramError('jump target has different return signature')
        return dest, refs

    if op == 'jump' and len(end) == 3:
        return op, *transfer(end[1], end[2])
    if op == 'branch' and len(end) == 6:
        cond = _index(end[1], len(registers), 'condition register')
        if registers[cond] != 'Bool':
            raise DiagramError('branch condition must be Bool')
        return op, cond, *transfer(end[2], end[3]), *transfer(end[4], end[5])
    raise DiagramError('invalid flow terminator')


@dataclass(frozen=True)
class _Block:
    signature: _Signature
    ops: tuple
    end: tuple


def _encode(row):
    return [list(item) if type(item) is tuple else item for item in row]


@dataclass(frozen=True, init=False)
class Program:
    results: tuple
    blocks: tuple

    def __init__(self, data):
        if (type(data) is not dict or set(data) != {'format', 'results', 'blocks'}
                or data['format'] != FORMAT):
            raise DiagramError('invalid flow program or version')
        blocks = _array(data['blocks'], 'blocks')
        if not blocks:
            raise DiagramError('flow program needs an entry block')
        results = _types(data['results'], 'program results')
        signatures = tuple(_signature(block, results) for block in blocks)
        if signatures[0].results != results:
            raise DiagramError('entry result signature mismatch')
        checked = []
        for index, (block, signature) in enumerate(zip(blocks, signatures)):
            registers = list(signature.params)
            ops = []
            try:
                for instruction in _array(block['ops'], 'operations'):
                    row, types = _operation(instruction, registers, signatures)
                    ops.append(row)
                    registers.extend(types)
                end = _terminator(block['end'], registers, signatures, signature.results)
            except DiagramError as error:
                raise DiagramError(f'flow block {index}: {error}') from error
            checked.append(_Block(signature, tuple(ops), end))
        object.__setattr__(self, 'results', results)
        object.__setattr__(self, 'blocks', tuple(checked))

    @classmethod
    def from_data(cls, data):
        return cls(data)

    @property
    def params(self):
        return self.blocks[0].signature.params

    def to_data(self):
        rows = []
        for block in self.blocks:
            row = {'params': list(block.signature.params), 'ops': list(map(_encode, block.ops)),
                   'end': _encode(block.end)}
            if block.signature.explicit_results:
                row['results'] = list(block.signature.results)
            rows.append(row)
        return {'format': FORMAT, 'results': list(self.results), 'blocks': rows}

    def dumps(self):
        try:
            raw = json.dumps(self.to_data(), sort_keys=True, separators=(',', ':'))
        except ValueError as error:
            raise DiagramError(f'cannot encode flow program: {error}') from error
        if len(raw) > MAX_BYTES:
            raise DiagramError('flow JSON size limit exceeded')
        return raw

    @classmethod
    def loads(cls, raw):
        if type(raw) not in (str, bytes) or len(raw) > MAX_BYTES:
            raise DiagramError('invalid flow JSON size')

        def fields(pairs):
            result = dict(pairs)
            if len(result) != len(pairs):
                raise DiagramError('duplicate flow JSON key')
            return result

        try:
            data = json.loads(raw, object_pairs_hook=fields)
        except (ValueError, RecursionError) as error:
            raise DiagramError(f'invalid flow JSON: {error}') from error
        return cls.from_data(data)

    def run(self, args, fuel=None):
        """Run the flow program; fuel is an opt-in step bound (None: unbounded)."""
        if fuel is not None and (type(fuel) is not int or fuel <= 0):
            raise DiagramError('flow fuel must be a positive integer')
        if type(args) not in (tuple, list) or len(args) != len(self.params):
            raise DiagramError('flow arguments do not match entry parameters')
        block = self.blocks[0]
        registers = [_argument(x, kind) for x, kind in zip(args, self.params)]
        pc = 0
        callers = []
        while fuel is None or fuel:
            if fuel is not None:
                fuel -= 1
            if pc < len(block.ops):
                op, *operands = block.ops[pc]
                pc += 1
                if op in ('call', 'call_many'):
                    target, refs = operands[:2]
                    callers.append((block, pc, registers))
                    block = self.blocks[target]
                    registers = [registers[ref] for ref in refs]
                    pc = 0
                elif op in ('const', 'const_i64', 'const_w64'):
                    registers.append(operands[0])
                else:
                    registers.append(OPS[op][2](*(registers[ref] for ref in operands)))
                continue
            end = block.end
            if end[0] == 'return':
                result = tuple(registers[ref] for ref in end[1])
                if not callers:
                    return tuple(list(x) if kind in LIST_TYPES else x
                                 for x, kind in zip(result, self.results))
                block, pc, registers = callers.pop()
                registers.extend(result)
                continue
            if end[0] == 'jump':
                target, refs = end[1:]
            elif registers[end[1]]:
                target, refs = end[2:4]
            else:
                target, refs = end[4:]
            registers = [registers[ref] for ref in refs]
            block = self.blocks[target]
            pc = 0
        raise DiagramError('flow fuel exhausted')
