"""Use typed Diagram programs to emit checked scalar and Value C block bodies."""
from __future__ import annotations

from functools import lru_cache
from pathlib import Path

from core import DiagramError
from flow_ir import LIST_OPS, operation_width
from flow_list_heap import LIST_CODES
from functional import encode
from modules import ModuleLoader, evaluate, with_arguments

SOURCE = Path(__file__).resolve().parent / 'compiler' / 'emit_scalar.df'
VALUE_SOURCE = Path(__file__).resolve().parent / 'compiler' / 'emit_value.df'
IO_SOURCE = Path(__file__).resolve().parent / 'compiler' / 'emit_io.df'
SCAFFOLD_SOURCE = Path(__file__).resolve().parent / 'compiler' / 'emit_scaffold.df'
CASE_SOURCE = Path(__file__).resolve().parent / 'compiler' / 'emit_case.df'
CONSTRUCTORS = {'add': 'Add', 'sub': 'Sub', 'mul': 'Mul', 'neg': 'Neg',
                'inc': 'Inc', 'dec': 'Dec', 'double': 'Double',
                'div_int': 'Div', 'mod_int': 'Mod', 'eq': 'Eq',
                'eq_int': 'EqInt', 'lt_int': 'Lt', 'le_int': 'Le',
                'gt_int': 'Gt', 'ge_int': 'Ge', 'not': 'Not',
                'i64_from_int': 'CopyInt', 'i64_to_int': 'CopyInt',
                'i64_add': 'Add', 'i64_sub': 'Sub', 'i64_mul': 'Mul',
                'i64_neg': 'Neg', 'i64_div': 'Div', 'i64_mod': 'Mod',
                'i64_eq': 'EqInt', 'i64_lt': 'Lt', 'i64_le': 'Le',
                'i64_gt': 'Gt', 'i64_ge': 'Ge',
                'w64_from_int': 'CopyInt', 'w64_to_int': 'W64ToInt',
                'w64_add': 'W64Add', 'w64_sub': 'W64Sub', 'w64_mul': 'W64Mul',
                'w64_neg': 'W64Neg', 'w64_div': 'W64Div', 'w64_mod': 'W64Mod',
                'w64_eq': 'W64Eq', 'w64_lt': 'W64Lt', 'w64_le': 'W64Le',
                'w64_gt': 'W64Gt', 'w64_ge': 'W64Ge'}
TEXT_CONSTRUCTORS = {'upper': 'Upper', 'reverse': 'Reverse',
                     'concat': 'Concat', 'length': 'Length', 'to_text': 'ToText',
                     'eq_text': 'EqText', 'lt_text': 'LtText', 'char_at': 'CharAt',
                     'codepoint_at': 'CodepointAt'}
BATCH = 128


@lru_cache(maxsize=5)
def _unit(source):
    return ModuleLoader.for_file(source).functional(source)


def _variant(op, dest, value_mode):
    tag = op[0]
    if tag in LIST_OPS:
        kind, action = LIST_OPS[tag]
        flags = [kind == '[Word64]'] if action == 'compare' else []
        return {'constructor': 'List'+action.capitalize(), 'fields': [*op[1:], *flags, dest]}
    if tag in ('const', 'const_i64'):
        if value_mode and type(op[1]) is str:
            from flow_native_text import _bytes_literal, _constant
            data = _constant(op[1])
            return {'constructor': 'TextConst',
                    'fields': [_bytes_literal(data), len(data), dest]}
        value = int(op[1]) if op[1] is not None else 0
        return {'constructor': 'Const', 'fields': [value, dest]}
    if tag == 'const_w64':
        return {'constructor': 'ConstW64', 'fields': [op[1], dest]}
    if tag == 'call':
        return {'constructor': 'Call', 'fields': [op[1], list(op[2]), dest]}
    if tag == 'call_many':
        return {'constructor': 'CallMany', 'fields': [op[1], list(op[2]), dest, op[3]]}
    if tag in CONSTRUCTORS:
        return {'constructor': CONSTRUCTORS[tag], 'fields': [*op[1:], dest]}
    if value_mode and tag in TEXT_CONSTRUCTORS:
        return {'constructor': TEXT_CONSTRUCTORS[tag], 'fields': [*op[1:], dest]}
    raise DiagramError(f'Diagram codegen does not support {tag}')


def _terminator(end):
    if end[0] == 'return':
        return {'constructor': 'Return', 'fields': [list(end[1])]}
    if end[0] == 'jump':
        return {'constructor': 'Jump', 'fields': [end[1], list(end[2])]}
    if end[0] == 'branch':
        return {'constructor': 'Branch',
                'fields': [end[1], end[2], list(end[3]), end[4], list(end[5])]}
    raise DiagramError('Diagram codegen received invalid terminator')


def emit_block(block, value_mode=False):
    """Return C lines for checked operations and the block terminator."""
    rows = []
    register = len(block.signature.params)
    for op in block.ops:
        rows.append(_variant(op, register, value_mode))
        register += operation_width(op)
    operations = []
    terminator = None
    for start in range(0, max(1, len(rows)), BATCH):
        chunk = rows[start:start + BATCH]
        argument = {'ops': chunk, 'term': _terminator(block.end)}
        source = VALUE_SOURCE if value_mode else SOURCE
        emitted = encode(evaluate(with_arguments(_unit(source), [argument]), fuel=1_000_000))
        if (type(emitted) is not dict or set(emitted) != {'ops', 'term'} or
                type(emitted['ops']) is not list or len(emitted['ops']) != len(chunk) or
                any(type(item) is not str or not item or '\0' in item
                    for item in emitted['ops']) or
                type(emitted['term']) is not str or not emitted['term'] or '\0' in emitted['term']):
            raise DiagramError('Diagram codegen returned invalid C lines')
        operations.extend(item.split('\n') for item in emitted['ops'])
        current = emitted['term'].split('\n')
        if terminator is not None and current != terminator:
            raise DiagramError('Diagram codegen changed terminator between batches')
        terminator = current
    return operations, terminator


