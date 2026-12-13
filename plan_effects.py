"""Latent tensor constraints on functional wrappers around known plans."""
from dataclasses import dataclass
from core import DiagramError
from effects import Footprint


@dataclass(frozen=True)
class Unknown:
    reason: str = 'footprint is not statically known'


@dataclass(frozen=True)
class First:
    left: object


@dataclass(frozen=True)
class Parallel:
    left: object
    right: object


@dataclass(frozen=True)
class Function:
    param: object
    result: object
    requires: tuple


@dataclass(frozen=True)
class Fields:
    values: tuple

    def get(self, name):
        return dict(self.values).get(name)


@dataclass(frozen=True)
class Parts:
    left: object
    right: object


def parallel(left, right, pending):
    if isinstance(left, Footprint) and isinstance(right, Footprint):
        if left.conflicts(right):
            raise DiagramError('static tensor interference between known plan footprints')
        return Footprint(left.reads | right.reads, left.writes | right.writes)
    if isinstance(left, Unknown) or isinstance(right, Unknown) or left is None or right is None:
        raise DiagramError('cannot prove tensor independence: ' +
                           (getattr(left, 'reason', None) or getattr(right, 'reason', None)
                            or 'one or both plan footprints are unknown'))
    constraint = Parallel(left, right)
    pending.append(constraint)
    return constraint


def join(left, right):
    """Overapproximate effects from either runtime branch."""
    if isinstance(left, Footprint) and isinstance(right, Footprint):
        return Footprint(left.reads | right.reads, left.writes | right.writes)
    if isinstance(left, Function) and isinstance(right, Function) and left.param is right.param:
        obligations = []
        for a, b in zip(left.requires, right.requires):
            obligations.append(join(a, b))
        if len(left.requires) == len(right.requires):
            result = join(left.result, right.result)
            return Function(left.param, result, tuple(obligations))
    if isinstance(left, Fields) and isinstance(right, Fields):
        a, b = dict(left.values), dict(right.values)
        if a.keys() == b.keys():
            return Fields(tuple((name, join(a[name], b[name])) for name in sorted(a)))
    if isinstance(left, Parts) and isinstance(right, Parts):
        return Parts(join(left.left, right.left), join(left.right, right.right))
    if left == right:
        return left
    if left is None and right is None:
        return None
    return Unknown('one or more control-flow branches have unknown effects')


def apply(fn, arg, pending):
    if fn == 'tensor_plan':
        return First(arg)
    if isinstance(fn, First):
        return parallel(fn.left, arg, pending)
    if isinstance(fn, Unknown):
        return Unknown('called function has no known plan effect summary')
    if not isinstance(fn, Function):
        return None

    def substitute(term, obligations):
        if term is fn.param:
            return arg
        if isinstance(term, Parallel):
            return parallel(substitute(term.left, obligations), substitute(term.right, obligations), obligations)
        if isinstance(term, Fields):
            return Fields(tuple((name, substitute(value, obligations))
                                for name, value in term.values))
        if isinstance(term, Parts):
            return Parts(substitute(term.left, obligations),
                         substitute(term.right, obligations))
        if isinstance(term, First):
            return First(substitute(term.left, obligations))
        if isinstance(term, Function):
            nested = []
            for required in term.requires:
                substitute(required, nested)
            result = substitute(term.result, nested)
            return Function(term.param, result, tuple(dict.fromkeys(nested)))
        return term

    for constraint in fn.requires:
        substitute(constraint, pending)
    return substitute(fn.result, pending)


def describe(info):
    params = {}
    def term(x):
        if isinstance(x, Footprint):
            return {'reads': sorted(x.reads, key=repr), 'writes': sorted(x.writes, key=repr)}
        if isinstance(x, Parallel):
            return {'tensor': [term(x.left), term(x.right)]}
        if isinstance(x, Function):
            name = 'p' + str(len(params)+1)
            params[x.param] = name
            return {'parameter': name, 'requiresDisjoint': [term(c)['tensor'] for c in x.requires],
                    'result': term(x.result)}
        if isinstance(x, Fields):
            return {key: term(value) for key, value in x.values}
        if isinstance(x, Parts):
            return [term(x.left), term(x.right)]
        return params.get(x, 'unknown')
    return term(info)
