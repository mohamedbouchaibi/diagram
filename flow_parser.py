"""Opt-in Diagram parser for the expression subset of functional modules."""
from functools import lru_cache
import json
from pathlib import Path
import re
import threading

from core import DiagramError

ROOT = Path(__file__).resolve().parent
SOURCE = ROOT / 'compiler' / 'parse_expr.df'
BOOTSTRAP = ROOT / 'bootstrap' / 'parse_expr.c'
_building = threading.local()
_KINDS = {
    'if': 'I', 'then': 'T', 'else': 'E', 'let': 'B', 'in': 'N', 'rec': 'R', 'and': 'D',
    'match': 'M', 'end': 'K', '|': 'P', '::': 'Q',
    'with': 'W', 'fun': 'F', '->': 'A', '==': 'q', '!=': 'n', '<=': 'L', '>=': 'G',
    '++': 'C', '&&': '&', '||': '|', 'true': 'l', 'false': 'l',
    **{c: c for c in '()=,.-+*/%<>[]{}:'},
}
_EVENT = re.compile(r'([vlufgbioampdtzcwexyshjknqMVTP])([0-9]{1,10});')


def kinds(tokens):
    """One character per token. None selects the reference grammar."""
    from functional import ID, KW
    result = []
    for token in tokens:
        if token in _KINDS:
            result.append(_KINDS[token])
        elif token.isdigit() or token.startswith('"'):
            result.append('l')
        elif token not in KW and ID.fullmatch(token):
            result.append('v')
        else:
            return None
    return ''.join(result)


@lru_cache(maxsize=1)
def _helper():
    from flow_native_bootstrap import _build_helper
    # Checking the bootstrap digest compiles the parser source itself.
    _building.active = True
    try:
        return _build_helper(SOURCE, BOOTSTRAP, 'parser')
    finally:
        _building.active = False


