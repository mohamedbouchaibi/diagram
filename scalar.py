"""Scalar operations whose semantics must not depend on Python's decimal limit."""
import json


def decimal_text(value):
    """Exact signed decimal encoding, without changing interpreter-wide settings.

    Only small (at most nine digit) chunks are passed to str/format. This is a
    value-level operation; JSON transport may still impose separate limits.
    """
    if type(value) is not int:
        raise TypeError('expected an integer')
    if value == 0:
        return '0'
    negative = value < 0
    value = abs(value)
    parts = []
    while value:
        value, remainder = divmod(value, 10**9)
        parts.append(remainder)
    return ('-' if negative else '') + str(parts[-1]) + ''.join(
        f'{part:09d}' for part in reversed(parts[:-1]))


def decimal_int(text):
    """Exact parse of a signed decimal literal of any length (JSON parse_int)."""
    # CPython permits a configured conversion limit as low as 640 digits.
    if len(text) <= 640:
        return int(text)
    negative = text.startswith('-')
    digits = text.lstrip('+-')
    value = 0
    for start in range(0, len(digits), 9):
        chunk = digits[start:start + 9]
        value = value * 10 ** len(chunk) + int(chunk)
    return -value if negative else value


def exact_json(value, **options):
    """json.dumps that writes Diagram integers of any size exactly.

    Int is the mathematical integers, so output must not stop at Python's
    4300-digit conversion limit. Large integers are written by decimal_text
    and spliced in; nothing interpreter-wide is changed.
    """
    try:
        return json.dumps(value, **options)
    except ValueError as error:
        if 'integer string conversion' not in str(error):
            raise
    except RecursionError:
        pass

    # The standard encoder recurses through containers and uses Python's
    # integer-to-decimal limit. Keep the usual fast path, then write JSON with
    # an explicit stack for deeply nested values and very large Ints.
    ensure_ascii = options.get('ensure_ascii', True)
    allow_nan = options.get('allow_nan', True)
    indent = options.get('indent')
    padding = None if indent is None else (' ' * indent if isinstance(indent, int) else indent)
    separators = options.get('separators')
    item_separator, key_separator = separators if separators is not None else (
        (', ', ': ') if padding is None else (',', ': '))
    default = options.get('default')
    sort_keys = options.get('sort_keys', False)
    skipkeys = options.get('skipkeys', False)
    pieces = []
    active = set()
    stack = [('value', value, 0)]

    def quoted_key(key):
        if isinstance(key, str):
            name = key
        elif key is True:
            name = 'true'
        elif key is False:
            name = 'false'
        elif key is None:
            name = 'null'
        elif isinstance(key, int):
            name = decimal_text(int(key))
        elif isinstance(key, float):
            name = json.dumps(float(key), allow_nan=allow_nan)
        elif skipkeys:
            return None
        else:
            raise TypeError(f'keys must be str, int, float, bool or None, not {type(key).__name__}')
        return json.dumps(name, ensure_ascii=ensure_ascii)

    while stack:
        kind, current, depth = stack.pop()
        if kind == 'text':
            pieces.append(current)
            continue
        if kind == 'close':
            pieces.append(current)
            active.remove(depth)
            continue
        if kind == 'release':
            active.remove(current)
            continue
        if current is None:
            pieces.append('null')
        elif current is True:
            pieces.append('true')
        elif current is False:
            pieces.append('false')
        elif isinstance(current, int):
            pieces.append(decimal_text(int(current)))
        elif isinstance(current, str):
            pieces.append(json.dumps(current, ensure_ascii=ensure_ascii))
        elif isinstance(current, float):
            pieces.append(json.dumps(float(current), allow_nan=allow_nan))
        elif isinstance(current, (list, tuple, dict)):
            identity = id(current)
            if identity in active:
                raise ValueError('Circular reference detected')
            active.add(identity)
            if isinstance(current, dict):
                entries = list(current.items())
                if sort_keys:
                    entries.sort(key=lambda entry: entry[0])
                entries = [(name, item) for key, item in entries
                           if (name := quoted_key(key)) is not None]
                opening, closing = '{', '}'
            else:
                entries = list(current)
                opening, closing = '[', ']'
            pieces.append(opening)
            stack.append(('close', closing, identity))
            if entries and padding is not None:
                stack.append(('text', '\n' + padding * depth, 0))
            for index in range(len(entries) - 1, -1, -1):
                if opening == '{':
                    name, item = entries[index]
                    stack.append(('value', item, depth + 1))
                    stack.append(('text', key_separator, 0))
                    stack.append(('text', name, 0))
                else:
                    stack.append(('value', entries[index], depth + 1))
                if padding is not None:
                    stack.append(('text', '\n' + padding * (depth + 1), 0))
                if index:
                    stack.append(('text', item_separator, 0))
        elif default is not None:
            identity = id(current)
            if identity in active:
                raise ValueError('Circular reference detected')
            active.add(identity)
            stack.append(('release', identity, 0))
            stack.append(('value', default(current), depth))
        else:
            raise TypeError(f'Object of type {type(current).__name__} is not JSON serializable')
    return ''.join(pieces)
