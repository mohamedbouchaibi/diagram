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
    'fun': 'F', '->': 'A', '==': 'q', '!=': 'n', '<=': 'L', '>=': 'G',
    '++': 'C', '&&': '&', '||': '|', 'true': 'l', 'false': 'l',
    **{c: c for c in '()=,.-+*/%<>'},
}
_EVENT = re.compile(r'([vlufgbioampdtzcwe])([0-9]{1,10});')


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
    stack = []
    tokens = parser.ts
    cursor = 0
    invalid = 'invalid Diagram parser event stream'
    arities = {'v': 0, 'l': 0, 'u': 0, 'w': 0, 'c': 1, 'e': 1, 'm': 1, 'd': 1, 'f': 1,
               'b': 2, 'g': 1, 'z': 2, 't': 2, 'o': 2, 'a': 2, 'p': 2, 'i': 3}
    expected = {'l': 'l', 'v': 'v', 'd': 'v', 'f': 'v', 'b': 'v', 'g': 'v', 'z': 'B', 't': 'B',
                'u': '(', 'w': '(', 'c': '(', 'p': '(', 'i': 'I', 'm': '-', 'o': 'qn<>LG+-C*/%&|'}
    while cursor < len(payload):
        event = _EVENT.match(payload, cursor)
        if event is None:
            raise DiagramError(invalid)
        cursor = event.end()
        tag, index = event[1], int(event[2])
        if (index >= len(stream) or len(stack) < arities[tag] or
                (tag in expected and stream[index] not in expected[tag])):
            raise DiagramError(invalid)
        token = tokens[index]
        start = index
        if tag == 'v':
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
        elif tag in ('u', 'w'):
            node = ('lit', None)
        elif tag == 'm':
            node = ('app', ('var', '#operator:neg'), stack.pop()[0])
        elif tag == 'f':
            node = ('lam', token, stack.pop()[0])
            if index and stream[index-1] == 'F':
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
                if start < 0 or stream[start] != 'B':
                    raise DiagramError(invalid)
                node = ('let', token, left, right, False)
            elif tag == 't':
                if stream[index:index+7] != 'B(v,v)=':
                    raise DiagramError(invalid)
                a, b = tokens[index+2], tokens[index+4]
                if a[0].isupper() or b[0].isupper() or '_' in (a, b):
                    return None
                node = ('let_pattern', ('pair', ('bind', a), ('bind', b)), left, right)
            elif tag == 'a':
                start = first
                node = ('app', left, right)
            elif tag == 'p':
                node = ('pair', left, right)
            else:
                node = parser.binary_node(index, left, right)
        # The reference marks only the outermost application in a chain.
        # Curried parameters and the implicit Unit in f() are synthetic.
        if tag not in ('a', 'd', 'w', 'g') and (tag != 'f' or start != index):
            node = parser.mark(node, start)
        stack.append((node, start))
    if len(stack) != 1 or stack[0][0][0] == '#binding':
        raise DiagramError(invalid)
    return stack[0][0]


def parse(parser):
    """Leave the parser untouched when the reference frontend is needed."""
    if getattr(_building, 'active', False):
        return None
    stream = kinds(parser.ts[:-1])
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
