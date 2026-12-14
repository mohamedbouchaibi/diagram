"""Ahead-of-time host executable for checked scalar flow programs."""
from __future__ import annotations

from hashlib import sha256
import os
from pathlib import Path
import subprocess
import tempfile

from core import DiagramError
from flow_ir import LIST_OPS, LIST_TYPES, OPS, Program, operation_width
from flow_list_heap import (HEAP_HEADER, LIST_CODES, heap_setup, reference_list_input,
                            reference_list_operation, root_declarations, root_maps,
                            rooted_operation)
from native import fits, _literal

SUPPORTED = frozenset({'add', 'sub', 'mul', 'neg', 'inc', 'dec', 'double',
                       'eq', 'eq_int', 'lt_int', 'le_int', 'gt_int', 'ge_int',
                       'not', 'div_int', 'mod_int',
                       'i64_from_int', 'i64_to_int', 'i64_add', 'i64_sub', 'i64_mul',
                       'i64_neg', 'i64_div', 'i64_mod', 'i64_eq', 'i64_lt', 'i64_le',
                       'i64_gt', 'i64_ge',
                       'w64_from_int', 'w64_to_int', 'w64_add', 'w64_sub', 'w64_mul',
                       'w64_neg', 'w64_div', 'w64_mod', 'w64_eq', 'w64_lt', 'w64_le',
                       'w64_gt', 'w64_ge'})
TEXT_OPS = frozenset({'upper', 'reverse', 'concat', 'length', 'to_text', 'eq_text',
                      'lt_text', 'char_at', 'codepoint_at'})
MAX_BLOCKS = 512
MAX_OPS = 10000


