"""Root maps for nonmoving list cells in checked scalar Flow programs."""
from pathlib import Path

from core import DiagramError
from flow_ir import LIST_OPS, LIST_TYPES, OPS, VALUE_TYPES

HEAP_HEADER = Path(__file__).resolve().parent / 'runtime' / 'list_heap.h'
LIST_CODES = {'[Int]': 6, '[Bool]': 7, '[Unit]': 8, '[Int64]': 10, '[Word64]': 11}
MAX_ROOTS = 1024


def _uses(op):
    if op[0] in ('const', 'const_i64', 'const_w64'):
        return ()
    if op[0] in ('call', 'call_many'):
        return op[2]
    return op[1:]


def _edges(end):
    if end[0] == 'jump':
        return ((end[1], end[2]),)
    if end[0] == 'branch':
        return ((end[2], end[3]), (end[4], end[5]))
    return ()


def _live_parameters(program):
    """Ignore unused captures, including captures forwarded around a loop."""
    live = []
    edges = []
    for block in program.blocks:
        arity = len(block.signature.params)
        used = {r for op in block.ops for r in _uses(op) if r < arity}
        if block.end[0] == 'return':
            used.update(r for r in block.end[1] if r < arity)
        elif block.end[0] == 'branch' and block.end[1] < arity:
            used.add(block.end[1])
        live.append(used)
        edges.append((arity, _edges(block.end)))
    changed = True
    while changed:
        changed = False
        for i, (arity, transfers) in enumerate(edges):
            before = len(live[i])
            for target, refs in transfers:
                # A back-edge may map a register to a different position.
                live[i].update({refs[j] for j in live[target] if refs[j] < arity})
            changed |= len(live[i]) != before
    return live


def root_maps(program):
    """Before cons, save its tail. Across calls, save caller-live references.

    No collection runs during an edge transfer or before entering a callee.
    Callee arguments that die in the caller are rooted by the callee itself.
    """
    params = _live_parameters(program)
    result = []
    for block in program.blocks:
        types = list(block.signature.params)
        starts = []
        for op in block.ops:
            starts.append(len(types))
            if op[0] in ('call', 'call_many'):
                types.extend(program.blocks[op[1]].signature.results)
            elif op[0] == 'const':
                types.append(VALUE_TYPES[type(op[1])])
            elif op[0] in ('const_i64', 'const_w64'):
                types.append('Int64' if op[0] == 'const_i64' else 'Word64')
            else:
                types.append(OPS[op[0]][1])
        end = block.end
        live = set(end[1]) if end[0] == 'return' else set()
        for target, refs in _edges(end):
            live.update(refs[j] for j in params[target])
        live = {r for r in live if types[r] in LIST_TYPES}
        maps = {}
        for index in reversed(range(len(block.ops))):
            start, op = starts[index], block.ops[index]
            # Definitions become available after the safe point.
            live.difference_update(range(start, start + (op[3] if op[0] == 'call_many' else 1)))
            call = op[0] in ('call', 'call_many')
            args = {r for r in _uses(op) if types[r] in LIST_TYPES}
            if not call:
                live.update(args)
            if call or (op[0] in LIST_OPS and LIST_OPS[op[0]][1] == 'cons'):
                if len(live) > MAX_ROOTS:
                    raise DiagramError('native list root budget exceeded')
                if live:
                    maps[index] = sorted(live)
            if call:
                live.update(args)
        result.append(maps)
    return result


def root_declarations(maps):
    if not maps:
        return []
    width = max(map(len, maps.values()))
    return [f'        int64_t roots[{width}];', '        ListRoots frame;']


def rooted_operation(emitted, refs, field=''):
    if not refs:
        return emitted
    save = [f'        roots[{i}] = r{r}{field};' for i, r in enumerate(refs)]
    return [*save, f'        list_push(&frame, roots, {len(refs)});',
            *emitted, '        list_pop();']


def heap_setup(params):
    lines = ['  if (list_start()) {',
             '    fputs("cannot initialize list heap: DIAGRAM_HEAP_CELLS must be 1..4194304\\n", stderr);',
             '    return 2;',
             '  }']
    if any(t in LIST_TYPES for t in params):
        lines.append('  ListRoots input_roots[ARG_WIDTH];')
    return lines


def reference_list_input(typ, i, field=''):
    return [f'  if (list_input(argv[{i+1}], {LIST_CODES[typ]-6}, &input[{i}]{field})) {{',
            '    fputs("invalid list argument\\n", stderr); return 2;',
            '  }']


def reference_list_operation(op, register, value_mode=False):
    kind, action = LIST_OPS[op[0]]
    field = '.n' if value_mode else ''
    dest = f'r{register}'
    def assign(value):
        if value_mode:
            return f'        Value {dest} = {{.n={value}}};'
        return f'        int64_t {dest} = {value};'

    if action == 'nil':
        return [assign('0')]
    a = f'r{op[1]}{field}'
    if action == 'cons':
        return [f'        Value {dest} = {{0}};' if value_mode else f'        int64_t {dest};',
                f'        if (list_cons({a}, r{op[2]}{field}, &{dest}{field})) return 8;']
    if action == 'empty':
        return [assign('!'+a)]
    if action == 'compare':
        word = int(kind == '[Word64]')
        return [assign(f'list_compare({a}, r{op[2]}{field}, {word})')]
    return [f'        if (!{a}) {{ fputs("empty list projection\\n", stderr); return 8; }}',
            assign(f'list_cells[{a}].{action}')]
