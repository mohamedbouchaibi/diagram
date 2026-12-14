"""Compile monomorphic scalar, aggregate and non-recursive data functions to flow blocks."""
from __future__ import annotations

from core import DiagramError
from flow_ir import LIST_TYPES, OPS, Program, SCALARS, VALUE_TYPES
from functional import (INT64_MAX, INT64_MIN, WORD64_MODULUS, Morphism,
                        RecordType, Ty, Var, map_children, pretty)
from flow_graph import inline_graph

CLASS_COMPARISONS = {'eq': '==', 'lt': '<', 'le': '<=', 'gt': '>', 'ge': '>='}
INT64_CONSTANTS = {'int64.min': INT64_MIN, 'int64.max': INT64_MAX}
WORD64_CONSTANTS = {'word64.max': WORD64_MODULUS - 1}
FIXED_WIDTH_OPS = {
    'int64.from_int': 'i64_from_int', 'int64.to_int': 'i64_to_int',
    'int64.add': 'i64_add', 'int64.sub': 'i64_sub', 'int64.mul': 'i64_mul',
    'int64.neg': 'i64_neg', 'int64.div': 'i64_div', 'int64.mod': 'i64_mod',
    'word64.from_int': 'w64_from_int', 'word64.to_int': 'w64_to_int',
    'word64.add': 'w64_add', 'word64.sub': 'w64_sub', 'word64.mul': 'w64_mul',
    'word64.neg': 'w64_neg', 'word64.div': 'w64_div', 'word64.mod': 'w64_mod',
}


def scalar_type(typ):
    if isinstance(typ, Ty) and typ.name == '#list' and len(typ.args) == 1:
        item = typ.args[0]
        if isinstance(item, Ty) and not item.args and f'[{item.name}]' in LIST_TYPES:
            return f'[{item.name}]'
    if isinstance(typ, Ty) and typ.name in SCALARS and not typ.args:
        return typ.name
    raise DiagramError('flow compilation requires monomorphic scalar types')


def _substitute_type(typ, mapping):
    if isinstance(typ, Var):
        return mapping.get(typ.id, typ)
    return map_children(typ, lambda child: _substitute_type(child, mapping))


def aggregate_type(typ, adts=None):
    return (isinstance(typ, RecordType) or
            (isinstance(typ, Ty) and typ.name == 'Pair' and len(typ.args) == 2) or
            (adts is not None and isinstance(typ, Ty) and typ.name in adts))


def result_template(typ, adts=None, *, _seen=None, allow_data=True):
    """Canonical static result layout; records follow their checked field order."""
    if isinstance(typ, RecordType):
        if typ.tail is not None:
            raise DiagramError('native flow aggregate boundary requires a closed record')
        return ('record', {name: result_template(field, adts, _seen=_seen, allow_data=allow_data)
                           for name, field in typ.fields})
    if isinstance(typ, Ty) and typ.name == 'Pair' and len(typ.args) == 2:
        return ('pair',
                result_template(typ.args[0], adts, _seen=_seen, allow_data=allow_data),
                result_template(typ.args[1], adts, _seen=_seen, allow_data=allow_data))
    if adts is not None and isinstance(typ, Ty) and typ.name in adts:
        if not allow_data:
            raise DiagramError(f'native flow entry boundary does not support data type {pretty(typ)}')
        seen = frozenset() if _seen is None else _seen
        if typ.name in seen:
            raise DiagramError(f'native flow does not support recursive data type {pretty(typ)}')
        next_seen = seen | {typ.name}
        variants = []
        for _rank, _local, param_ids, field_types in adts[typ.name]:
            mapping = dict(zip(param_ids, typ.args))
            inst = tuple(result_template(_substitute_type(ft, mapping), adts,
                                         _seen=next_seen, allow_data=True)
                         for ft in field_types)
            variants.append(inst)
        return ('data', typ.name, 'Int', tuple(variants))
    return ('leaf', scalar_type(typ))


def result_types(template):
    tag = template[0]
    if tag == 'leaf':
        return (template[1],)
    if tag == 'pair':
        return result_types(template[1]) + result_types(template[2])
    if tag == 'record':
        return tuple(kind for field in template[1].values() for kind in result_types(field))
    if tag == 'data':
        return (template[2],) + tuple(kind for variant in template[3]
                                      for field in variant for kind in result_types(field))
    raise DiagramError('invalid compiler result layout')


def map_shape(shape, leaf):
    tag = shape[0]
    if tag == 'leaf':
        return ('leaf', leaf(shape[1]))
    if tag == 'pair':
        return ('pair', map_shape(shape[1], leaf), map_shape(shape[2], leaf))
    if tag == 'record':
        return ('record', {name: map_shape(part, leaf)
                           for name, part in shape[1].items()})
    if tag == 'data':
        return ('data', shape[1], leaf(shape[2]),
                tuple(tuple(map_shape(part, leaf) for part in variant)
                      for variant in shape[3]))
    raise DiagramError('invalid compiler aggregate shape')


def shape_refs(shape, template=None):
    template = shape if template is None else template
    if shape[0] != template[0]:
        raise DiagramError('native flow aggregate branch shape mismatch')
    tag = shape[0]
    if tag == 'leaf':
        return [shape[1]]
    if tag == 'pair':
        return (shape_refs(shape[1], template[1]) +
                shape_refs(shape[2], template[2]))
    if tag == 'record':
        if shape[1].keys() != template[1].keys():
            raise DiagramError('native flow aggregate branch shape mismatch')
        return [reg for name, part in template[1].items()
                for reg in shape_refs(shape[1][name], part)]
    if tag == 'data':
        if shape[1] != template[1] or len(shape[3]) != len(template[3]):
            raise DiagramError('native flow aggregate branch shape mismatch')
        refs = [shape[2]]
        for variant, t_variant in zip(shape[3], template[3]):
            if len(variant) != len(t_variant):
                raise DiagramError('native flow aggregate branch shape mismatch')
            for part, t_part in zip(variant, t_variant):
                refs.extend(shape_refs(part, t_part))
        return refs
    raise DiagramError('native flow aggregate branch shape mismatch')


def pattern_names(pattern):
    tag = pattern[0]
    if tag == 'bind':
        return (pattern[1],)
    if tag in ('wild', 'lit'):
        return ()
    if tag == 'pair':
        return pattern_names(pattern[1]) + pattern_names(pattern[2])
    if tag == 'record':
        return tuple(name for _, part in pattern[1] for name in pattern_names(part))
    if tag == 'ctor':
        return tuple(name for part in pattern[2] for name in pattern_names(part))
    raise DiagramError('native flow requires a structural binding pattern')


def _list_case(pattern):
    """Expose one layer of a checked list pattern for coverage and lowering."""
    while pattern[0] == 'list' and not pattern[1] and pattern[2] is not None:
        pattern = pattern[2]
    if pattern[0] != 'list':
        return pattern
    _, items, tail = pattern
    if not items:
        return ('nil',)
    return ('cons', items[0], ('list', items[1:], tail))


def _is_irrefutable(pattern, typ, adts):
    tag = pattern[0]
    if tag in ('wild', 'bind'):
        return True
    if tag == 'list':
        return _list_case(pattern)[0] in ('wild', 'bind')
    if tag == 'lit':
        return isinstance(typ, Ty) and typ.name == 'Unit' and pattern[1] is None
    if tag == 'pair' and isinstance(typ, Ty) and typ.name == 'Pair':
        return (_is_irrefutable(pattern[1], typ.args[0], adts) and
                _is_irrefutable(pattern[2], typ.args[1], adts))
    if tag == 'record' and isinstance(typ, RecordType):
        fields = dict(typ.fields)
        return all(_is_irrefutable(sub, fields[k], adts) for k, sub in pattern[1])
    if tag == 'ctor' and isinstance(typ, Ty) and typ.name in adts:
        variants = adts[typ.name]
        if len(variants) != 1:
            return False
        _rank, _local, param_ids, field_types = variants[0]
        mapping = dict(zip(param_ids, typ.args))
        return all(_is_irrefutable(sub, _substitute_type(ft, mapping), adts)
                   for sub, ft in zip(pattern[2], field_types))
    return False