def reference_operation(op, register):
    """Python reference emitter for the Diagram-authored scalar backend."""
    tag = op[0]
    if tag in LIST_OPS:
        return reference_list_operation(op, register)
    dest = f'r{register}'
    if tag in ('const', 'const_i64'):
        value = int(op[1]) if op[1] is not None else 0
        return [f'        int64_t {dest} = {_literal(value)};']
    if tag == 'const_w64':
        return [f'        int64_t {dest} = (int64_t)UINT64_C({op[1]});']
    if tag in ('i64_from_int', 'i64_to_int', 'w64_from_int'):
        return [f'        int64_t {dest} = r{op[1]};']
    if tag == 'w64_to_int':
        return [f'        if ((uint64_t)r{op[1]} > (uint64_t)INT64_MAX) return 1;',
                f'        int64_t {dest} = r{op[1]};']
    if tag == 'call':
        target, refs = op[1:]
        rows = ['        if (diagram_stack_exhausted()) return 4;',
                f'        int64_t ca{register}[ARG_WIDTH] = {{0}};']
        rows += [f'        ca{register}[{i}] = r{ref};' for i, ref in enumerate(refs)]
        rows += [f'        int64_t cr{register}[1] = {{0}};',
                 f'        int status{register} = run_block({target}, ca{register}, cr{register}, fuel, depth + 1);',
                 f'        if (status{register}) return status{register};',
                 f'        int64_t {dest} = cr{register}[0];']
        return rows
    if tag == 'call_many':
        target, refs, count = op[1:]
        rows = ['        if (diagram_stack_exhausted()) return 4;',
                f'        int64_t ca{register}[ARG_WIDTH] = {{0}};']
        rows += [f'        ca{register}[{i}] = r{ref};' for i, ref in enumerate(refs)]
        rows += [f'        int64_t cr{register}[{max(1, count)}] = {{0}};',
                 f'        int status{register} = run_block({target}, ca{register}, cr{register}, fuel, depth + 1);',
                 f'        if (status{register}) return status{register};']
        rows += [f'        int64_t r{register+i} = cr{register}[{i}];' for i in range(count)]
        return rows
    if tag in ('add', 'sub', 'mul', 'neg', 'inc', 'dec', 'double',
               'i64_add', 'i64_sub', 'i64_mul', 'i64_neg'):
        base = tag.removeprefix('i64_')
        if base in ('add', 'sub', 'mul'):
            fn, left, right = base, f'r{op[1]}', f'r{op[2]}'
        elif base == 'neg':
            fn, left, right = 'sub', 'INT64_C(0)', f'r{op[1]}'
        else:
            fn = 'mul' if base == 'double' else 'add' if base == 'inc' else 'sub'
            left = f'r{op[1]}'
            right = 'INT64_C(2)' if base == 'double' else 'INT64_C(1)'
        return [f'        int64_t {dest};',
                f'        if (__builtin_{fn}_overflow({left}, {right}, &{dest})) return 1;']
    if tag in ('div_int', 'mod_int', 'i64_div', 'i64_mod'):
        left, right = f'r{op[1]}', f'r{op[2]}'
        if tag in ('div_int', 'i64_div'):
            return [f'        if ({right} == 0) return 5;',
                    f'        if ({left} == INT64_MIN && {right} == -1) return 1;',
                    f'        int64_t {dest} = {left} / {right};',
                    f'        int64_t rem{register} = {left} % {right};',
                    f'        if (rem{register} && ((rem{register} < 0) != ({right} < 0))) --{dest};']
        return [f'        if ({right} == 0) return 5;',
                f'        int64_t {dest} = 0;',
                f'        if (!({left} == INT64_MIN && {right} == -1)) {{',
                f'          {dest} = {left} % {right};',
                f'          if ({dest} && (({dest} < 0) != ({right} < 0))) {dest} += {right};',
                '        }']
    if tag in ('w64_add', 'w64_sub', 'w64_mul'):
        sym = {'w64_add': '+', 'w64_sub': '-', 'w64_mul': '*'}[tag]
        return [f'        int64_t {dest} = (int64_t)((uint64_t)r{op[1]} {sym} (uint64_t)r{op[2]});']
    if tag == 'w64_neg':
        return [f'        int64_t {dest} = (int64_t)(UINT64_C(0) - (uint64_t)r{op[1]});']
    if tag in ('w64_div', 'w64_mod'):
        sym = '/' if tag == 'w64_div' else '%'
        return [f'        if (r{op[2]} == 0) return 5;',
                f'        int64_t {dest} = (int64_t)((uint64_t)r{op[1]} {sym} (uint64_t)r{op[2]});']
    if tag in ('w64_eq', 'w64_lt', 'w64_le', 'w64_gt', 'w64_ge'):
        cmp = {'w64_eq': '==', 'w64_lt': '<', 'w64_le': '<=', 'w64_gt': '>', 'w64_ge': '>='}[tag]
        return [f'        int64_t {dest} = (uint64_t)r{op[1]} {cmp} (uint64_t)r{op[2]};']
    if tag == 'not':
        return [f'        int64_t {dest} = !r{op[1]};']
    cmp = {'eq': '==', 'eq_int': '==', 'lt_int': '<', 'le_int': '<=',
           'gt_int': '>', 'ge_int': '>=',
           'i64_eq': '==', 'i64_lt': '<', 'i64_le': '<=',
           'i64_gt': '>', 'i64_ge': '>='}[tag]
    return [f'        int64_t {dest} = r{op[1]} {cmp} r{op[2]};']