def decode(parser, stream, payload):
    """Reconstruct the syntax tree iteratively, preserving source offsets."""
    from functional import structural_pattern
    base_index = parser.i
    matches = []
    stack = []
    tokens = parser.ts
    cursor = 0
    invalid = 'invalid Diagram parser event stream'
    arities = {
        **dict.fromkeys('shkvluwV', 0),
        **dict.fromkeys('qnxycemdfgT', 1),
        **dict.fromkeys('MjbztoapP', 2),
        'i': 3,
    }
    expected = {
        **dict.fromkeys('Vknvdbg', 'v'),
        **dict.fromkeys('uwcpP', '('),
        'M': 'M', 's': '[', 'h': '{', 'j': '{', 'y': '.', 'l': 'l',
        'f': 'v(', 'z': 'B', 't': 'B', 'i': 'I', 'm': '-', 'T': ':',
        'o': 'qn<>LG+-C*/%&|',
    }
    while cursor < len(payload):
        event = _EVENT.match(payload, cursor)
        if event is None:
            raise DiagramError(invalid)
        cursor = event.end()
        tag, index = event[1], int(event[2])
        if (index >= len(stream) or len(stack) < arities[tag] or
                (tag in expected and stream[index] not in expected[tag])):
            raise DiagramError(invalid)
        index += base_index
        token = tokens[index]
        start = index
        if tag == 'q':
            pattern = read_fragment(parser, index, parser.pattern, '->')
            if pattern is None:
                return None
            body = stack.pop()[0]
            stack.append((('#arm', pattern, body), index))
            continue
        if tag == 'M':
            arms = []
            offsets = []
            while stack and stack[-1][0][0] == '#arm' and stack[-1][1] > index:
                arm, position = stack.pop()
                arms.append(arm[1:])
                offsets.append(parser.offsets[position])
            if not arms or not stack:
                raise DiagramError(invalid)
            value = stack.pop()[0]
            node = parser.mark(('match', value, tuple(reversed(arms))), index)
            matches.append((node, list(reversed(offsets))))
            stack.append((node, index))
            continue
        if tag in ('x', 'y', 'n'):
            value = stack.pop()[0]
            stack.append((('#field' if tag == 'n' else '#item', tag, value), index))
            continue
        if tag == 's':
            items = []
            tail = None
            while stack and stack[-1][0][0] == '#item' and stack[-1][1] > index:
                _, kind, value = stack.pop()[0]
                if kind == 'y':
                    if items or tail is not None:
                        raise DiagramError(invalid)
                    tail = value
                else:
                    items.append(value)
            node = ('list', tuple(reversed(items)), tail)
        elif tag in ('h', 'j'):
            fields = []
            seen = set()
            while stack and stack[-1][0][0] == '#field' and stack[-1][1] > index:
                field, key = stack.pop()
                label = tokens[key]
                if label in seen:
                    # Reparse for the first duplicate in source order.
                    return None
                seen.add(label)
                fields.append((label, field[2]))
            values = tuple(reversed(fields))
            if tag == 'h':
                node = ('record', values)
            else:
                if not fields or not stack:
                    raise DiagramError(invalid)
                node = ('update', stack.pop()[0], values)
        elif tag == 'V':
            if (index+2 >= len(tokens) or tokens[index+1] != '::' or
                    not tokens[index+2][0].isupper()):
                return None
            node = ('var', token+'::'+tokens[index+2])
        elif tag in ('v', 'k'):
            node = ('var', token)
        elif tag == 'l':
            node = ('lit', int(token) if token.isdigit() else json.loads(token))
        elif tag == 'c':
            # Grouping preserves the inner offset. An enclosing call starts
            # at the opening parenthesis, even in ((x+y))(z).
            stack[-1] = (stack[-1][0], index)
            continue
        elif tag == 'e':
            node, start = stack.pop()
            if node[0] == 'annotate' and not hasattr(node, 'offset'):
                start = index
        elif tag in ('u', 'w'):
            node = ('lit', None)
        elif tag == 'm':
            node = ('app', ('var', '#operator:neg'), stack.pop()[0])
        elif tag == 'T':
            annotation = read_fragment(parser, index+1, parser.ty, ')')
            if annotation is None:
                return None
            stack.append((('annotate', stack.pop()[0], annotation), index))
            continue
        elif tag == 'f':
            parameter = read_fragment(parser, index, parser.parameter)
            if parameter is None:
                return None
            node = parser.lambdas([parameter], stack.pop()[0])
            if index > base_index and tokens[index-1] == 'fun':
                start = index - 1
        elif tag == 'g':
            node = ('#binding', token, stack.pop()[0])
        elif tag == 'z':
            body = stack.pop()[0]
            group = []
            while stack and stack[-1][0][0] == '#binding' and stack[-1][1] > index:
                _, name, rhs = stack.pop()[0]
                group.append((name, rhs))
            if not group:
                raise DiagramError(invalid)
            if len({name for name, _ in group}) != len(group):
                raise DiagramError('duplicate name in recursive group')
            if len(group) == 1:
                node = ('let', *group[0], body, True)
            else:
                node = ('letrec_group', tuple(reversed(group)), body)
        elif tag == 'd':
            base, start = stack.pop()
            node = (('var', base[1]+'.'+token) if base[0] == 'var'
                    else ('field', base, token))
        elif tag == 'i':
            otherwise, yes, condition = (stack.pop()[0] for _ in range(3))
            node = ('if', condition, yes, otherwise)
        else:
            right = stack.pop()[0]
            left, first = stack.pop()
            if tag == 'b':
                start = index - 1
                if start < base_index or tokens[start] != 'let':
                    raise DiagramError(invalid)
                node = ('let', token, left, right, False)
            elif tag == 't':
                pattern = read_fragment(parser, index+1, parser.pattern, '=')
                if pattern is None or not structural_pattern(pattern):
                    return None
                node = ('let_pattern', pattern, left, right)
            elif tag == 'a':
                start = first
                node = ('app', left, right)
            elif tag in ('p', 'P'):
                node = ('pair', left, right)
            else:
                node = parser.binary_node(index, left, right)
        # The reference marks only the outermost application in a chain.
        # Curried parameters and the implicit Unit in f() are synthetic.
        if tag not in ('a', 'd', 'w', 'g', 'k', 'P') and (tag != 'f' or start != index):
            node = parser.mark(node, start)
        stack.append((node, start))
    if len(stack) != 1 or stack[0][0][0].startswith('#'):
        raise DiagramError(invalid)
    for node, offsets in matches:
        parser.match_sites[id(node)] = node.offset, offsets
        parser.match_nodes.append(node)
    return stack[0][0]


def read_fragment(parser, index, parse_fragment, separator=None):
    original = parser.i
    try:
        parser.i = index
        value = parse_fragment()
        if separator:
            parser.expect(separator)
        return value
    except DiagramError:
        return None
    finally:
        parser.i = original


def parse(parser):
    """Leave the parser untouched when the reference frontend is needed."""
    if getattr(_building, 'active', False):
        return None
    stream = kinds(parser.ts[parser.i:-1])
    if not stream:
        return None
    from flow_native_bootstrap import _fragment, NativeHelperTimeout, NativeTextMemoryError
    try:
        payload = _fragment(_helper(), 'parser', ('',), stdin_arg=0, stdin_text=stream)
    except (NativeHelperTimeout, NativeTextMemoryError):
        return None
    if payload is None:
        return None
    if payload.startswith('!'):
        # A subset miss (e.g. a nested binding pattern) or a syntax error. Reparse
        # from the original tokens for full grammar and reference diagnostics.
        if not re.fullmatch(r'![0-9]{1,10}', payload) or int(payload[1:]) > len(stream):
            raise DiagramError('invalid Diagram parser error position')
        return None
    return decode(parser, stream, payload)