def _is_exhaustive(patterns, typ, adts, ctor_lookup):
    """Conservative exact coverage check for finite flow pattern matrices."""
    def check_rows(rows, types):
        if not rows:
            return False
        if not types:
            return True
        if any(all(_is_irrefutable(p, t, adts) for p, t in zip(row, types)) for row in rows):
            return True
        t0, rest = types[0], types[1:]
        if isinstance(t0, Ty) and t0.name == '#list':
            nil, cons, defaults = [], [], []
            for row in rows:
                case = _list_case(row[0])
                if case[0] in ('wild', 'bind'):
                    defaults.append(row[1:])
                    nil.append(row[1:])
                    cons.append((('wild',), ('wild',), *row[1:]))
                elif case[0] == 'nil':
                    nil.append(row[1:])
                elif case[0] == 'cons':
                    cons.append((*case[1:], *row[1:]))
            # A wildcard tail has no finite depth. Stop expanding it once
            # every row in the column is a wildcard.
            if len(defaults) == len(rows):
                return check_rows(defaults, rest)
            return check_rows(nil, rest) and check_rows(cons, (t0.args[0], t0, *rest))
        # Unwrap pair / record / Bool / finite ADT on column 0.
        if isinstance(t0, Ty) and t0.name == 'Pair' and len(t0.args) == 2:
            expanded = []
            for row in rows:
                p0 = row[0]
                if p0[0] in ('wild', 'bind'):
                    expanded.append((('wild',), ('wild',), *row[1:]))
                elif p0[0] == 'pair':
                    expanded.append((p0[1], p0[2], *row[1:]))
            return check_rows(expanded, (t0.args[0], t0.args[1], *rest))
        if isinstance(t0, RecordType) and t0.tail is None:
            keys = [k for k, _ in t0.fields]
            ftypes = tuple(ft for _, ft in t0.fields)
            expanded = []
            for row in rows:
                p0 = row[0]
                if p0[0] in ('wild', 'bind'):
                    expanded.append((('wild',),) * len(keys) + row[1:])
                elif p0[0] == 'record':
                    pmap = dict(p0[1])
                    expanded.append(tuple(pmap.get(k, ('wild',)) for k in keys) + row[1:])
            return check_rows(expanded, (*ftypes, *rest))
        if isinstance(t0, Ty) and t0.name == 'Unit' and not t0.args:
            return check_rows([row[1:] for row in rows], rest)
        if isinstance(t0, Ty) and t0.name == 'Bool' and not t0.args:
            for val in (False, True):
                sub = []
                for row in rows:
                    p0 = row[0]
                    if p0[0] in ('wild', 'bind') or (p0[0] == 'lit' and p0[1] is val):
                        sub.append(row[1:])
                if not check_rows(sub, rest):
                    return False
            return True
        if isinstance(t0, Ty) and t0.name in adts:
            for rank, _local, param_ids, field_types in adts[t0.name]:
                mapping = dict(zip(param_ids, t0.args))
                inst = tuple(_substitute_type(ft, mapping) for ft in field_types)
                sub = []
                for row in rows:
                    p0 = row[0]
                    if p0[0] in ('wild', 'bind'):
                        sub.append((('wild',),) * len(inst) + row[1:])
                    elif p0[0] == 'ctor' and ctor_lookup.get(p0[1]) == (t0.name, rank):
                        sub.append(tuple(p0[2]) + row[1:])
                if not check_rows(sub, (*inst, *rest)):
                    return False
            return True
        # Infinite scalar type (Int, Text, Int64, Word64): requires a wildcard/bind row.
        defaults = [row[1:] for row in rows if row[0][0] in ('wild', 'bind')]
        return check_rows(defaults, rest)

    return check_rows([(p,) for p in patterns], (typ,))


def function_parts(expr, adts=None, *, allow_data=True):
    params, names = [], []
    while expr.op == 'lam':
        typ = expr.type
        if not isinstance(typ, Ty) or typ.name != '->' or len(typ.args) != 2:
            raise DiagramError('flow compilation requires checked functions')
        layout = result_template(typ.args[0], adts, allow_data=allow_data)
        params.extend(result_types(layout))
        names.append((expr.data[0], layout))
        expr = expr.children[0]
    if not names:
        raise DiagramError('flow compilation requires a function')
    res_layout = result_template(expr.type, adts, allow_data=allow_data)
    return tuple(params), result_types(res_layout), expr, tuple(names)