def reference_input(typ, i):
    """Python reference for a scalar CLI argument parser."""
    if typ in LIST_CODES:
        return reference_list_input(typ, i)
    if typ == 'Bool':
        return [f'  if (!strcmp(argv[{i+1}], "true") || !strcmp(argv[{i+1}], "1")) input[{i}] = 1;',
                f'  else if (!strcmp(argv[{i+1}], "false") || !strcmp(argv[{i+1}], "0")) input[{i}] = 0;',
                '  else { fputs("expected Boolean argument\\n", stderr); return 2; }']
    if typ == 'Unit':
        return [f'  if (strcmp(argv[{i+1}], "null")) {{',
                '    fputs("expected null Unit argument\\n", stderr); return 2;',
                '  }']
    if typ == 'Word64':
        return [f'  char *end{i}; errno = 0;',
                f'  uintmax_t value{i} = strtoumax(argv[{i+1}], &end{i}, 10);',
                f'  if (errno == ERANGE || argv[{i+1}][0] < \'0\' || argv[{i+1}][0] > \'9\' || *end{i} || value{i} > UINT64_MAX) {{',
                '    fputs("expected unsigned 64-bit integer\\n", stderr); return 2;',
                '  }', f'  input[{i}] = (int64_t)(uint64_t)value{i};']
    return [f'  char *end{i}; errno = 0;',
            f'  intmax_t value{i} = strtoimax(argv[{i+1}], &end{i}, 10);',
            f'  if (errno == ERANGE || !argv[{i+1}][0] || *end{i} || value{i} < INT64_MIN || value{i} > INT64_MAX) {{',
            '    fputs("expected signed 64-bit integer\\n", stderr); return 2;',
            '  }', f'  input[{i}] = (int64_t)value{i};']


def reference_output(typ, i):
    """Python reference for one scalar JSON result."""
    rows = ["  fputc(',', stdout);"] if i else []
    if typ in LIST_CODES:
        rows.append(f'  list_output(output[{i}], {LIST_CODES[typ]-6});')
    elif typ == 'Bool':
        rows.append(f'  fputs(output[{i}] ? "true" : "false", stdout);')
    elif typ == 'Unit':
        rows.append('  fputs("null", stdout);')
    elif typ == 'Word64':
        rows.append(f'  printf("%" PRIu64, (uint64_t)output[{i}]);')
    else:
        rows.append(f'  printf("%" PRId64, output[{i}]);')
    return rows