def emit_operations(block):
    return emit_block(block)[0]


def emit_value_block(block):
    return emit_block(block, value_mode=True)


def emit_io(program, value_mode):
    """Return per-argument and per-result C lines from the Diagram frontend."""
    from flow_native_bootstrap import io_fragments
    codes = {'Int': 0, 'Bool': 1, 'Unit': 2, 'Text': 3, 'Int64': 4, 'Word64': 5}
    codes.update(LIST_CODES)
    if any(typ not in codes or (typ == 'Text' and not value_mode)
           for typ in (*program.params, *program.results)):
        raise DiagramError('Diagram native interface received unsupported type')
    argument = {'value_mode': value_mode,
                'params': [codes[typ] for typ in program.params],
                'results': [codes[typ] for typ in program.results]}
    native_rows = []
    for index in range(max(len(program.params), len(program.results))):
        input_kind = argument['params'][index] if index < len(program.params) else -1
        output_kind = argument['results'][index] if index < len(program.results) else -1
        fragments = io_fragments(int(value_mode), input_kind, output_kind, index)
        if fragments is None:
            native_rows = None
            break
        if (type(fragments) not in (list, tuple) or len(fragments) != 2 or
                any(type(fragment) is not str for fragment in fragments) or
                (input_kind == -1 and fragments[0]) or
                (output_kind == -1 and fragments[1])):
            raise DiagramError('native Diagram interface returned invalid boundary')
        native_rows.append(fragments)
    if native_rows is None or not native_rows:
        emitted = encode(evaluate(with_arguments(_unit(IO_SOURCE), [argument]),
                                  fuel=1_000_000, engine='vm'))
    else:
        emitted = {
            'inputs': [row[0] for index, row in enumerate(native_rows)
                       if index < len(program.params)],
            'outputs': [row[1] for index, row in enumerate(native_rows)
                        if index < len(program.results)],
        }
    if (type(emitted) is not dict or set(emitted) != {'inputs', 'outputs'} or
            any(type(emitted[key]) is not list or
                len(emitted[key]) != len(argument['params' if key == 'inputs' else 'results']) or
                any(type(item) is not str or not item or '\0' in item
                    for item in emitted[key]) for key in ('inputs', 'outputs'))):
        raise DiagramError('Diagram native interface returned invalid C lines')
    rows = [[item.split('\n') for item in emitted[key]] for key in ('inputs', 'outputs')]
    if value_mode:
        from flow_native_text import reference_input, reference_output
    else:
        from flow_native import reference_input, reference_output
    expected = ([reference_input(typ, index) for index, typ in enumerate(program.params)],
                [reference_output(typ, index) for index, typ in enumerate(program.results)])
    if rows != list(expected):
        raise DiagramError('Diagram native interface disagrees with Python reference')
    return rows


def emit_scaffold(value_mode, width, out_width, digest, param_count, memory_limit=0):
    """Emit and independently check the native C header, runner and main shell."""
    from flow_native_bootstrap import scaffold_fragments
    from flow_scaffold_reference import reference_scaffold
    spec = {'value_mode': value_mode, 'width': width, 'out_width': out_width,
            'digest': digest, 'param_count': param_count, 'memory_limit': memory_limit}
    keys = ('header', 'run_open', 'tick', 'run_close', 'main_open',
            'main_middle', 'main_close', 'case_close')
    fragments = scaffold_fragments(int(value_mode), width, out_width,
                                   digest, param_count, memory_limit)
    if fragments is None:
        emitted = encode(evaluate(with_arguments(_unit(SCAFFOLD_SOURCE), [spec]),
                                   fuel=1_000_000, engine='vm'))
    else:
        if len(fragments) != len(keys) or any(type(fragment) is not str for fragment in fragments):
            raise DiagramError('native Diagram scaffold returned invalid Text')
        emitted = {key: (fragment if key == 'case_close' else fragment.split('\n'))
                   for key, fragment in zip(keys, fragments)}
    expected = reference_scaffold(**spec)
    if emitted != expected:
        raise DiagramError('Diagram native scaffold disagrees with Python reference')
    return emitted


def emit_case(value_mode, block, count):
    """Emit and check a block opening and its parameter register declarations."""
    from flow_native_bootstrap import case_fragment
    from flow_scaffold_reference import reference_case
    opener = None
    registers = []
    for start in range(0, max(1, count), BATCH):
        size = min(BATCH, count - start)
        argument = [int(value_mode), block, start, size]
        fragment = case_fragment(*argument)
        if fragment is None:
            fragment = encode(evaluate(with_arguments(_unit(CASE_SOURCE), argument),
                                       fuel=1_000_000, engine='vm'))
        expected = reference_case(value_mode, block, start, size)
        if type(fragment) is not str or fragment.split('\n') != [expected['open'], *expected['regs']]:
            raise DiagramError('Diagram native case disagrees with Python reference')
        actual = fragment.split('\n')
        if opener is not None and actual[0] != opener:
            raise DiagramError('Diagram native case opening changed between batches')
        opener = actual[0]
        registers.extend(actual[1:])
    return opener, registers