class Compiler:
    def __init__(self, definitions, entry, imports, bindings, direct_entry,
                 adts=None, ctor_lookup=None):
        self.adts = {} if adts is None else adts
        self.ctor_lookup = {} if ctor_lookup is None else ctor_lookup
        self.wrapper = bool(bindings) and not direct_entry
        names = [*(['\0start'] if self.wrapper else []),
                 entry, *(name for name in definitions if name != entry)]
        self.targets = {name: index for index, name in enumerate(names)}
        self.blocks = []
        self.parts = {
            name: function_parts(definition[0], self.adts, allow_data=(name != entry))
            for name, definition in definitions.items()
        }
        for name in names:
            params, result, _, _ = self.parts[entry if name == '\0start' else name]
            self.new_block(params, result)
        self.results = list(self.parts[entry][1])
        self.names = [name for name in names if name != '\0start']
        self.definitions = definitions
        self.entry = entry
        self.bindings = bindings
        self.imports = imports
        self.temporary = 0
        self.current_targets = {}

    def new_block(self, params, result):
        index = len(self.blocks)
        self.blocks.append({'params': list(params), 'results': list(result),
                            'ops': [], 'end': None, 'types': list(params)})
        return index

    def emit(self, block, op, *args, result):
        target = self.blocks[block]
        register = len(target['types'])
        target['ops'].append([op, *args])
        target['types'].append(result)
        return register

    def emit_many(self, block, target, args, results):
        current = self.blocks[block]
        register = len(current['types'])
        current['ops'].append(['call_many', target, args, len(results)])
        current['types'].extend(results)
        return register

    def default_scalar(self, kind, block):
        if kind in LIST_TYPES:
            return self.emit(block, f'list_{LIST_TYPES[kind]}_nil', result=kind)
        if kind == 'Int':
            return self.emit(block, 'const', 0, result='Int')
        if kind == 'Bool':
            return self.emit(block, 'const', False, result='Bool')
        if kind == 'Unit':
            return self.emit(block, 'const', None, result='Unit')
        if kind == 'Text':
            return self.emit(block, 'const', '', result='Text')
        if kind == 'Int64':
            return self.emit(block, 'const_i64', 0, result='Int64')
        if kind == 'Word64':
            return self.emit(block, 'const_w64', 0, result='Word64')
        raise DiagramError(f'unsupported default scalar {kind}')

    def default_shape(self, template, block):
        return map_shape(template, lambda kind: self.default_scalar(kind, block))

    def capture(self, block, env):
        names = tuple(env)
        regs = []
        local = {}
        for name in names:
            value = env[name]
            if type(value) is int:
                local[name] = len(regs)
                regs.append(value)
            else:
                def capture_leaf(register):
                    index = len(regs)
                    regs.append(register)
                    return index
                local[name] = map_shape(value, capture_leaf)
        types = [self.blocks[block]['types'][reg] for reg in regs]
        return names, regs, types, local

    def capture_values(self, env, names):
        regs = []
        def add(register):
            regs.append(register)
            return register
        for name in names:
            value = env[name]
            if type(value) is int:
                regs.append(value)
            else:
                map_shape(value, add)
        return regs

    def local_path(self, name, env):
        parts = name.split('.')
        for count in range(1, len(parts) + 1):
            prefix = '.'.join(parts[:count])
            if prefix not in env:
                continue
            value = env[prefix]
            for label in parts[count:]:
                if type(value) is not tuple or value[0] != 'record' or label not in value[1]:
                    raise DiagramError(f'native flow cannot resolve aggregate field {name}')
                value = value[1][label]
            return value[1] if type(value) is tuple and value[0] == 'leaf' else value
        raise DiagramError(f'flow compilation cannot resolve scalar {name}')

    def op_call(self, expr):
        arguments = []
        while expr.op == 'app':
            fn, arg = expr.children
            arguments.append(arg)
            expr = fn
        if expr.op != 'var':
            raise DiagramError('flow compilation requires direct scalar calls')
        return expr.data, tuple(reversed(arguments))

    def arguments(self, expressions, block, env):
        saved = []
        for expression in expressions:
            block, register, env = self.value(expression, block, env)
            temporary = f'\0flow{self.temporary}'
            self.temporary += 1
            env = {**env, temporary: register}
            saved.append(temporary)
        registers = [env[name] for name in saved]
        return block, registers, {name: value for name, value in env.items() if name not in saved}

    def function_arguments(self, expressions, layouts, block, env):
        saved = []
        for expression, (_, layout) in zip(expressions, layouts):
            block, shape, env = self.aggregate_value(expression, block, env)
            for register in shape_refs(shape, layout):
                temporary = f'\0flow{self.temporary}'
                self.temporary += 1
                env = {**env, temporary: register}
                saved.append(temporary)
        registers = [env[name] for name in saved]
        return block, registers, {name: value for name, value in env.items() if name not in saved}

    def parameter_bindings(self, layouts, env):
        bindings = {}
        index = 0

        def next_register(_):
            nonlocal index
            register = env[f'\0arg{index}']
            index += 1
            return register

        for name, layout in layouts:
            shape = map_shape(layout, next_register)
            bindings[name] = shape[1] if shape[0] == 'leaf' else shape
        return bindings

    def graph_leaves(self, expr, shape):
        if expr.op == 'annotate':
            return self.graph_leaves(expr.children[0], shape)
        if isinstance(shape, Ty) and shape.name == 'Unit' and not shape.args:
            if expr.op != 'lit' or expr.data is not None:
                raise DiagramError('flow graph Unit input requires a literal ()')
            return ()
        if isinstance(shape, Ty) and shape.name == 'Pair' and len(shape.args) == 2:
            if expr.op != 'pair':
                raise DiagramError('flow graph pair input requires a direct pair expression')
            return (self.graph_leaves(expr.children[0], shape.args[0]) +
                    self.graph_leaves(expr.children[1], shape.args[1]))
        scalar_type(shape)
        return (expr,)

    def _build_constructor(self, owner, rank, args, expr_type, block, env):
        template = result_template(expr_type, self.adts)
        if template[0] != 'data' or template[1] != owner:
            raise DiagramError('native flow constructor type mismatch')
        field_templates = template[3][rank]
        if len(args) != len(field_templates):
            raise DiagramError('native flow constructor arity mismatch')
        saved = []
        for arg in args:
            block, shape, env = self.aggregate_value(arg, block, env)
            temporary = f'\0ctor{self.temporary}'
            self.temporary += 1
            env = {**env, temporary: shape}
            saved.append(temporary)
        arg_shapes = tuple(env[tmp] for tmp in saved)
        saved_set = set(saved)
        env = {k: v for k, v in env.items() if k not in saved_set}
        tag_reg = self.emit(block, 'const', rank, result='Int')
        variant_shapes = []
        for idx, v_templates in enumerate(template[3]):
            if idx == rank:
                variant_shapes.append(arg_shapes)
            else:
                variant_shapes.append(tuple(self.default_shape(ft, block) for ft in v_templates))
        return block, ('data', owner, tag_reg, tuple(variant_shapes)), env

    def aggregate_value(self, expr, block, env):
        if expr.op == 'annotate':
            return self.aggregate_value(expr.children[0], block, env)
        if expr.op == 'var':
            if expr.data in self.ctor_lookup and expr.data not in env:
                owner, rank = self.ctor_lookup[expr.data]
                return self._build_constructor(owner, rank, (), expr.type, block, env)
            if expr.data in INT64_CONSTANTS and expr.data not in env:
                reg = self.emit(block, 'const_i64', INT64_CONSTANTS[expr.data], result='Int64')
                return block, ('leaf', reg), env
            if expr.data in WORD64_CONSTANTS and expr.data not in env:
                reg = self.emit(block, 'const_w64', WORD64_CONSTANTS[expr.data], result='Word64')
                return block, ('leaf', reg), env
            value = self.local_path(expr.data, env)
            return block, ('leaf', value) if type(value) is int else value, env
        if expr.op == 'field':
            block, shape, env = self.aggregate_value(expr.children[0], block, env)
            if shape[0] != 'record' or expr.data not in shape[1]:
                raise DiagramError('native flow aggregate field is unavailable')
            return block, shape[1][expr.data], env
        if expr.op == 'app':
            name, args = self.op_call(expr)
            if name in self.ctor_lookup and name not in env:
                owner, rank = self.ctor_lookup[name]
                return self._build_constructor(owner, rank, args, expr.type, block, env)
            if name in ('fst', 'snd') and len(args) == 1:
                block, shape, env = self.aggregate_value(args[0], block, env)
                if shape[0] != 'pair':
                    raise DiagramError('native flow projection requires a pair')
                return block, shape[1 if name == 'fst' else 2], env
        if expr.op == 'pair':
            block, left, env = self.aggregate_value(expr.children[0], block, env)
            temporary = f'\0aggregate{self.temporary}'
            self.temporary += 1
            block, right, env = self.aggregate_value(expr.children[1], block,
                                                      {**env, temporary: left})
            left = env[temporary]
            return block, ('pair', left, right), {key: value for key, value in env.items()
                                                  if key != temporary}
        if expr.op == 'record':
            saved = []
            for name, child in zip(expr.data, expr.children):
                block, value, env = self.aggregate_value(child, block, env)
                temporary = f'\0aggregate{self.temporary}'
                self.temporary += 1
                env = {**env, temporary: value}
                saved.append((name, temporary))
            fields = {name: env[temporary] for name, temporary in saved}
            temporary_names = {temporary for _, temporary in saved}
            return block, ('record', fields), {key: value for key, value in env.items()
                                               if key not in temporary_names}
        if expr.op == 'let' and not expr.data[1]:
            name = expr.data[0]
            rhs = expr.children[0]
            if aggregate_type(rhs.type, self.adts):
                block, value, env = self.aggregate_value(rhs, block, env)
            else:
                block, value, env = self.value(rhs, block, env)
            inner = dict(env)
            saved = None
            if name in inner:
                saved = f'\0saved{self.temporary}'
                self.temporary += 1
                inner[saved] = inner[name]
            inner[name] = value
            block, shape, inner = self.aggregate_value(expr.children[1], block, inner)
            result = {key: val for key, val in inner.items() if key != name}
            if saved is not None:
                result[name] = result.pop(saved)
            return block, shape, result
        if expr.op == 'let_pattern':
            block, value, env = self.aggregate_value(expr.children[0], block, env)
            bindings = {}
            self.aggregate_bindings(expr.data, value, bindings)
            inner = dict(env)
            saved = {}
            for name in bindings:
                if name in inner:
                    temporary = f'\0saved{self.temporary}'
                    self.temporary += 1
                    inner[temporary] = inner[name]
                    saved[name] = temporary
            inner.update(bindings)
            block, shape, inner = self.aggregate_value(expr.children[1], block, inner)
            result = {key: val for key, val in inner.items() if key not in bindings}
            for name, temporary in saved.items():
                result[name] = result.pop(temporary)
            return block, shape, result
        if expr.op == 'if' and aggregate_type(expr.type, self.adts):
            block, condition, env = self.value(expr.children[0], block, env)
            names, regs, types, base_local = self.capture(block, env)
            then_block = self.new_block(types, self.current_result)
            else_block = self.new_block(types, self.current_result)
            self.blocks[block]['end'] = ['branch', condition, then_block, regs,
                                         else_block, regs]
            outcomes = [self.aggregate_value(arm, target, dict(base_local))
                        for target, arm in ((then_block, expr.children[1]),
                                            (else_block, expr.children[2]))]
            return self.join_aggregate(outcomes, names, types, base_local)
        if expr.op == 'match' and aggregate_type(expr.type, self.adts):
            return self.match(expr, block, env, tail=False, aggregate=True)
        if expr.op == 'app' and aggregate_type(expr.type, self.adts):
            name, args = self.op_call(expr)
            function = self.current_targets.get(name)
            if function is None:
                raise DiagramError('native flow aggregate call requires a direct compiled function')
            layouts = self.parts[function][3]
            if len(args) != len(layouts):
                raise DiagramError(f'flow call to {name} has wrong arity')
            block, regs, env = self.function_arguments(args, layouts, block, env)
            layout = result_template(expr.type, self.adts)
            results = result_types(layout)
            start = self.emit_many(block, self.targets[function], regs, results)
            index = 0

            def next_register(_):
                nonlocal index
                register = start + index
                index += 1
                return register

            return block, map_shape(layout, next_register), env
        try:
            scalar_type(expr.type)
        except DiagramError as error:
            raise DiagramError('native flow aggregate requires scalar fields') from error
        block, register, env = self.value(expr, block, env)
        return block, ('leaf', register), env

    def aggregate_bindings(self, pattern, shape, bindings):
        tag = pattern[0]
        if tag == 'bind':
            bindings[pattern[1]] = shape[1] if shape[0] == 'leaf' else shape
        elif tag == 'wild':
            return
        elif tag == 'pair' and shape[0] == 'pair':
            self.aggregate_bindings(pattern[1], shape[1], bindings)
            self.aggregate_bindings(pattern[2], shape[2], bindings)
        elif tag == 'record' and shape[0] == 'record':
            fields = shape[1]
            requested = {name for name, _ in pattern[1]}
            if not requested <= fields.keys() or (not pattern[2] and requested != fields.keys()):
                raise DiagramError('native flow record binding shape mismatch')
            for name, subpattern in pattern[1]:
                self.aggregate_bindings(subpattern, fields[name], bindings)
        else:
            raise DiagramError('native flow structural binding shape mismatch')

    def join_aggregate(self, outcomes, names, types, base_local):
        template = outcomes[0][1]
        res_types = [self.blocks[outcomes[0][0]]['types'][ref]
                     for ref in shape_refs(template)]
        for finished, shape, _ in outcomes[1:]:
            refs = shape_refs(shape, template)
            if [self.blocks[finished]['types'][ref] for ref in refs] != res_types:
                raise DiagramError('native flow aggregate branch type mismatch')
        join = self.new_block([*types, *res_types], self.current_result)
        for finished, shape, arm_env in outcomes:
            self.blocks[finished]['end'] = ['jump', join,
                [*self.capture_values(arm_env, names), *shape_refs(shape, template)]]
        positions = iter(range(len(types), len(types) + len(res_types)))
        return join, map_shape(template, lambda _: next(positions)), base_local

    # --- Structural Eq, Ord, and compare lowering ---

    def _result_type_for(self, kind):
        return 'Int' if kind == 'cmp' else 'Bool'

    def _equal_const(self, kind, block):
        if kind == 'cmp':
            return self.emit(block, 'const', 0, result='Int')
        return self.emit(block, 'const', kind in ('eq', 'le', 'ge'), result='Bool')

    def _compare_bool(self, kind, left, right, block, env):
        names, regs, types, base_local = self.capture(block, env)
        res_type = self._result_type_for(kind)
        then_block = self.new_block([*types, 'Bool'], self.current_result)
        else_block = self.new_block([*types, 'Bool'], self.current_result)
        join_block = self.new_block([*types, res_type], self.current_result)
        self.blocks[block]['end'] = [
            'branch', left, then_block, [*regs, right], else_block, [*regs, right]
        ]
        r_idx = len(types)
        base_refs = list(range(len(types)))
        if kind == 'cmp':
            # left == True -> if right then 0 else 1; left == False -> if right then -1 else 0
            tt = self.new_block(types, self.current_result)
            tf = self.new_block(types, self.current_result)
            ft = self.new_block(types, self.current_result)
            ff = self.new_block(types, self.current_result)
            self.blocks[then_block]['end'] = ['branch', r_idx, tt, base_refs, tf, base_refs]
            self.blocks[else_block]['end'] = ['branch', r_idx, ft, base_refs, ff, base_refs]
            for blk, val in ((tt, 0), (tf, 1), (ft, -1), (ff, 0)):
                c = self.emit(blk, 'const', val, result='Int')
                self.blocks[blk]['end'] = ['jump', join_block, [*base_refs, c]]
            return join_block, len(types), base_local
        if kind == 'eq':
            then_res = r_idx
            else_res = self.emit(else_block, 'not', r_idx, result='Bool')
        elif kind == 'lt':
            then_res = self.emit(then_block, 'const', False, result='Bool')
            else_res = r_idx
        elif kind == 'le':
            then_res = r_idx
            else_res = self.emit(else_block, 'const', True, result='Bool')
        elif kind == 'gt':
            then_res = self.emit(then_block, 'not', r_idx, result='Bool')
            else_res = self.emit(else_block, 'const', False, result='Bool')
        elif kind == 'ge':
            then_res = self.emit(then_block, 'const', True, result='Bool')
            else_res = self.emit(else_block, 'not', r_idx, result='Bool')
        else:
            raise AssertionError(kind)
        self.blocks[then_block]['end'] = ['jump', join_block, [*base_refs, then_res]]
        self.blocks[else_block]['end'] = ['jump', join_block, [*base_refs, else_res]]
        return join_block, len(types), base_local

    def _compare_scalar(self, kind, left, right, typ, block, env):
        if typ in LIST_TYPES:
            cmp = self.emit(block, f'list_{LIST_TYPES[typ]}_compare', left, right, result='Int')
            if kind == 'cmp':
                return block, cmp, env
            zero = self.emit(block, 'const', 0, result='Int')
            return self._compare_scalar(kind, cmp, zero, 'Int', block, env)
        if typ == 'Unit':
            return block, self._equal_const(kind, block), env
        if typ == 'Bool':
            return self._compare_bool(kind, left, right, block, env)
        if kind == 'cmp':
            eq_block, eq_reg, env = self._compare_scalar('eq', left, right, typ, block, env)
            names, regs, types, base_local = self.capture(eq_block, env)
            eq_arm = self.new_block(types, self.current_result)
            neq_arm = self.new_block([*types, typ, typ], self.current_result)
            join = self.new_block([*types, 'Int'], self.current_result)
            # Re-read left/right if eq_block changed (only for Bool, already handled above).
            self.blocks[eq_block]['end'] = [
                'branch', eq_reg, eq_arm, regs, neq_arm, [*regs, left, right]
            ]
            zero = self.emit(eq_arm, 'const', 0, result='Int')
            self.blocks[eq_arm]['end'] = ['jump', join, [*range(len(types)), zero]]
            l_idx, r_idx = len(types), len(types) + 1
            neq_block, lt_reg, neq_env = self._compare_scalar('lt', l_idx, r_idx, typ, neq_arm, dict(base_local))
            lt_arm = self.new_block(types, self.current_result)
            gt_arm = self.new_block(types, self.current_result)
            neq_regs = self.capture_values(neq_env, names)
            self.blocks[neq_block]['end'] = ['branch', lt_reg, lt_arm, neq_regs, gt_arm, neq_regs]
            neg_one = self.emit(lt_arm, 'const', -1, result='Int')
            pos_one = self.emit(gt_arm, 'const', 1, result='Int')
            self.blocks[lt_arm]['end'] = ['jump', join, [*range(len(types)), neg_one]]
            self.blocks[gt_arm]['end'] = ['jump', join, [*range(len(types)), pos_one]]
            return join, len(types), base_local
        if typ == 'Int':
            op = {'eq': 'eq_int', 'lt': 'lt_int', 'le': 'le_int',
                  'gt': 'gt_int', 'ge': 'ge_int'}[kind]
            return block, self.emit(block, op, left, right, result='Bool'), env
        if typ == 'Int64':
            op = {'eq': 'i64_eq', 'lt': 'i64_lt', 'le': 'i64_le',
                  'gt': 'i64_gt', 'ge': 'i64_ge'}[kind]
            return block, self.emit(block, op, left, right, result='Bool'), env
        if typ == 'Word64':
            op = {'eq': 'w64_eq', 'lt': 'w64_lt', 'le': 'w64_le',
                  'gt': 'w64_gt', 'ge': 'w64_ge'}[kind]
            return block, self.emit(block, op, left, right, result='Bool'), env
        if typ == 'Text':
            if kind == 'eq':
                return block, self.emit(block, 'eq_text', left, right, result='Bool'), env
            if kind == 'lt':
                return block, self.emit(block, 'lt_text', left, right, result='Bool'), env
            if kind == 'gt':
                return block, self.emit(block, 'lt_text', right, left, result='Bool'), env
            if kind == 'le':
                inv = self.emit(block, 'lt_text', right, left, result='Bool')
                return block, self.emit(block, 'not', inv, result='Bool'), env
            if kind == 'ge':
                inv = self.emit(block, 'lt_text', left, right, result='Bool')
                return block, self.emit(block, 'not', inv, result='Bool'), env
        raise DiagramError(f'flow compilation cannot compare scalar type {typ}')

    def _compare_sequence(self, kind, left_items, right_items, templates, block, env):
        """Compare a sequence of (shape, shape, template) entries lexicographically."""
        if not templates:
            return block, self._equal_const(kind, block), env
        if len(templates) == 1:
            return self._compare_shapes(kind, left_items[0], right_items[0], templates[0], block, env)
        outer_names, _, outer_types, outer_local = self.capture(block, env)
        res_type = self._result_type_for(kind)
        join_block = self.new_block([*outer_types, res_type], self.current_result)
        work_env = dict(env)
        l_tmps, r_tmps = [], []
        for l_item, r_item in zip(left_items, right_items):
            lt = f'\0cmpl{self.temporary}'; self.temporary += 1
            rt = f'\0cmpr{self.temporary}'; self.temporary += 1
            work_env[lt] = l_item
            work_env[rt] = r_item
            l_tmps.append(lt)
            r_tmps.append(rt)
        for i, tmpl in enumerate(templates):
            l_shape, r_shape = work_env[l_tmps[i]], work_env[r_tmps[i]]
            if i == len(templates) - 1:
                block, res, work_env = self._compare_shapes(kind, l_shape, r_shape, tmpl, block, work_env)
                self.blocks[block]['end'] = [
                    'jump', join_block, [*self.capture_values(work_env, outer_names), res]
                ]
            else:
                block, eq_reg, work_env = self._compare_shapes('eq', l_shape, r_shape, tmpl, block, work_env)
                _, w_regs, w_types, w_local = self.capture(block, work_env)
                next_block = self.new_block(w_types, self.current_result)
                diff_block = self.new_block(w_types, self.current_result)
                self.blocks[block]['end'] = ['branch', eq_reg, next_block, w_regs, diff_block, w_regs]
                if kind == 'eq':
                    res = self.emit(diff_block, 'const', False, result='Bool')
                    diff_env = w_local
                else:
                    diff_kind = 'cmp' if kind == 'cmp' else ('lt' if kind in ('lt', 'le') else 'gt')
                    diff_block, res, diff_env = self._compare_shapes(
                        diff_kind, w_local[l_tmps[i]], w_local[r_tmps[i]], tmpl, diff_block, dict(w_local)
                    )
                self.blocks[diff_block]['end'] = [
                    'jump', join_block, [*self.capture_values(diff_env, outer_names), res]
                ]
                block, work_env = next_block, dict(w_local)
        return join_block, len(outer_types), outer_local

    def _compare_shapes(self, kind, left_shape, right_shape, template, block, env):
        tag = template[0]
        if tag == 'leaf':
            return self._compare_scalar(kind, left_shape[1], right_shape[1], template[1], block, env)
        if tag == 'pair':
            return self._compare_sequence(
                kind,
                (left_shape[1], left_shape[2]),
                (right_shape[1], right_shape[2]),
                (template[1], template[2]),
                block, env,
            )
        if tag == 'record':
            keys = tuple(template[1].keys())
            return self._compare_sequence(
                kind,
                tuple(left_shape[1][k] for k in keys),
                tuple(right_shape[1][k] for k in keys),
                tuple(template[1][k] for k in keys),
                block, env,
            )
        if tag == 'data':
            variants = template[3]
            tag_l, tag_r = left_shape[2], right_shape[2]
            if all(len(v) == 0 for v in variants):
                return self._compare_scalar(kind, tag_l, tag_r, 'Int', block, env)
            outer_names, _, outer_types, outer_local = self.capture(block, env)
            res_type = self._result_type_for(kind)
            join_block = self.new_block([*outer_types, res_type], self.current_result)
            tmp_l = f'\0dcl{self.temporary}'; self.temporary += 1
            tmp_r = f'\0dcr{self.temporary}'; self.temporary += 1
            work_env = {**env, tmp_l: left_shape, tmp_r: right_shape}
            eq_tag = self.emit(block, 'eq_int', tag_l, tag_r, result='Bool')
            _, w_regs, w_types, w_local = self.capture(block, work_env)
            same_block = self.new_block(w_types, self.current_result)
            diff_block = self.new_block(w_types, self.current_result)
            self.blocks[block]['end'] = ['branch', eq_tag, same_block, w_regs, diff_block, w_regs]
            if kind == 'eq':
                diff_res = self.emit(diff_block, 'const', False, result='Bool')
                diff_env = w_local
            else:
                diff_kind = 'cmp' if kind == 'cmp' else ('lt' if kind in ('lt', 'le') else 'gt')
                diff_block, diff_res, diff_env = self._compare_scalar(
                    diff_kind, w_local[tmp_l][2], w_local[tmp_r][2], 'Int', diff_block, dict(w_local)
                )
            self.blocks[diff_block]['end'] = [
                'jump', join_block, [*self.capture_values(diff_env, outer_names), diff_res]
            ]
            # Same tag: dispatch on constructor rank to compare only active variant's fields.
            cur_block, cur_env = same_block, dict(w_local)
            for rank, v_templates in enumerate(variants):
                is_last = rank == len(variants) - 1
                _, c_regs, c_types, c_local = self.capture(cur_block, cur_env)
                arm_block = self.new_block(c_types, self.current_result)
                if is_last:
                    self.blocks[cur_block]['end'] = ['jump', arm_block, c_regs]
                else:
                    next_block = self.new_block(c_types, self.current_result)
                    r_const = self.emit(cur_block, 'const', rank, result='Int')
                    is_rank = self.emit(cur_block, 'eq_int', cur_env[tmp_l][2], r_const, result='Bool')
                    self.blocks[cur_block]['end'] = ['branch', is_rank, arm_block, c_regs, next_block, c_regs]
                arm_block, arm_res, arm_env = self._compare_sequence(
                    kind,
                    c_local[tmp_l][3][rank],
                    c_local[tmp_r][3][rank],
                    v_templates,
                    arm_block,
                    dict(c_local),
                )
                self.blocks[arm_block]['end'] = [
                    'jump', join_block, [*self.capture_values(arm_env, outer_names), arm_res]
                ]
                if not is_last:
                    cur_block, cur_env = next_block, dict(c_local)
            return join_block, len(outer_types), outer_local
        raise DiagramError('native flow cannot compare unsupported value layout')

    def compare_values(self, kind, left_expr, right_expr, block, env):
        operand_type = left_expr.type
        if aggregate_type(operand_type, self.adts):
            template = result_template(operand_type, self.adts)
            block, left_shape, env = self.aggregate_value(left_expr, block, env)
            tmp_left = f'\0cmp_left{self.temporary}'
            self.temporary += 1
            block, right_shape, env = self.aggregate_value(
                right_expr, block, {**env, tmp_left: left_shape}
            )
            left_shape = env[tmp_left]
            env = {k: v for k, v in env.items() if k != tmp_left}
            return self._compare_shapes(kind, left_shape, right_shape, template, block, env)
        try:
            typ = scalar_type(operand_type)
        except DiagramError as error:
            label = 'compare' if kind == 'cmp' else CLASS_COMPARISONS[kind]
            raise DiagramError(f'native flow compilation does not support {label} on {pretty(operand_type)}') from error
        block, regs, env = self.arguments((left_expr, right_expr), block, env)
        return self._compare_scalar(kind, regs[0], regs[1], typ, block, env)

    # --- Pattern matching (scalar fast path + general aggregate/ADT path) ---

    def _test_pattern(self, pattern, shape, typ, block, env, fail_block, fail_names, bindings):
        tag = pattern[0]
        if tag == 'wild':
            return block, env
        if tag == 'bind':
            bindings[pattern[1]] = shape[1] if shape[0] == 'leaf' else shape
            return block, env
        if tag == 'list':
            kind = scalar_type(typ)
            prefix = f'list_{LIST_TYPES[kind]}_'
            tmp = f'\0list{self.temporary}'
            self.temporary += 1
            work = {**env, tmp: shape[1]}
            while True:
                case = _list_case(pattern)
                if case[0] in ('wild', 'bind'):
                    break
                empty = self.emit(block, prefix+'empty', work[tmp], result='Bool')
                _, regs, types, local = self.capture(block, work)
                ok = self.new_block(types, self.current_result)
                yes, no = [ok, regs], [fail_block, self.capture_values(work, fail_names)]
                if case[0] == 'cons':
                    yes, no = no, yes
                self.blocks[block]['end'] = ['branch', empty, *yes, *no]
                block, work = ok, local
                if case[0] == 'nil':
                    break
                if case[1][0] not in ('bind', 'wild'):
                    head = self.emit(block, prefix+'head', work[tmp], result=LIST_TYPES[kind])
                    block, work = self._test_pattern(case[1], ('leaf', head), typ.args[0],
                                                     block, work, fail_block, fail_names, bindings)
                work[tmp] = self.emit(block, prefix+'tail', work[tmp], result=kind)
                pattern = case[2]
            return block, {k: v for k, v in work.items() if k != tmp}
        if tag == 'lit':
            if isinstance(typ, Ty) and typ.name == 'Unit':
                return block, env
            kind = scalar_type(typ)
            if kind == 'Bool':
                _, regs, types, base_local = self.capture(block, env)
                ok_block = self.new_block(types, self.current_result)
                fail_regs = self.capture_values(env, fail_names)
                if pattern[1] is True:
                    self.blocks[block]['end'] = ['branch', shape[1], ok_block, regs, fail_block, fail_regs]
                else:
                    self.blocks[block]['end'] = ['branch', shape[1], fail_block, fail_regs, ok_block, regs]
                return ok_block, base_local
            lit = self.emit(block, 'const', pattern[1], result=kind)
            eq_op = 'eq_text' if kind == 'Text' else 'eq_int'
            cond = self.emit(block, eq_op, shape[1], lit, result='Bool')
            _, regs, types, base_local = self.capture(block, env)
            ok_block = self.new_block(types, self.current_result)
            fail_regs = self.capture_values(env, fail_names)
            self.blocks[block]['end'] = ['branch', cond, ok_block, regs, fail_block, fail_regs]
            return ok_block, base_local
        if tag == 'pair':
            tmp = f'\0pat{self.temporary}'; self.temporary += 1
            work_env = {**env, tmp: shape}
            block, work_env = self._test_pattern(
                pattern[1], work_env[tmp][1], typ.args[0], block, work_env, fail_block, fail_names, bindings
            )
            block, work_env = self._test_pattern(
                pattern[2], work_env[tmp][2], typ.args[1], block, work_env, fail_block, fail_names, bindings
            )
            return block, {k: v for k, v in work_env.items() if k != tmp}
        if tag == 'record':
            field_types = dict(typ.fields)
            tmp = f'\0pat{self.temporary}'; self.temporary += 1
            work_env = {**env, tmp: shape}
            for key, subp in pattern[1]:
                block, work_env = self._test_pattern(
                    subp, work_env[tmp][1][key], field_types[key], block, work_env, fail_block, fail_names, bindings
                )
            return block, {k: v for k, v in work_env.items() if k != tmp}
        if tag == 'ctor':
            if pattern[1] not in self.ctor_lookup:
                raise DiagramError(f'native flow unknown constructor pattern {pattern[1]}')
            owner, rank = self.ctor_lookup[pattern[1]]
            if shape[0] != 'data' or shape[1] != owner:
                raise DiagramError('native flow constructor pattern shape mismatch')
            tmp = f'\0pat{self.temporary}'; self.temporary += 1
            work_env = {**env, tmp: shape}
            rank_reg = self.emit(block, 'const', rank, result='Int')
            cond = self.emit(block, 'eq_int', work_env[tmp][2], rank_reg, result='Bool')
            _, regs, types, base_local = self.capture(block, work_env)
            ok_block = self.new_block(types, self.current_result)
            fail_regs = self.capture_values(work_env, fail_names)
            self.blocks[block]['end'] = ['branch', cond, ok_block, regs, fail_block, fail_regs]
            block, work_env = ok_block, base_local
            _r, _l, param_ids, field_types = self.adts[owner][rank]
            mapping = dict(zip(param_ids, typ.args))
            for idx, (subp, ft) in enumerate(zip(pattern[2], field_types)):
                inst_ft = _substitute_type(ft, mapping)
                # Refresh bound names stored in bindings across branches via env capture.
                block, work_env = self._test_pattern(
                    subp, work_env[tmp][3][rank][idx], inst_ft, block, work_env, fail_block, fail_names, bindings
                )
            return block, {k: v for k, v in work_env.items() if k != tmp}
        raise DiagramError(f'native flow does not support pattern {tag}')

    def _extract_bindings(self, pattern, shape, bindings, block):
        tag = pattern[0]
        if tag == 'wild' or tag == 'lit':
            return
        if tag == 'bind':
            bindings[pattern[1]] = shape[1] if shape[0] == 'leaf' else shape
            return
        if tag == 'list':
            cursor = shape[1]
            kind = self.blocks[block]['types'][cursor]
            prefix = f'list_{LIST_TYPES[kind]}_'
            while True:
                case = _list_case(pattern)
                if case[0] != 'cons':
                    if case[0] == 'bind':
                        bindings[case[1]] = cursor
                    return
                if case[1][0] == 'bind':
                    bindings[case[1][1]] = self.emit(block, prefix+'head', cursor,
                                                       result=LIST_TYPES[kind])
                cursor = self.emit(block, prefix+'tail', cursor, result=kind)
                pattern = case[2]
        if tag == 'pair':
            self._extract_bindings(pattern[1], shape[1], bindings, block)
            self._extract_bindings(pattern[2], shape[2], bindings, block)
            return
        if tag == 'record':
            for key, subp in pattern[1]:
                self._extract_bindings(subp, shape[1][key], bindings, block)
            return
        if tag == 'ctor':
            _, rank = self.ctor_lookup[pattern[1]]
            for subp, field_shape in zip(pattern[2], shape[3][rank]):
                self._extract_bindings(subp, field_shape, bindings, block)
            return
        raise DiagramError(f'native flow does not support pattern {tag}')

    def _match_general(self, expr, block, env, *, tail, aggregate):
        subject, *arms = expr.children
        patterns = expr.data
        if not _is_exhaustive(patterns, subject.type, self.adts, self.ctor_lookup):
            raise DiagramError('flow match must be exhaustive')
        block, subj_shape, env = self.aggregate_value(subject, block, env)
        outer_names, _, outer_types, outer_local = self.capture(block, env)
        temporary = f'\0match{self.temporary}'
        self.temporary += 1
        env = {**env, temporary: subj_shape}
        join = None if tail or aggregate else self.new_block(
            [*outer_types, scalar_type(expr.type)], self.current_result
        )
        outcomes = []
        for index, (pattern, arm) in enumerate(zip(patterns, arms)):
            names, regs, types, base_local = self.capture(block, env)
            is_last = index == len(patterns) - 1
            unconditional = _is_irrefutable(pattern, subject.type, self.adts) or is_last
            if unconditional:
                target = self.new_block(types, self.current_result)
                self.blocks[block]['end'] = ['jump', target, regs]
                arm_block, arm_env = target, dict(base_local)
                fallback = None
            else:
                fallback = self.new_block(types, self.current_result)
                dummy = {}
                arm_block, arm_env = self._test_pattern(
                    pattern, env[temporary], subject.type, block, env, fallback, names, dummy
                )
            bindings = {}
            self._extract_bindings(pattern, arm_env[temporary], bindings, arm_block)
            local = dict(arm_env)
            saved = {}
            for bname in bindings:
                if bname in local:
                    s_tmp = f'\0saved{self.temporary}'; self.temporary += 1
                    local[s_tmp] = local[bname]
                    saved[bname] = s_tmp
            local.update(bindings)
            if tail:
                self.tail(arm, arm_block, local)
            else:
                if aggregate:
                    finished, value, local = self.aggregate_value(arm, arm_block, local)
                else:
                    finished, value, local = self.value(arm, arm_block, local)
                original = dict(local)
                for bname, s_tmp in saved.items():
                    original[bname] = local[s_tmp]
                if aggregate:
                    outcomes.append((finished, value, original))
                else:
                    arguments = self.capture_values(original, outer_names)
                    self.blocks[finished]['end'] = ['jump', join, [*arguments, value]]
            if unconditional:
                break
            block, env = fallback, dict(base_local)
        if tail:
            return None
        if aggregate:
            return self.join_aggregate(outcomes, outer_names, outer_types, outer_local)
        return join, len(outer_types), outer_local

    def match(self, expr, block, env, *, tail, aggregate=False):
        subject, *arms = expr.children
        if (aggregate_type(subject.type, self.adts) or
                isinstance(subject.type, Ty) and subject.type.name == '#list'):
            return self._match_general(expr, block, env, tail=tail, aggregate=aggregate)
        kind = scalar_type(subject.type)
        patterns = expr.data
        accepted = {'Int': (int,), 'Bool': (bool,), 'Unit': (type(None),),
                    'Text': (str,), 'Int64': (), 'Word64': ()}
        if kind not in accepted:
            raise DiagramError('flow match requires Int, Bool, Unit, Text, Int64 or Word64 input')
        covered = set()
        total = False
        for index, pattern in enumerate(patterns):
            tag = pattern[0]
            if tag in ('wild', 'bind') or (tag == 'lit' and kind == 'Unit'):
                total = True
            elif tag == 'lit' and type(pattern[1]) in accepted[kind]:
                covered.add(pattern[1])
            else:
                raise DiagramError('flow match supports scalar literals and catch-all bindings')
            if total and index != len(patterns) - 1:
                raise DiagramError('flow match has cases after a catch-all')
        if not total and not (kind == 'Bool' and covered == {True, False}):
            raise DiagramError('flow match needs a catch-all or exhaustive Boolean cases')

        block, register, env = self.value(subject, block, env)
        outer_names, _, outer_types, outer_local = self.capture(block, env)
        temporary = f'\0match{self.temporary}'
        self.temporary += 1
        env = {**env, temporary: register}
        join = None if tail or aggregate else self.new_block(
            [*outer_types, scalar_type(expr.type)], self.current_result)
        outcomes = []

        for index, (pattern, arm) in enumerate(zip(patterns, arms)):
            names, regs, types, base_local = self.capture(block, env)
            target = self.new_block(types, self.current_result)
            is_last = index == len(patterns) - 1
            unconditional = pattern[0] in ('wild', 'bind') or kind == 'Unit' or is_last
            if unconditional:
                self.blocks[block]['end'] = ['jump', target, regs]
            else:
                fallback = self.new_block(types, self.current_result)
                if kind == 'Bool':
                    condition = env[temporary]
                    if pattern[1] is True:
                        self.blocks[block]['end'] = ['branch', condition, target, regs, fallback, regs]
                    else:
                        self.blocks[block]['end'] = ['branch', condition, fallback, regs, target, regs]
                else:
                    literal = self.emit(block, 'const', pattern[1], result=kind)
                    equality = 'eq_text' if kind == 'Text' else 'eq_int'
                    condition = self.emit(block, equality, env[temporary], literal, result='Bool')
                    self.blocks[block]['end'] = ['branch', condition, target, regs, fallback, regs]
            local = dict(base_local)
            bound = pattern[1] if pattern[0] == 'bind' else None
            saved = None
            if bound is not None:
                if bound in local:
                    saved = f'\0saved{self.temporary}'
                    self.temporary += 1
                    local[saved] = local[bound]
                local[bound] = local[temporary]
            if tail:
                self.tail(arm, target, local)
            else:
                if aggregate:
                    finished, value, local = self.aggregate_value(arm, target, local)
                else:
                    finished, value, local = self.value(arm, target, local)
                original = dict(local)
                if saved is not None:
                    original[bound] = local[saved]
                if aggregate:
                    outcomes.append((finished, value, original))
                else:
                    arguments = self.capture_values(original, outer_names)
                    self.blocks[finished]['end'] = ['jump', join, [*arguments, value]]
            if not unconditional:
                block, env = fallback, base_local

        if tail:
            return None
        if aggregate:
            return self.join_aggregate(outcomes, outer_names, outer_types, outer_local)
        return join, len(outer_types), outer_local

    def value(self, expr, block, env):
        op = expr.op
        if op == 'list':
            kind = scalar_type(expr.type)
            prefix = f'list_{LIST_TYPES[kind]}_'
            # Evaluate elements and the optional tail from left to right,
            # then build immutable cells from the tail back to the head.
            block, refs, env = self.arguments(expr.children, block, env)
            tail = refs.pop() if expr.data[1] else self.emit(block, prefix+'nil', result=kind)
            for head in reversed(refs):
                tail = self.emit(block, prefix+'cons', head, tail, result=kind)
            return block, tail, env
        if op == 'match':
            return self.match(expr, block, env, tail=False)
        if op == 'lit':
            reg = self.emit(block, 'const', expr.data, result=scalar_type(expr.type))
            return block, reg, env
        if op == 'var':
            if expr.data in INT64_CONSTANTS and expr.data not in env:
                reg = self.emit(block, 'const_i64', INT64_CONSTANTS[expr.data], result='Int64')
                return block, reg, env
            if expr.data in WORD64_CONSTANTS and expr.data not in env:
                reg = self.emit(block, 'const_w64', WORD64_CONSTANTS[expr.data], result='Word64')
                return block, reg, env
            value = self.local_path(expr.data, env)
            if type(value) is not int:
                raise DiagramError('native flow aggregate must be destructured or projected')
            return block, value, env
        if op == 'annotate':
            return self.value(expr.children[0], block, env)
        if op == 'field':
            block, shape, env = self.aggregate_value(expr, block, env)
            if shape[0] != 'leaf':
                raise DiagramError('native flow aggregate field must be projected to a scalar')
            return block, shape[1], env
        if op == 'let':
            name, recursive = expr.data
            if recursive:
                raise DiagramError('nested recursive functions require top-level definitions')
            if aggregate_type(expr.children[0].type, self.adts):
                block, reg, env = self.aggregate_value(expr.children[0], block, env)
            else:
                block, reg, env = self.value(expr.children[0], block, env)
            inner = dict(env)
            saved = None
            if name in env:
                saved = f'\0saved{self.temporary}'
                self.temporary += 1
                inner[saved] = env[name]
            inner[name] = reg
            block, value, inner = self.value(expr.children[1], block, inner)
            result = {key: val for key, val in inner.items() if key != name}
            if saved is not None:
                result[name] = result.pop(saved)
            return block, value, result
        if op == 'let_pattern':
            pattern = expr.data
            block, shape, env = self.aggregate_value(expr.children[0], block, env)
            bindings = {}
            self.aggregate_bindings(pattern, shape, bindings)
            inner = dict(env)
            saved = {}
            for name in bindings:
                if name in inner:
                    temporary = f'\0saved{self.temporary}'
                    self.temporary += 1
                    inner[temporary] = inner[name]
                    saved[name] = temporary
            inner.update(bindings)
            block, value, inner = self.value(expr.children[1], block, inner)
            result = {key: reg for key, reg in inner.items() if key not in bindings}
            for name, temporary in saved.items():
                result[name] = result.pop(temporary)
            return block, value, result
        if op == 'if':
            block, condition, env = self.value(expr.children[0], block, env)
            names, regs, types, base_local = self.capture(block, env)
            result_type = scalar_type(expr.type)
            then_block = self.new_block(types, self.current_result)
            else_block = self.new_block(types, self.current_result)
            join_block = self.new_block([*types, result_type], self.current_result)
            self.blocks[block]['end'] = ['branch', condition, then_block, regs, else_block, regs]
            for target, arm in ((then_block, expr.children[1]), (else_block, expr.children[2])):
                arm_env = dict(base_local)
                finished, value, arm_env = self.value(arm, target, arm_env)
                self.blocks[finished]['end'] = ['jump', join_block,
                    [*self.capture_values(arm_env, names), value]]
            return join_block, len(types), base_local
        if op == 'app':
            name, args = self.op_call(expr)
            if name == 'run' and len(args) == 2 and args[0].op == 'var':
                imported = self.imports.get(args[0].data)
                if isinstance(imported, Morphism):
                    leaves = self.graph_leaves(args[1], imported.source)
                    block, regs, env = self.arguments(leaves, block, env)

                    def emit(operation, *operands):
                        result_type = (VALUE_TYPES[type(operands[0])] if operation == 'const'
                                       else OPS[operation][1])
                        return self.emit(block, operation, *operands, result=result_type)

                    outputs = inline_graph(imported.graph, regs, emit)
                    if not outputs:
                        return block, self.emit(block, 'const', None, result='Unit'), env
                    if len(outputs) != 1:
                        raise DiagramError('flow graph call requires one scalar result or Unit')
                    return block, outputs[0], env
            function = self.current_targets.get(name)
            if function is not None:
                layouts = self.parts[function][3]
                if len(args) != len(layouts):
                    raise DiagramError(f'flow call to {name} has wrong arity')
                block, regs, env = self.function_arguments(args, layouts, block, env)
                reg = self.emit(block, 'call', self.targets[function], regs, result=scalar_type(expr.type))
                return block, reg, env
            if name in ('fst', 'snd') and len(args) == 1:
                block, selected, env = self.aggregate_value(expr, block, env)
                if selected[0] != 'leaf':
                    raise DiagramError('native flow projection requires a scalar field')
                return block, selected[1], env
            if name == 'compare' and name not in env and len(args) == 2:
                return self.compare_values('cmp', args[0], args[1], block, env)
            primitive = name.removeprefix('#operator:')
            if primitive in CLASS_COMPARISONS and name.startswith('#operator:') and len(args) == 2:
                return self.compare_values(primitive, args[0], args[1], block, env)
            if name in FIXED_WIDTH_OPS and name.split('.')[0] not in env:
                op_name = FIXED_WIDTH_OPS[name]
                block, regs, env = self.arguments(args, block, env)
                reg = self.emit(block, op_name, *regs, result=scalar_type(expr.type))
                return block, reg, env
            if primitive not in {'add', 'sub', 'mul', 'neg', 'not', 'eq_int',
                                 'lt_int', 'le_int', 'gt_int', 'ge_int',
                                 'div_int', 'mod_int', 'upper', 'reverse',
                                 'concat', 'length', 'to_text', 'eq_text',
                                 'lt_text', 'char_at', 'codepoint_at'}:
                raise DiagramError(f'flow compilation does not support call {name}')
            block, regs, env = self.arguments(args, block, env)
            reg = self.emit(block, primitive, *regs, result=scalar_type(expr.type))
            return block, reg, env
        raise DiagramError(f'flow compilation does not support {op}')

    def tail(self, expr, block, env):
        if expr.op == 'annotate':
            self.tail(expr.children[0], block, env)
            return
        if expr.op == 'let_pattern':
            block, shape, env = self.aggregate_value(expr.children[0], block, env)
            bindings = {}
            self.aggregate_bindings(expr.data, shape, bindings)
            self.tail(expr.children[1], block, {**env, **bindings})
            return
        if expr.op == 'match':
            self.match(expr, block, env, tail=True)
            return
        if expr.op == 'if':
            block, condition, env = self.value(expr.children[0], block, env)
            names, regs, types, base_local = self.capture(block, env)
            then_block = self.new_block(types, self.current_result)
            else_block = self.new_block(types, self.current_result)
            self.blocks[block]['end'] = ['branch', condition, then_block, regs, else_block, regs]
            for target, arm in ((then_block, expr.children[1]), (else_block, expr.children[2])):
                self.tail(arm, target, dict(base_local))
            return
        if expr.op == 'let' and not expr.data[1]:
            if aggregate_type(expr.children[0].type, self.adts):
                block, value, env = self.aggregate_value(expr.children[0], block, env)
            else:
                block, value, env = self.value(expr.children[0], block, env)
            env = {**env, expr.data[0]: value}
            self.tail(expr.children[1], block, env)
            return
        if expr.op == 'app':
            name, args = self.op_call(expr)
            function = self.current_targets.get(name)
            if function is not None and len(args) == len(self.parts[function][3]):
                block, regs, env = self.function_arguments(
                    args, self.parts[function][3], block, env)
                self.blocks[block]['end'] = ['jump', self.targets[function], regs]
                return
        if aggregate_type(expr.type, self.adts):
            block, shape, _ = self.aggregate_value(expr, block, env)
            values = shape_refs(shape, result_template(expr.type, self.adts))
        else:
            block, value, _ = self.value(expr, block, env)
            values = [value]
        self.blocks[block]['end'] = ['return', values]

    def prefix(self, bindings, block, params):
        env = {f'\0arg{index}': index for index in range(len(params))}
        for name, expression, visible in bindings:
            self.current_targets = visible
            if type(name) is tuple:
                block, shape, env = self.aggregate_value(expression, block, env)
                bound = {}
                self.aggregate_bindings(name, shape, bound)
                env = {**env, **bound}
            elif aggregate_type(expression.type, self.adts):
                block, shape, env = self.aggregate_value(expression, block, env)
                env = {**env, name: shape}
            else:
                block, value, env = self.value(expression, block, env)
                env = {**env, name: value}
        return block, env

    def compile(self):
        if self.wrapper:
            params, self.current_result, _, _ = self.parts[self.entry]
            block, env = self.prefix(self.bindings, 0, params)
            self.blocks[block]['end'] = ['jump', self.targets[self.entry],
                                         [env[f'\0arg{index}'] for index in range(len(params))]]
        for name in self.names:
            target = self.targets[name]
            _, self.current_result, body, layouts = self.parts[name]
            _, captured, visible = self.definitions[name]
            block, env = self.prefix(captured, target, self.parts[name][0])
            env.update(self.parameter_bindings(layouts, env))
            self.current_targets = visible
            self.tail(body, block, env)
        blocks = []
        for block in self.blocks:
            blocks.append({key: block[key] for key in ('params', 'results', 'ops', 'end')})
        return Program.from_data({'format': 'diagram-flow-v1', 'results': self.results,
                                  'blocks': blocks})