def emit_c(program):
    if not isinstance(program, Program):
        raise DiagramError('native flow build requires a checked flow program')
    if len(program.blocks) > MAX_BLOCKS or sum(len(b.ops) for b in program.blocks) > MAX_OPS:
        raise DiagramError('native flow block/instruction budget exceeded')
    uses_text = False
    uses_lists = False
    for block in program.blocks:
        uses_lists |= any(t in LIST_TYPES for t in (*block.signature.params, *block.signature.results))
        if any(t not in LIST_TYPES and t not in ('Int', 'Bool', 'Unit', 'Text', 'Int64', 'Word64') for t in (*block.signature.params, *block.signature.results)):
            raise DiagramError('native flow supports only Int, Bool, Unit, Text, Int64 and Word64')
        uses_text |= 'Text' in (*block.signature.params, *block.signature.results)
        for op in block.ops:
            if op[0] == 'const':
                if type(op[1]) not in (int, bool, type(None), str) or (type(op[1]) is int and not fits(op[1])):
                    raise DiagramError('native flow constant must fit signed 64-bit Int, Bool, Unit or Text')
                uses_text |= type(op[1]) is str
            elif op[0] == 'const_i64':
                if type(op[1]) is not int or not fits(op[1]):
                    raise DiagramError('native flow Int64 constant out of range')
            elif op[0] == 'const_w64':
                if type(op[1]) is not int or not 0 <= op[1] < (1 << 64):
                    raise DiagramError('native flow Word64 constant out of range')
            elif op[0] in LIST_OPS:
                uses_lists = True
            elif op[0] not in ('call', 'call_many') and op[0] not in SUPPORTED and op[0] not in TEXT_OPS:
                raise DiagramError(f'native flow does not support {op[0]}')
            uses_text |= op[0] in TEXT_OPS
    if uses_text:
        from flow_native_text import emit_c_text
        return emit_c_text(program, uses_lists=uses_lists)
    from flow_diagram_codegen import emit_block, emit_case, emit_io, emit_scaffold
    input_rows, output_rows = emit_io(program, False)
    if len(input_rows) != len(program.params) or len(output_rows) != len(program.results):
        raise DiagramError('Diagram native interface omitted a boundary')
    width = max(1, *(len(b.signature.params) for b in program.blocks))
    outputs = max(1, len(program.results))
    digest = sha256(program.dumps().encode()).hexdigest()
    scaffold = emit_scaffold(False, width, outputs, digest, len(program.params))
    maps = root_maps(program) if uses_lists else [{} for _ in program.blocks]
    lines = list(scaffold['header'])
    if uses_lists:
        lines.append(HEAP_HEADER.read_text(encoding='ascii'))
    lines += scaffold['run_open']

    def tick():
        return scaffold['tick']

    def transfer(target, refs):
        result = ['        int64_t next[ARG_WIDTH] = {0};']
        result += [f'        next[{i}] = r{ref};' for i, ref in enumerate(refs)]
        result += ['        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];',
                   f'        block = {target};', '        continue;']
        return result

    for index, block in enumerate(program.blocks):
        case_open, registers = emit_case(False, index, len(block.signature.params))
        lines += [case_open, *registers]
        lines += root_declarations(maps[index])
        register = len(block.signature.params)
        diagram_ops, diagram_term = emit_block(block)
        if len(diagram_ops) != len(block.ops):
            raise DiagramError('Diagram scalar codegen omitted an operation')
        for position, (op, emitted) in enumerate(zip(block.ops, diagram_ops)):
            lines += tick()
            expected = reference_operation(op, register)
            if emitted != expected:
                raise DiagramError(f'Diagram scalar codegen disagrees with Python for {op[0]}')
            lines += rooted_operation(emitted, maps[index].get(position))
            register += operation_width(op)
        lines += tick()
        end = block.end
        if end[0] == 'return':
            expected_term = [f'        out[{i}] = r{ref};' for i, ref in enumerate(end[1])]
            expected_term.append('        return 0;')
        elif end[0] == 'jump':
            expected_term = transfer(end[1], end[2])
        else:
            expected_term = [f'        if (r{end[1]}) {{']
            expected_term += ['  ' + row for row in transfer(end[2], end[3])]
            expected_term.append('        } else {')
            expected_term += ['  ' + row for row in transfer(end[4], end[5])]
            expected_term.append('        }')
        if diagram_term != expected_term:
            raise DiagramError(f'Diagram scalar codegen disagrees with Python for {end[0]} terminator')
        lines += diagram_term
        lines.append(scaffold['case_close'])
    lines += scaffold['run_close']
    lines += scaffold['main_open']
    if uses_lists:
        lines += heap_setup(program.params)
    for i, (typ, emitted) in enumerate(zip(program.params, input_rows)):
        if typ in LIST_TYPES:
            lines.append(f'  list_push(&input_roots[{i}], &input[{i}], 1);')
        if emitted != reference_input(typ, i):
            raise DiagramError(f'Diagram native interface disagrees with Python for argument {i}')
        lines += emitted
    lines.extend('  list_pop();' for t in program.params if t in LIST_TYPES)
    lines += scaffold['main_middle']
    for i, (typ, emitted) in enumerate(zip(program.results, output_rows)):
        if emitted != reference_output(typ, i):
            raise DiagramError(f'Diagram native interface disagrees with Python for result {i}')
        lines += emitted
    lines += scaffold['main_close']
    return '\n'.join(lines)


def build_executable(program, output, compiler=None):
    source = emit_c(program)
    dest = Path(output).absolute()
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.diagram-flow-build-', dir=dest.parent) as directory:
        c_file = Path(directory) / 'flow.c'
        executable = Path(directory) / 'flow'
        c_file.write_text(source, encoding='ascii')
        command = [compiler or os.environ.get('CC', 'cc'), '-std=c11', '-O2', '-pthread',
                   '-Wall', '-Wextra', str(c_file), '-o', str(executable)]
        try:
            result = subprocess.run(command, capture_output=True, text=True, timeout=60)
        except (OSError, subprocess.TimeoutExpired) as error:
            raise DiagramError(f'native flow compiler unavailable or timed out: {error}') from error
        if result.returncode:
            raise DiagramError(f'native flow compilation failed: {result.stderr[-4000:]}')
        os.replace(executable, dest)
    return dest