def compile_unit(unit):
    expr = unit.ir
    if expr is None:
        raise DiagramError('flow compilation requires a checked functional module')
    adts = getattr(unit, 'adts', {}) or {}
    ctor_lookup = getattr(unit, 'ctor_lookup', {}) or {}
    definitions = {}
    bindings = []
    visible = {}
    while expr.op in ('let', 'let_pattern', 'letrec_group'):
        if expr.op == 'let':
            name, recursive = expr.data
            rhs = expr.children[0]
            if rhs.op == 'lam':
                key = f'\0def{len(definitions)}'
                scope = {**visible, **({name: key} if recursive else {})}
                definitions[key] = (rhs, tuple(bindings), scope)
                visible[name] = key
            else:
                if recursive:
                    raise DiagramError('flow recursive bindings require functions')
                if not aggregate_type(rhs.type, adts):
                    scalar_type(rhs.type)
                bindings.append((name, rhs, dict(visible)))
                visible.pop(name, None)
            expr = expr.children[1]
        elif expr.op == 'let_pattern':
            rhs = expr.children[0]
            if not aggregate_type(rhs.type, adts):
                raise DiagramError('native flow top-level binding requires a pair or record')
            bindings.append((expr.data, rhs, dict(visible)))
            for name in pattern_names(expr.data):
                visible.pop(name, None)
            expr = expr.children[1]
        else:
            group = {name: f'\0def{len(definitions) + index}'
                     for index, name in enumerate(expr.data)}
            scope = {**visible, **group}
            for name, function in zip(expr.data, expr.children[:-1]):
                if function.op != 'lam':
                    raise DiagramError('flow recursive group needs functions')
                definitions[group[name]] = (function, tuple(bindings), scope)
            visible.update(group)
            expr = expr.children[-1]
    if expr.op == 'lam':
        definitions['\0entry'] = (expr, tuple(bindings), dict(visible))
        entry = '\0entry'
        direct_entry = True
    elif expr.op == 'var' and expr.data in visible:
        entry = visible[expr.data]
        direct_entry = False
    else:
        raise DiagramError('flow compilation expects a function export')
    return Compiler(definitions, entry, unit.values, tuple(bindings), direct_entry,
                    adts=adts, ctor_lookup=ctor_lookup).compile()
