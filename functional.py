"""Pure HM frontend with first-class typed finite diagram values.

This is deliberately separated from effectful execution. Validated resource-aware
code can cross the unrestricted boundary as a Plan; live resources cannot.
General recursion is explicitly marked `rec`; evaluation fuel is an opt-in bound.
"""
from __future__ import annotations
from dataclasses import dataclass, field
from effects import Footprint
from record_types import Record, RecordType, record_type
import functools
import re
import json
import operator
import os
import sys
import threading
import plan_effects
from core import Diagram, DiagramError, Machine, optimize, TYPES
from scalar import decimal_text


DEEP_STACK_BYTES = 512 * 1024 * 1024
DEEP_RECURSION_LIMIT = 400_000
_deep_state = threading.local()
_deep_lock = threading.Lock()
_deep_limits = []
_deep_saved_limit = None


def _start_deep_worker(target, previous):
    size = DEEP_STACK_BYTES
    while size >= 8 * 1024 * 1024:
        try:
            threading.stack_size(size)
        except ValueError:
            size //= 2
            continue
        worker = threading.Thread(target=target, name='diagram-deep', daemon=True)
        try:
            worker.start()
            return worker, size
        except RuntimeError:
            size //= 2
    threading.stack_size(previous)
    worker = threading.Thread(target=target, name='diagram-deep', daemon=True)
    worker.start()
    return worker, 0


def _recursion_limit_for_stack(stack_size, saved_limit):
    if stack_size <= 0:
        return saved_limit
    scaled = DEEP_RECURSION_LIMIT * stack_size // DEEP_STACK_BYTES
    return max(saved_limit, scaled)


def deep(fn):
    """Run a tree-walking compiler pass on a large-stack worker thread.

    Parsing, checking and code generation recurse over the source tree. Deeply
    nested programs therefore need more than the host's default stack; running
    on a dedicated thread raises that bound to memory and reports an overflow as
    a DiagramError rather than a Python traceback.
    """
    @functools.wraps(fn)
    def wrapper(*args, **kwargs):
        global _deep_saved_limit
        if getattr(_deep_state, 'active', False):
            return fn(*args, **kwargs)
        outcome = {}
        ready = threading.Event()

        def target():
            ready.wait()
            _deep_state.active = True
            try:
                outcome['value'] = fn(*args, **kwargs)
            except BaseException as error:  # re-raised on the calling thread
                outcome['error'] = error

        with _deep_lock:
            previous = threading.stack_size()
            try:
                worker, stack_size = _start_deep_worker(target, previous)
            finally:
                threading.stack_size(previous)
            if not _deep_limits:
                _deep_saved_limit = sys.getrecursionlimit()
            worker_limit = _recursion_limit_for_stack(stack_size, _deep_saved_limit)
            _deep_limits.append(worker_limit)
            target_limit = min(_deep_limits)
            if sys.getrecursionlimit() != target_limit:
                sys.setrecursionlimit(target_limit)
            ready.set()
        try:
            worker.join()
        finally:
            with _deep_lock:
                _deep_limits.remove(worker_limit)
                next_limit = min(_deep_limits) if _deep_limits else _deep_saved_limit
                if sys.getrecursionlimit() != next_limit:
                    sys.setrecursionlimit(next_limit)
        if 'error' in outcome:
            error = outcome['error']
            if isinstance(error, RecursionError):
                raise DiagramError('program is nested too deeply to compile') from error
            raise error
        return outcome['value']
    return wrapper


@dataclass(frozen=True)
class NominalName:
    """A public type or constructor belonging to one defining module revision."""
    revision: object
    module: str = field(compare=False)
    local: str

    def __str__(self):
        return f'{self.module}::{self.local}'


@dataclass(frozen=True)
class Constructor:
    tag: NominalName
    type: object
    arity: int
    rank: int = 0  # declaration position; derived Ord compares it first

    def value(self):
        if self.arity == 0:
            return Data(self.tag, (), self.rank)
        return Builtin(lambda *xs: Data(self.tag, xs, self.rank), self.arity)


@dataclass(frozen=True)
class PublicType:
    name: NominalName
    arity: int
    constructors: dict
    classes: frozenset = frozenset()  # derived Eq/Ord instances


@dataclass(frozen=True)
class Ty:
    name: str | NominalName
    args: tuple = ()

@dataclass(frozen=True)
class Var:
    id: int
    # Class constraints, stamped only on exported types so they survive
    # module boundaries. Within one inference run Infer.classes is authoritative.
    classes: frozenset = field(default=frozenset(), compare=False)

@dataclass(frozen=True)
class Scheme:
    vars: frozenset
    type: object
    plan_info: object = None

INT=Ty('Int'); BOOL=Ty('Bool'); TEXT=Ty('Text'); UNIT=Ty('Unit')
INT64=Ty('Int64'); WORD64=Ty('Word64')
# Compiler-known classes. Ord refines Eq: an order must agree with equality.
CLASSES = {'Eq': frozenset({'Eq'}), 'Ord': frozenset({'Eq', 'Ord'})}
# Base types with structural Eq and Ord instances.
COMPARABLE = frozenset({'Int', 'Bool', 'Text', 'Unit', 'Int64', 'Word64'})
NO_INSTANCE = {
    **{name: 'resources have no structural equality or order'
       for name in ('Path', 'Permit', 'File', 'Cell', 'Outcome', 'Rights', 'Authority')},
    '->': 'functions cannot be compared',
    'Hom': 'equality of morphisms is not decidable in general; compare by an explicit theory',
    'Plan': 'equality of plans is not decidable in general; compare by an explicit theory',
}
def arrow(a,b): return Ty('->',(a,b))
def pair(a,b): return Ty('Pair',(a,b))
def list_type(item): return Ty('#list', (item,))
def structural_pattern(pattern):
    tag = pattern[0]
    if tag in ('bind', 'wild'):
        return True
    if tag == 'pair':
        return all(structural_pattern(part) for part in pattern[1:])
    if tag == 'record':
        return all(structural_pattern(part) for _, part in pattern[1])
    return False

def hom(a,b): return Ty('Hom',(a,b))
def plan_type(a,b): return Ty('Plan',(a,b))
def children(t):
    if isinstance(t, RecordType):
        fields = tuple(v for _, v in t.fields)
        return fields if t.tail is None else fields + (t.tail,)
    return t.args


def map_children(t, fn):
    if isinstance(t, RecordType):
        return t.map_types(fn)
    return Ty(t.name, tuple(fn(child) for child in t.args))


def free(t):
    return {t.id} if isinstance(t,Var) else set().union(*(free(x) for x in children(t)))


def lookup_path(name, env):
    parts = name.split('.')
    # A lexical binding shadows a module alias. Qualified .cat imports are
    # stored as complete names in the old module format.
    for count in range(1, len(parts) + 1):
        prefix = '.'.join(parts[:count])
        if prefix in env:
            return env[prefix], parts[count:]
    raise DiagramError(f'unbound name {name}')


class Infer:
    def __init__(self): self.next=0; self.sub={}; self.matches=[]; self.plan_info={}; self.obligations=[]; self.node_types={}; self.envfree_cache={}; self.classes={}; self.derived={}
    def require(self, cls, t):
        """Record or check that type t has an instance of class cls (Eq or Ord)."""
        t = self.apply(t)
        if isinstance(t, Var):
            current = self.classes.get(t.id, frozenset())
            if not CLASSES[cls] <= current:
                self.classes[t.id] = current | CLASSES[cls]
            return
        if isinstance(t, RecordType):
            for _, field_type in t.fields:
                self.require(cls, field_type)
            if t.tail is not None:
                self.require(cls, t.tail)
            return
        if t.name in COMPARABLE and not t.args:
            return
        if t.name in ('Pair', '#list'):
            for arg in t.args:
                self.require(cls, arg)
            return
        derived = self.derived.get(t.name)
        if derived is not None:
            if cls not in derived:
                raise DiagramError(f'no {cls} instance for {pretty(t)}: it derives Eq only; '
                                   'add Ord to its deriving clause')
            for arg in t.args:
                self.require(cls, arg)
            return
        reason = NO_INSTANCE.get(t.name)
        if reason is None:
            raise DiagramError(f'no {cls} instance for {pretty(t)}; add "deriving {cls}" to its type declaration'
                               if cls == 'Eq' else
                               f'no {cls} instance for {pretty(t)}; add "deriving Eq, {cls}" to its type declaration')
        raise DiagramError(f'no {cls} instance for {pretty(t)}: {reason}')
    def stamp(self, t):
        """Copy class constraints onto the variables of an exported type."""
        t = self.apply(t)
        if isinstance(t, Var):
            classes = self.classes.get(t.id, frozenset())
            return Var(t.id, classes) if classes else t
        return map_children(t, self.stamp)
    def fresh(self):
        v=Var(self.next); self.next+=1; return v
    def apply(self,t):
        if isinstance(t,Var):
            if t.id not in self.sub: return t
            self.sub[t.id]=self.apply(self.sub[t.id]); return self.sub[t.id]
        return map_children(t, self.apply)
    def unify(self,a,b):
        a=self.apply(a); b=self.apply(b)
        if a==b: return
        if isinstance(a,Var):
            if a.id in free(b): raise DiagramError('infinite type (occurs check)')
            self.sub[a.id]=b
            # Check Ord before Eq so a failure names the class actually used.
            for cls in sorted(self.classes.get(a.id, ()), reverse=True):
                self.require(cls, b)
            return
        if isinstance(b,Var): self.unify(b,a); return
        if isinstance(a, RecordType) and isinstance(b, RecordType):
            self.unify_records(a, b)
            return
        if isinstance(a, RecordType) or isinstance(b, RecordType):
            raise DiagramError(f'type mismatch: {pretty(a)} versus {pretty(b)}')
        if a.name!=b.name or len(a.args)!=len(b.args):
            left, right = pretty(a), pretty(b)
            if left == right and isinstance(a.name, NominalName):
                raise DiagramError(f'type mismatch: {left} comes from different module revisions')
            raise DiagramError(f'type mismatch: {left} versus {right}')
        for x,y in zip(a.args,b.args): self.unify(x,y)
    def unify_records(self, a, b):
        left, right = dict(a.fields), dict(b.fields)
        for key in sorted(left.keys() & right.keys()):
            self.unify(left[key], right[key])
        only_left = [(k, t) for k, t in a.fields if k not in right]
        only_right = [(k, t) for k, t in b.fields if k not in left]
        if (only_left and b.tail is None) or (only_right and a.tail is None):
            missing = only_left if b.tail is None and only_left else only_right
            raise DiagramError('missing record field: ' + missing[0][0])
        if a.tail == b.tail:
            if only_left or only_right:
                raise DiagramError('incompatible record fields on the same row')
            return
        if a.tail is None:
            self.unify(b.tail, record_type(only_left))
        elif b.tail is None:
            self.unify(a.tail, record_type(only_right))
        elif not only_left and not only_right:
            self.unify(a.tail, b.tail)
        else:
            rest = self.fresh()
            self.unify(a.tail, record_type(only_right, rest))
            self.unify(b.tail, record_type(only_left, rest))

    def select(self, t, label):
        field = self.fresh()
        self.unify(t, record_type([(label, field)], self.fresh()))
        return self.apply(field)

    def annotation(self, ast, variables=None):
        name, args = ast
        if name == '{}':
            return record_type((key, self.annotation(t, variables)) for key, t in args)
        if variables and name in variables:
            if args:
                raise DiagramError('higher-kinded variables not supported')
            return variables[name]
        if self.arities.get(name) != len(args):
            raise DiagramError(f'unknown type or wrong arity {name}')
        return Ty(self.type_names.get(name, name), tuple(self.annotation(t, variables) for t in args))

    def instance(self,s):
        m={v:self.fresh() for v in s.vars}
        for v, fresh in m.items():
            if v in self.classes:
                self.classes[fresh.id] = self.classes[v]
        def go(t):
            if isinstance(t,Var): return m[t.id] if t.id in m else self.apply(t)
            return map_children(t, go)
        return go(s.type)
    def generalize(self,env,t):
        t=self.apply(t)
        candidates=free(t)
        if not candidates:
            # A ground type has nothing to quantify; skip the environment scan.
            return Scheme(frozenset(),t)
        def envfree(s):
            # Generalized variables are bound; never follow their old substitutions.
            def walk(x):
                if isinstance(x,Var): return set() if x.id in s.vars else free(self.apply(x))
                return set().union(*(walk(y) for y in children(x)))
            return walk(s.type)-s.vars
        # Substitution only refines variables, so a scheme's environment-free
        # variables are found again by applying the previous answer.
        cache=self.envfree_cache
        bound=set()
        for s in env.values():
            hit=cache.get(id(s))
            if hit is not None and hit[0] is s:
                fv=set().union(*(free(self.apply(Var(v))) for v in hit[1])) if hit[1] else set()
            else:
                fv=envfree(s)
            if hit is None or hit[1]!=fv:
                cache[id(s)]=(s,frozenset(fv))
            bound|=fv
        return Scheme(frozenset(candidates-bound),t)
    def infer(self,e,env,ctors):
        try:
            result = self._infer(e, env, ctors)
        except DiagramError as exc:
            if isinstance(e, Located) and not re.search(r'at offset \d+:', str(exc)):
                raise DiagramError(f'at offset {e.offset}: {exc}') from exc
            raise
        self.node_types[id(e)] = self.apply(result)
        return result

    def _infer(self,e,env,ctors):
        tag=e[0]
        if tag=='lit': return {int:INT,bool:BOOL,str:TEXT,type(None):UNIT}[type(e[1])]
        if tag=='var':
            binding, labels = lookup_path(e[1], env)
            info = binding.plan_info
            if isinstance(info, plan_effects.Fields):
                self.plan_info[id(e)] = info
            elif not labels and info is not None:
                self.plan_info[id(e)] = info
            elif not labels and isinstance(binding.type, Ty) and binding.type.name == 'Plan':
                self.plan_info[id(e)] = plan_effects.Unknown()
            t = self.instance(binding)
            for label in labels:
                t = self.select(t, label)
                info = info.get(label) if isinstance(info, plan_effects.Fields) else None
                if info is not None:
                    self.plan_info[id(e)] = info
            return t
        if tag == 'list':
            item = self.fresh()
            for expr in e[1]:
                self.unify(item, self.infer(expr, env, ctors))
            if e[2] is not None:
                self.unify(list_type(item), self.infer(e[2], env, ctors))
            return list_type(self.apply(item))
        if tag == 'record':
            fields = [(key, self.infer(expr, env, ctors)) for key, expr in e[1]]
            summary = tuple((key, self.plan_info.get(id(expr))) for key, expr in e[1])
            if any(info is not None for _, info in summary):
                self.plan_info[id(e)] = plan_effects.Fields(summary)
            return record_type(fields)
        if tag == 'field':
            t = self.select(self.infer(e[1], env, ctors), e[2])
            info = self.plan_info.get(id(e[1]))
            if isinstance(info, plan_effects.Fields):
                selected = info.get(e[2])
                if selected is not None:
                    self.plan_info[id(e)] = selected
            return t
        if tag == 'update':
            base = self.infer(e[1], env, ctors)
            summary = self.plan_info.get(id(e[1]))
            fields = dict(summary.values) if isinstance(summary, plan_effects.Fields) else {}
            for key, expr in e[2]:
                self.unify(self.select(base, key), self.infer(expr, env, ctors))
                fields[key] = self.plan_info.get(id(expr))
            if isinstance(summary, plan_effects.Fields) or any(fields.values()):
                self.plan_info[id(e)] = plan_effects.Fields(tuple(sorted(fields.items())))
            return self.apply(base)
        if tag == 'annotate':
            t = self.annotation(e[2])
            self.unify(t, self.infer(e[1], env, ctors))
            self.plan_info[id(e)] = self.plan_info.get(id(e[1]))
            return self.apply(t)
        if tag=='pair':
            left = self.infer(e[1], env, ctors)
            right = self.infer(e[2], env, ctors)
            left_info, right_info = self.plan_info.get(id(e[1])), self.plan_info.get(id(e[2]))
            if left_info is not None or right_info is not None:
                self.plan_info[id(e)] = plan_effects.Parts(left_info, right_info)
            return pair(left, right)
        if tag=='lam':
            x = self.annotation(e[3]) if len(e)==4 else self.fresh()
            param = object()
            start = len(self.obligations)
            t = self.infer(e[2], {**env,e[1]:Scheme(frozenset(),x,param)}, ctors)
            requires = tuple(dict.fromkeys(self.obligations[start:]))
            del self.obligations[start:]
            result = self.plan_info.get(id(e[2]))
            if result is not None or requires:
                self.plan_info[id(e)] = plan_effects.Function(
                    param, result if result is not None else plan_effects.Unknown(),
                    requires)
            return arrow(self.apply(x),self.apply(t))
        if tag=='app':
            f=self.infer(e[1],env,ctors); x=self.infer(e[2],env,ctors); y=self.fresh(); self.unify(f,arrow(x,y))
            op = self.plan_info.get(id(e[1]))
            arg = self.plan_info.get(id(e[2]))
            info = plan_effects.apply(op, arg, self.obligations)
            if op == 'tensor_plan' and arg is None:
                info = plan_effects.First(plan_effects.Unknown())
            if info is not None:
                self.plan_info[id(e)] = info
            return self.apply(y)
        if tag=='if':
            self.unify(self.infer(e[1],env,ctors),BOOL)
            a=self.infer(e[2],env,ctors); b=self.infer(e[3],env,ctors)
            self.unify(a,b)
            self.plan_info[id(e)] = plan_effects.join(
                self.plan_info.get(id(e[2])), self.plan_info.get(id(e[3])))
            return self.apply(a)
        if tag == 'let_pattern':
            _, pattern, rhs, body = e
            bindings = {}
            self.pattern(pattern, self.infer(rhs, env, ctors), bindings, ctors)
            schemes = {n: self.generalize(env, t) for n, t in bindings.items()}
            self.bind_pattern_effects(pattern, self.plan_info.get(id(rhs)), schemes)
            return self.infer(body, {**env, **schemes}, ctors)
        if tag=='let':
            _,name,rhs,body,rec=e
            if rec:
                if rhs[0]!='lam': raise DiagramError('rec requires a function')
                v=self.fresh(); t=self.infer(rhs,{**env,name:Scheme(frozenset(),v)},ctors); self.unify(v,t); t=self.apply(v)
            else: t=self.infer(rhs,env,ctors)
            scheme = self.generalize(env, t)
            bound = Scheme(scheme.vars, scheme.type, self.plan_info.get(id(rhs)))
            result = self.infer(body, {**env,name:bound}, ctors)
            self.plan_info[id(e)] = self.plan_info.get(id(body))
            return result
        if tag == 'letrec_group':
            pending = {n: self.fresh() for n, _ in e[1]}
            inside = {**env, **{n: Scheme(frozenset(), t) for n, t in pending.items()}}
            for n, rhs in e[1]:
                if rhs[0] != 'lam':
                    raise DiagramError('rec requires a function')
                self.unify(pending[n], self.infer(rhs, inside, ctors))
            schemes = {n: self.generalize(env, t) for n, t in pending.items()}
            return self.infer(e[2], {**env, **schemes}, ctors)
        if tag=='match':
            scrut=self.infer(e[1],env,ctors); result=self.fresh()
            self.matches.append((e, scrut))
            for p,body in e[2]:
                bindings={}; self.pattern(p,scrut,bindings,ctors)
                self.unify(result,self.infer(body,{**env,**{k:Scheme(frozenset(),v) for k,v in bindings.items()}},ctors))
            return self.apply(result)
        raise AssertionError(tag)
    def pattern(self,p,t,bindings,ctors):
        tag=p[0]
        if tag=='wild': return
        if tag=='bind':
            if p[1] in bindings: raise DiagramError(f'duplicate pattern variable {p[1]}')
            bindings[p[1]]=t; return
        if tag=='lit': self.unify(t,{int:INT,bool:BOOL,str:TEXT,type(None):UNIT}[type(p[1])]); return
        if tag=='pair':
            a,b=self.fresh(),self.fresh(); self.unify(t,pair(a,b)); self.pattern(p[1],a,bindings,ctors); self.pattern(p[2],b,bindings,ctors); return
        if tag == 'list':
            item = self.fresh()
            self.unify(t, list_type(item))
            for sub in p[1]:
                self.pattern(sub, item, bindings, ctors)
            if p[2] is not None:
                self.pattern(p[2], list_type(item), bindings, ctors)
            return
        if tag == 'record':
            fields = [(key, self.fresh()) for key, _ in p[1]]
            self.unify(t, record_type(fields, self.fresh() if p[2] else None))
            for (_, sub), (_, ft) in zip(p[1], fields):
                self.pattern(sub, ft, bindings, ctors)
            return
        if tag=='ctor':
            name,ps=p[1:]
            if name not in ctors or len(ps)!=ctors[name][1]: raise DiagramError(f'unknown constructor or wrong pattern arity: {name}')
            ct=self.instance(ctors[name][0])
            for sub in ps:
                a,b=self.fresh(),self.fresh(); self.unify(ct,arrow(a,b)); self.pattern(sub,a,bindings,ctors); ct=self.apply(b)
            self.unify(t,ct); return
        raise AssertionError(tag)

    def bind_pattern_effects(self, pattern, info, schemes):
        tag = pattern[0]
        if tag == 'bind':
            if info is not None:
                schemes[pattern[1]] = Scheme(schemes[pattern[1]].vars,
                                             schemes[pattern[1]].type, info)
        elif tag == 'record' and isinstance(info, plan_effects.Fields):
            for label, child in pattern[1]:
                self.bind_pattern_effects(child, info.get(label), schemes)
        elif tag == 'pair' and isinstance(info, plan_effects.Parts):
            self.bind_pattern_effects(pattern[1], info.left, schemes)
            self.bind_pattern_effects(pattern[2], info.right, schemes)


def pretty(t):
    names={}
    constraints={}
    def go(x):
        if isinstance(x,Var):
            if x.id not in names: names[x.id]="'"+chr(97+len(names)%26)+(str(len(names)//26) if len(names)>=26 else '')
            if x.classes: constraints[x.id]=x.classes
            return names[x.id]
        if isinstance(x, RecordType):
            entries = [k + ': ' + go(v) for k, v in x.fields]
            if x.tail is not None:
                entries.append('..' + go(x.tail))
            return '{' + ', '.join(entries) + '}'
        if x.name=='->': return '('+go(x.args[0])+' -> '+go(x.args[1])+')'
        if x.name=='#list': return '[' + go(x.args[0]) + ']'
        if x.name=='Pair': return '('+go(x.args[0])+', '+go(x.args[1])+')'
        return str(x.name)+('<'+', '.join(map(go,x.args))+'>' if x.args else '')
    body = go(t)
    if not constraints:
        return body
    # Ord implies Eq, so only the strongest class is shown for each variable.
    shown = [('Ord' if 'Ord' in cs else 'Eq') + ' ' + names[v] for v, cs in constraints.items()]
    return ', '.join(shown) + ' => ' + body


TOKEN=re.compile(r'\s+|//[^\n]*|"(?:[^"\\\n]|\\.)*"|[0-9]+|[A-Za-z_][A-Za-z_0-9]*|::|->|==|!=|<=|>=|&&|\|\||\+\+|[(){}\[\]<>:.,;=|+*/%\-]')
ID=re.compile(r'[A-Za-z_][A-Za-z_0-9]*\Z')
KW=set('type let rec in fun if then else match with end true false'.split())
class Located(tuple):
    """A source expression with a parser offset; tuple behavior stays unchanged."""

class Parser:
    def __init__(self,s):
        self.public_types = set()
        self.derives = {}
        self.offsets = []
        self.match_sites = {}
        self.match_nodes = []
        self.ts=[]
        from flow_lexer import scan
        spans = scan(s)
        if spans is None:
            spans = []
            i = 0
            while i < len(s):
                m = TOKEN.match(s, i)
                if not m:
                    raise DiagramError(f'unexpected character at offset {i}: {s[i]!r}')
                spans.append((i, m.end() - i))
                i = m.end()
        for start, size in spans:
            t = s[start:start + size]
            if not t.isspace() and not t.startswith('//'):
                self.ts.append(t)
                self.offsets.append(start)
        self.ts.append('<EOF>'); self.offsets.append(len(s)); self.i=0
    def peek(self): return self.ts[self.i]
    def mark(self, node, index):
        if isinstance(node, Located): return node
        located = Located(node)
        located.offset = self.offsets[index]
        return located
    def take(self,t):
        if self.peek()==t: self.i+=1; return True
        return False
    def expect(self,t):
        if not self.take(t): raise DiagramError(f'at offset {self.offsets[self.i]}: expected {t}, got {self.peek()}')
    def name(self):
        t=self.peek()
        if not ID.fullmatch(t) or t in KW: raise DiagramError(f'at offset {self.offsets[self.i]}: expected name, got {t}')
        self.i+=1; return t
    def qualified_name(self):
        name = self.name()
        if self.take('::'):
            member = self.name()
            if not member[0].isupper():
                raise DiagramError('a qualified type or constructor must start with an uppercase letter')
            name += '::' + member
        return name

    def seq(self,fn,end):
        if self.take(end): return ()
        a=[fn()]
        while self.take(','): a.append(fn())
        self.expect(end); return tuple(a)
    def fields(self, parse_value, separator, *, shorthand=None, open_pattern=False):
        items = []
        seen = set()
        if self.take('}'):
            return (), False
        while True:
            if open_pattern and self.take('.'):
                self.expect('.'); self.expect('}')
                return tuple(items), True
            key = self.name()
            if key in seen:
                raise DiagramError(f'duplicate record field {key}')
            seen.add(key)
            if self.take(separator):
                value = parse_value()
            elif shorthand:
                value = (shorthand, key)
            else:
                raise DiagramError(f'expected {separator} after field {key}')
            items.append((key, value))
            if not self.take(','):
                self.expect('}')
                return tuple(items), False

    def list_items(self, parse_item):
        items = []
        if self.take(']'):
            return 'list', (), None
        while True:
            if self.take('.'):
                self.expect('.')
                tail = parse_item()
                self.expect(']')
                return 'list', tuple(items), tail
            items.append(parse_item())
            if not self.take(','):
                self.expect(']')
                return 'list', tuple(items), None

    def parameter(self):
        if not self.take('('):
            return self.name(), None
        name = self.name()
        self.expect(':')
        ty = self.ty()
        self.expect(')')
        return name, ty

    @staticmethod
    def lambdas(params, body):
        for name, ty in reversed(params):
            body = ('lam', name, body) if ty is None else ('lam', name, body, ty)
        return body

    def ty(self):
        left = self.type_atom()
        if self.take('->'):
            return '->', (left, self.ty())
        return left

    def type_atom(self):
        if self.take('['):
            item = self.ty()
            self.expect(']')
            return '#list', (item,)
        if self.take('{'):
            fields, _ = self.fields(self.ty, ':')
            return '{}', fields
        if self.take('('):
            a = self.ty()
            if self.take(','):
                a = ('Pair', (a, self.ty()))
            self.expect(')')
            return a
        n=self.qualified_name(); args=self.seq(self.ty,'>') if self.take('<') else (); return n,args
    def declaration(self):
        n=self.name(); ps=self.seq(self.name,'>') if self.take('<') else ()
        self.expect('='); self.take('|'); cs=[]
        while True:
            c=self.name(); ts=self.seq(self.ty,')') if self.take('(') else (); cs.append((c,ts))
            if not self.take('|'): break
        if self.take('deriving'):
            classes = [self.name()]
            while self.take(','):
                classes.append(self.name())
            if any(c not in CLASSES for c in classes) or len(set(classes)) != len(classes):
                raise DiagramError(f'type {n} can derive only Eq and Ord, each at most once')
            if 'Ord' in classes and 'Eq' not in classes:
                raise DiagramError(f'type {n} derives Ord without Eq; an order must agree with equality')
            self.derives[n] = frozenset(classes)
        self.expect(';'); return n,ps,tuple(cs)
    def parse(self):
        if self.i == 0 and os.environ.get('DIAGRAM_PARSER') == 'native':
            from flow_parser import parse
            tree = parse(self)
            if tree is not None:
                self.i = len(self.ts)
                return [], tree
        ds=[]
        while self.peek() == 'type' or self.ts[self.i:self.i+2] == ['pub', 'type']:
            public = self.take('pub')
            self.expect('type')
            declaration = self.declaration()
            ds.append(declaration)
            if public:
                self.public_types.add(declaration[0])
        e = ('lit', None) if self.public_types and self.peek() == '<EOF>' else self.expr()
        self.expect('<EOF>'); return ds,e
    def expr(self):
        # A `let ... in` chain is parsed in a loop and folded afterwards, so a
        # module with thousands of top-level definitions does not recurse.
        pending = []
        while self.peek() == 'let':
            start = self.i
            pending.append((start, self._let_head()))
        start = self.i
        raw = self._expr()
        result = self.mark(raw, start)
        if id(raw) in self.match_sites:
            self.match_sites[id(result)] = self.match_sites.pop(id(raw))
            self.match_nodes.append(result)
        for start, build in reversed(pending):
            result = self.mark(build(result), start)
        return result

    def _let_head(self):
        """Parse `let ... in` and return a function that builds the node from its body."""
        self.expect('let')
        rec = self.take('rec')
        if not rec and self.peek() in ('{', '('):
            pattern = self.pattern()
            if not structural_pattern(pattern):
                raise DiagramError('let requires a record or pair of bindings; use match for alternatives')
            self.expect('=')
            rhs = self.expr()
            self.expect('in')
            return lambda body: ('let_pattern', pattern, rhs, body)
        bindings = []
        while True:
            name = self.name()
            params = []
            while self.peek() != '=':
                params.append(self.parameter())
            self.expect('=')
            bindings.append((name, self.lambdas(params, self.expr())))
            if not rec or not self.take('and'):
                break
        self.expect('in')
        if len(bindings) == 1:
            return lambda body: ('let', name, bindings[0][1], body, rec)
        if len({n for n, _ in bindings}) != len(bindings):
            raise DiagramError('duplicate name in recursive group')
        group = tuple(bindings)
        return lambda body: ('letrec_group', group, body)

    def _expr(self):
        if self.take('fun'):
            args = [self.parameter()]
            while self.peek() != '->':
                args.append(self.parameter())
            self.expect('->')
            return self.lambdas(args, self.expr())
        if self.take('if'):
            c=self.expr(); self.expect('then'); a=self.expr(); self.expect('else'); return ('if',c,a,self.expr())
        if self.take('match'):
            offset = self.offsets[self.i-1]
            arm_offsets = []
            e=self.expr(); self.expect('with'); self.take('|'); cases=[]
            while True:
                arm_offsets.append(self.offsets[self.i])
                p=self.pattern(); self.expect('->'); cases.append((p,self.expr()))
                if not self.take('|'): break
            self.expect('end')
            expr = ('match', e, tuple(cases))
            self.match_sites[id(expr)] = offset, arm_offsets
            return expr
        return self.binary(0)
    def binary(self,minp):
        start = self.i
        return self.mark(self._binary(minp), start)

    def _binary(self,minp):
        x = self.call()
        precedence = {'||': 1, '&&': 2, '==': 3, '!=': 3, '<': 3, '<=': 3,
                      '>': 3, '>=': 3, '+': 4, '-': 4, '++': 4,
                      '*': 5, '/': 5, '%': 5}
        while self.peek() in precedence and precedence[self.peek()] >= minp:
            op = self.peek()
            op_index = self.i
            self.i += 1
            y = self.binary(precedence[op] + 1)
            x = self.binary_node(op_index, x, y)
        return x

    def binary_node(self, op_index, x, y):
        op = self.ts[op_index]
        operations = {'==': 'eq', '!=': 'eq', '<': 'lt', '<=': 'le',
                      '>': 'gt', '>=': 'ge', '+': 'add', '-': 'sub',
                      '++': 'concat',
                      '*': 'mul', '/': 'div_int', '%': 'mod_int'}
        if op == '&&':
            x = self.mark(('if', x, y, ('lit', False)), op_index)
        elif op == '||':
            x = self.mark(('if', x, ('lit', True), y), op_index)
        else:
            x = self.mark(('app', ('app', ('var', '#operator:'+operations[op]), x), y), op_index)
            if op == '!=':
                x = self.mark(('app', ('var', '#operator:not'), x), op_index)
        return x
    def call(self):
        start = self.i
        return self.mark(self._call(), start)

    def _call(self):
        if self.take('-'):
            return ('app', ('var','#operator:neg'), self.call())
        e = self.atom()
        while True:
            if self.take('('):
                args = self.seq(self.expr, ')')
                for arg in args or (('lit', None),):
                    e = ('app', e, arg)
            elif self.take('.'):
                label = self.name()
                e = ('var', e[1] + '.' + label) if e[0]=='var' else ('field', e, label)
            else:
                return e
    def atom(self):
        start = self.i
        return self.mark(self._atom(), start)

    def _atom(self):
        if self.take('['): return self.list_items(self.expr)
        if self.take('{'):
            tok = self.peek()
            if tok == '}' or (ID.fullmatch(tok) and tok not in KW and self.ts[self.i+1] in ('=', ',', '}')):
                items, _ = self.fields(self.expr, '=', shorthand='var')
                return 'record', items
            base = self.expr()
            self.expect('with')
            if self.peek() == '}':
                raise DiagramError('record update requires at least one field')
            items, _ = self.fields(self.expr, '=', shorthand='var')
            return 'update', base, items
        if self.take('('):
            if self.take(')'): return ('lit',None)
            a=self.expr()
            if self.take(','): a=('pair',a,self.expr())
            if self.take(':'): a=('annotate',a,self.ty())
            self.expect(')'); return a
        t=self.peek()
        if t.isdigit() or t.startswith('"') or t in ('true','false'):
            self.i+=1; return ('lit',json.loads(t) if not t.isdigit() else int(t))
        return ('var',self.qualified_name())
    def pattern(self):
        if self.take('['): return self.list_items(self.pattern)
        if self.take('{'):
            fields, opened = self.fields(self.pattern, '=', shorthand='bind', open_pattern=True)
            return ('record', fields, opened)
        if self.take('_'): return ('wild',)
        if self.take('('):
            if self.take(')'): return ('lit',None)
            a=self.pattern(); self.expect(','); b=self.pattern(); self.expect(')'); return ('pair',a,b)
        t=self.peek()
        if t.isdigit() or t.startswith('"') or t in ('true','false'):
            self.i+=1; return ('lit',json.loads(t) if not t.isdigit() else int(t))
        n=self.qualified_name()
        if '::' in n or n[0].isupper(): return ('ctor',n,self.seq(self.pattern,')') if self.take('(') else ())
        return ('bind',n)


class ListValue:
    def __iter__(self):
        node = self
        while isinstance(node, Cons):
            yield node.head
            node = node.tail


@dataclass(frozen=True, slots=True)
class Cons(ListValue):
    head: object
    tail: ListValue


EMPTY_LIST = ListValue()


@dataclass(frozen=True)
class Data:
    name: str | NominalName
    fields: tuple
    rank: int = field(default=0, compare=False)
@dataclass
class Closure:
    arg: str
    body: tuple
    env: dict
@dataclass(frozen=True)
class Builtin:
    fn: object
    arity: int
    args: tuple=()
    def call(self,x):
        a=self.args+(x,); return self.fn(*a) if len(a)==self.arity else Builtin(self.fn,self.arity,a)


def compare_values(left, right):
    """Three-way structural comparison (-1, 0, 1) for values of an Eq/Ord type.

    The type checker admits only comparable types, so functions and opaque
    values never reach here. Lists, pairs, records and data compare
    lexicographically; records by label; data by constructor position, then
    fields. Iterative, so long lists do not use the host stack.
    """
    pending = [(left, right)]
    while pending:
        a, b = pending.pop()
        if a is b:
            continue
        kind = type(a)
        if kind is bool or kind is int or kind is str:
            if a != b:
                return -1 if a < b else 1
        elif a is None:
            continue
        elif kind is tuple:
            pending.append((a[1], b[1]))
            pending.append((a[0], b[0]))
        elif isinstance(a, ListValue):
            if a is EMPTY_LIST or b is EMPTY_LIST:
                if a is not b:
                    return -1 if a is EMPTY_LIST else 1
                continue
            pending.append((a.tail, b.tail))
            pending.append((a.head, b.head))
        elif kind is Record:
            left_fields, right_fields = dict(a.fields), dict(b.fields)
            for label in sorted(left_fields, reverse=True):
                pending.append((left_fields[label], right_fields[label]))
        elif kind is Data:
            if a.rank != b.rank:
                return -1 if a.rank < b.rank else 1
            for pair in reversed(tuple(zip(a.fields, b.fields))):
                pending.append(pair)
        else:
            raise DiagramError('values of this type cannot be compared')
    return 0


def _check_range(value, low, high, name):
    if not low <= value <= high:
        raise DiagramError(f'{name} overflow: {value} is outside [{low}, {high}]')
    return value


INT64_MIN, INT64_MAX = -(1 << 63), (1 << 63) - 1
WORD64_MODULUS = 1 << 64


def _int64_ops():
    """Int64: a checked subset of Int. Results outside the range are errors."""
    def checked(fn):
        return lambda *xs: _check_range(fn(*xs), INT64_MIN, INT64_MAX, 'Int64')
    def quotient(fn):
        def run(a, b):
            if b == 0:
                raise DiagramError('integer division by zero')
            return _check_range(fn(a, b), INT64_MIN, INT64_MAX, 'Int64')
        return run
    return {
        'from_int': (('Int',), 'Int64', checked(lambda a: a)),
        'to_int': (('Int64',), 'Int', lambda a: a),
        'add': (('Int64', 'Int64'), 'Int64', checked(operator.add)),
        'sub': (('Int64', 'Int64'), 'Int64', checked(operator.sub)),
        'mul': (('Int64', 'Int64'), 'Int64', checked(operator.mul)),
        'neg': (('Int64',), 'Int64', checked(operator.neg)),
        'div': (('Int64', 'Int64'), 'Int64', quotient(operator.floordiv)),
        'mod': (('Int64', 'Int64'), 'Int64', quotient(operator.mod)),
        'min': ((), 'Int64', INT64_MIN),
        'max': ((), 'Int64', INT64_MAX),
    }


def _word64_ops():
    """Word64: integers modulo 2^64, represented in [0, 2^64)."""
    def modular(fn):
        return lambda *xs: fn(*xs) % WORD64_MODULUS
    def quotient(fn):
        def run(a, b):
            if b == 0:
                raise DiagramError('integer division by zero')
            return fn(a, b)
        return run
    return {
        'from_int': (('Int',), 'Word64', modular(lambda a: a)),
        'to_int': (('Word64',), 'Int', lambda a: a),
        'add': (('Word64', 'Word64'), 'Word64', modular(operator.add)),
        'sub': (('Word64', 'Word64'), 'Word64', modular(operator.sub)),
        'mul': (('Word64', 'Word64'), 'Word64', modular(operator.mul)),
        'neg': (('Word64',), 'Word64', modular(operator.neg)),
        'div': (('Word64', 'Word64'), 'Word64', quotient(operator.floordiv)),
        'mod': (('Word64', 'Word64'), 'Word64', quotient(operator.mod)),
        'max': ((), 'Word64', WORD64_MODULUS - 1),
    }


def flat_shape(ts):
    if not ts: return UNIT
    if len(ts)==1: return Ty(ts[0])
    return pair(Ty(ts[0]),flat_shape(ts[1:]))
def boundary_types(t, allowed):
    if t == UNIT:
        return ()
    if isinstance(t, RecordType):
        if t.tail is not None:
            raise DiagramError('graph boundary needs a closed record type')
        return tuple(leaf for _, field in t.fields for leaf in boundary_types(field, allowed))
    if isinstance(t, Ty):
        if t.name == 'Pair' and len(t.args) == 2:
            return boundary_types(t.args[0], allowed) + boundary_types(t.args[1], allowed)
        if t.name in allowed and not t.args:
            return (t.name,)
    raise DiagramError(f'unsupported graph boundary type {pretty(t)}')


def flatten(t,x):
    if isinstance(t, RecordType):
        values = dict(x.fields) if isinstance(x, Record) else x
        if t.tail is not None or type(values) is not dict or set(values) != {k for k, _ in t.fields}:
            raise DiagramError('record argument does not match boundary fields')
        return tuple(v for k, field in t.fields for v in flatten(field, values[k]))
    if t==UNIT:
        if x is not None: raise DiagramError('unit argument must be ()')
        return ()
    if t.name=='Pair':
        if not isinstance(x,tuple) or len(x)!=2: raise DiagramError('pair argument must contain exactly two values')
        return flatten(t.args[0],x[0])+flatten(t.args[1],x[1])
    return (x,)
def unflatten(t,it):
    if isinstance(t, RecordType):
        if t.tail is not None:
            raise DiagramError('graph boundary needs a closed record type')
        return Record(tuple((k, unflatten(field, it)) for k, field in t.fields))
    if t==UNIT: return None
    if t.name=='Pair': return tuple(unflatten(a,it) for a in t.args)
    return next(it)

@dataclass(frozen=True)
class Morphism:
    graph: Diagram
    source: Ty
    target: Ty
    def __post_init__(self):
        d=self.graph.validate()
        if any(p.type not in ('Int','Bool','Text') for p in d.inputs+d.outputs+tuple(p for n in d.nodes for p in n.outputs)) or d.orders or any(f.locations for f in d.effects().values()):
            raise DiagramError('only pure Int/Bool/Text diagrams can enter unrestricted functional language')
        if boundary_types(self.source, ('Int','Bool','Text')) != d.domain or boundary_types(self.target, ('Int','Bool','Text')) != d.codomain:
            raise DiagramError('morphism shape does not match diagram boundary')
    @staticmethod
    def import_diagram(d):
        return Morphism(d,flat_shape(d.domain),flat_shape(d.codomain))
    def then(self,g):
        if self.target!=g.source: raise DiagramError('morphism shape mismatch')
        return Morphism(self.graph.then(g.graph),self.source,g.target)
    def tensor(self,g): return Morphism(self.graph.tensor(g.graph),pair(self.source,g.source),pair(self.target,g.target))
    def run(self,x): return unflatten(self.target,iter(Machine(self.graph,flatten(self.source,x)).run()))
    def optimize(self): return Morphism(optimize(self.graph),self.source,self.target)


@dataclass(frozen=True)
class Plan:
    """Copyable *code*, not copyable permission or running computation.

    The pure functional frontend can construct and inspect plans. Execution
    requires a separate, explicitly supplied Machine world and linear inputs.
    The latent footprint is derived from the validated graph, not user claims.
    """
    graph: Diagram
    source: Ty
    target: Ty

    def __post_init__(self):
        d = self.graph.validate()
        if boundary_types(self.source, TYPES) != d.domain or boundary_types(self.target, TYPES) != d.codomain:
            raise DiagramError('plan shape does not match diagram boundary')

    @staticmethod
    def import_diagram(d):
        return Plan(d, flat_shape(d.domain), flat_shape(d.codomain))

    def then(self, other):
        if self.target != other.source: raise DiagramError('plan shape mismatch')
        return Plan(self.graph.then(other.graph), self.source, other.target)

    def tensor(self, other):
        return Plan(self.graph.tensor(other.graph), pair(self.source, other.source), pair(self.target, other.target))

    def footprint(self):
        nodes = self.graph.effects().values()
        return Footprint(frozenset().union(*(f.reads for f in nodes)),
                         frozenset().union(*(f.writes for f in nodes)))

    def effects(self):
        fs = tuple(self.graph.effects().values())
        return {'reads': sorted(set().union(*(f.reads for f in fs)), key=repr),
                'writes': sorted(set().union(*(f.writes for f in fs)), key=repr),
                'domain': self.graph.domain, 'codomain': self.graph.codomain}

    def machine(self, inputs, world):
        """Trusted host boundary. No equivalent unrestricted source builtin."""
        return Machine(self.graph, inputs, world)


def setup(decls, diagrams, *, public_names=None, interfaces=None, derives=None):
    inf=Infer(); env={}; vals={}; ctors={}; arities={**{t:0 for t in TYPES},'Unit':0,'Int64':0,'Word64':0,'Pair':2,'Hom':2,'Plan':2,'#list':1,'->':2}
    def mono(name,t,v): env[name]=Scheme(frozenset(),t); vals[name]=v
    def poly(name,t,v): env[name]=Scheme(frozenset(free(t)),t); vals[name]=v
    def arrows(*ts):
        t=ts[-1]
        for a in reversed(ts[:-1]): t=arrow(a,t)
        return t
    for n,fn in [('add',lambda a,b:a+b),('sub',lambda a,b:a-b),('mul',lambda a,b:a*b)]: mono(n,arrows(INT,INT,INT),Builtin(fn,2))
    for n, fn in [('lt_int', operator.lt), ('le_int', operator.le),
                  ('gt_int', operator.gt), ('ge_int', operator.ge)]:
        mono(n, arrows(INT, INT, BOOL), Builtin(fn, 2))
    def quotient(op):
        def run(a, b):
            if b == 0: raise DiagramError('integer division by zero')
            return op(a, b)
        return Builtin(run, 2)
    mono('div_int', arrows(INT, INT, INT), quotient(operator.floordiv))
    mono('mod_int', arrows(INT, INT, INT), quotient(operator.mod))
    mono('eq_int',arrows(INT,INT,BOOL),Builtin(lambda a,b:a==b,2)); mono('neg',arrow(INT,INT),Builtin(lambda a:-a,1)); mono('not',arrow(BOOL,BOOL),Builtin(lambda a:not a,1))
    a,b,c,d=(inf.fresh() for _ in range(4))
    poly('fst',arrow(pair(a,b),a),Builtin(lambda x:x[0],1)); poly('snd',arrow(pair(a,b),b),Builtin(lambda x:x[1],1))
    poly('run',arrows(hom(a,b),a,b),Builtin(lambda f,x:f.run(x),2))
    poly('compose',arrows(hom(a,b),hom(b,c),hom(a,c)),Builtin(lambda f,g:f.then(g),2))
    poly('tensor',arrows(hom(a,b),hom(c,d),hom(pair(a,c),pair(b,d))),Builtin(lambda f,g:f.tensor(g),2))
    poly('optimize',arrow(hom(a,b),hom(a,b)),Builtin(lambda f:f.optimize(),1))
    poly('as_plan',arrow(hom(a,b),plan_type(a,b)),Builtin(lambda f:Plan(f.graph,f.source,f.target),1))
    poly('compose_plan',arrows(plan_type(a,b),plan_type(b,c),plan_type(a,c)),Builtin(lambda f,g:f.then(g),2))
    poly('tensor_plan',arrows(plan_type(a,b),plan_type(c,d),plan_type(pair(a,c),pair(b,d))),Builtin(lambda f,g:f.tensor(g),2))
    poly('plan_effects',arrow(plan_type(a,b),TEXT),Builtin(lambda f:json.dumps(f.effects(),sort_keys=True),1))
    mono('upper',arrow(TEXT,TEXT),Builtin(str.upper,1))
    mono('reverse',arrow(TEXT,TEXT),Builtin(lambda value:value[::-1],1))
    mono('concat',arrows(TEXT,TEXT,TEXT),Builtin(lambda left,right:left+right,2))
    mono('eq_text',arrows(TEXT,TEXT,BOOL),Builtin(lambda left,right:left==right,2))
    mono('length',arrow(TEXT,INT),Builtin(len,1))
    mono('char_at',arrows(TEXT,INT,TEXT),Builtin(
        lambda value,index: value[index:index+1] if 0 <= index < len(value) else '',2))
    mono('codepoint_at',arrows(TEXT,INT,INT),Builtin(
        lambda value,index: ord(value[index]) if 0 <= index < len(value) else -1,2))
    mono('to_text',arrow(INT,TEXT),Builtin(decimal_text,1))
    for op in ('add','sub','mul','neg','not','eq_int','lt_int','le_int','gt_int','ge_int','div_int','mod_int','concat'):
        env['#operator:'+op], vals['#operator:'+op] = env[op], vals[op]
    # == and the order operators are class-constrained: Eq a => a -> a -> Bool.
    def constrained(cls):
        v = inf.fresh()
        inf.classes[v.id] = CLASSES[cls]
        return v
    # Int, Int64, Word64, Text and Bool compare directly; Python's order on
    # int, str (code points) and bool is the Diagram order. Both operands have
    # the same type, so checking one is enough.
    def comparison(direct, three_way):
        def run(a, b):
            kind = type(a)
            if kind is int or kind is str or kind is bool:
                return direct(a, b)
            return three_way(compare_values(a, b))
        return run
    comparisons = {'eq': ('Eq', comparison(operator.eq, lambda c: c == 0)),
                   'lt': ('Ord', comparison(operator.lt, lambda c: c < 0)),
                   'le': ('Ord', comparison(operator.le, lambda c: c <= 0)),
                   'gt': ('Ord', comparison(operator.gt, lambda c: c > 0)),
                   'ge': ('Ord', comparison(operator.ge, lambda c: c >= 0))}
    for op, (cls, fn) in comparisons.items():
        v = constrained(cls)
        poly('#operator:' + op, arrows(v, v, BOOL), Builtin(fn, 2))
    v = constrained('Ord')
    poly('compare', arrows(v, v, INT), Builtin(compare_values, 2))
    for record_name, table in (('int64', _int64_ops()), ('word64', _word64_ops())):
        field_types, field_values = [], []
        for label, (params, result, fn) in table.items():
            t = Ty(result)
            for param in reversed(params):
                t = arrow(Ty(param), t)
            field_types.append((label, t))
            field_values.append((label, fn if not params else Builtin(fn, len(params))))
        mono(record_name, record_type(field_types), Record(tuple(field_values)))
    tensor_scheme = env['tensor_plan']
    env['tensor_plan'] = Scheme(tensor_scheme.vars, tensor_scheme.type, 'tensor_plan')
    for n,m in diagrams.items():
        if n in env: raise DiagramError(f'duplicate imported name {n}')
        if isinstance(m,Plan):
            mono(n,plan_type(m.source,m.target),m)
            env[n] = Scheme(frozenset(), env[n].type, m.footprint())
        else:
            if not isinstance(m,Morphism): m=Morphism.import_diagram(m)
            mono(n,hom(m.source,m.target),m)
    inf.type_names = dict(public_names or {})
    for alias, definitions in (interfaces or {}).items():
        for definition in definitions.values():
            qualified = f'{alias}::{definition.name.local}'
            inf.type_names[qualified] = definition.name
            if definition.classes:
                inf.derived[definition.name] = definition.classes
            arities[qualified] = definition.arity
            for local, constructor in definition.constructors.items():
                name = f'{alias}::{local}'
                # Variables in an imported constructor belong to its original
                # inference run. Instantiate them before adding a local scheme.
                t = inf.instance(Scheme(frozenset(free(constructor.type)), constructor.type))
                poly(name, t, constructor.value())
                ctors[name] = (env[name], constructor.arity)
                vals['#ctor:' + name] = constructor.tag
    for n,ps,cs in decls:
        if n in arities or not n[0].isupper() or len(set(ps))!=len(ps): raise DiagramError(f'invalid type declaration {n}')
        arities[n]=len(ps)
    inf.arities = arities
    derives = derives or {}
    for n,ps,cs in decls:
        if n in derives:
            inf.derived[inf.type_names.get(n, n)] = derives[n]
    for n,ps,cs in decls:
        variables={p:inf.fresh() for p in ps}
        owner = inf.type_names.get(n, n)
        result = Ty(owner, tuple(variables.values()))
        for rank,(c,ts) in enumerate(cs):
            if c in env or not c[0].isupper(): raise DiagramError(f'invalid or duplicate constructor {c}')
            args = tuple(inf.annotation(t, variables) for t in ts)
            t = arrows(*args, result)
            if isinstance(owner, NominalName):
                tag = NominalName(owner.revision, owner.module, c)
                v = Constructor(tag, t, len(args), rank).value()
                vals['#ctor:' + c] = tag
            else:
                v = Builtin(lambda *xs,c=c,rank=rank: Data(c,xs,rank),len(args)) if args else Data(c,(),rank)
            poly(c,t,v); ctors[c]=(env[c],len(args))
        for cls in sorted(derives.get(n, ())):
            # Derived instances hold when the type parameters have the class,
            # as in Haskell: Eq a => Eq (Tree a). Check every field under that
            # assumption, using variables separate from the constructor schemes.
            assumed = {p: inf.fresh() for p in ps}
            for v in assumed.values():
                inf.classes[v.id] = CLASSES[cls]
            for c, ts in cs:
                for field_ast in ts:
                    try:
                        inf.require(cls, inf.annotation(field_ast, assumed))
                    except DiagramError as error:
                        raise DiagramError(f'cannot derive {cls} for {n}: constructor {c}: {error}') from error
    return inf,env,vals,ctors


def match(p, x, env=None):
    tag=p[0]
    if tag=='wild': return {}
    if tag=='bind': return {p[1]:x}
    if tag=='lit': return {} if type(p[1]) is type(x) and p[1]==x else None
    if tag=='pair':
        if not isinstance(x,tuple) or len(x)!=2: return None
        ps,vs=p[1:],x
    elif tag == 'list':
        if not isinstance(x, ListValue):
            return None
        ps = list(p[1])
        vs = []
        for _ in ps:
            if not isinstance(x, Cons):
                return None
            vs.append(x.head)
            x = x.tail
        if p[2] is None:
            if x is not EMPTY_LIST: return None
        else:
            ps.append(p[2]); vs.append(x)
    elif tag == 'record':
        if not isinstance(x, Record):
            return None
        values = dict(x.fields)
        if not p[2] and len(p[1]) != len(values):
            return None
        if any(key not in values for key, _ in p[1]):
            return None
        ps = [pat for _, pat in p[1]]
        vs = [values[key] for key, _ in p[1]]
    else:
        expected = env.get('#ctor:' + p[1], p[1]) if env is not None else p[1]
        if not isinstance(x,Data) or expected!=x.name or len(p[2])!=len(x.fields): return None
        ps,vs=p[2],x.fields
    out={}
    for q,v in zip(ps,vs):
        m=match(q,v,env)
        if m is None: return None
        out.update(m)
    return out


class Scope:
    """A persistent lexical environment: one frame of bindings over a parent.

    Extending a scope is O(1) and never copies the enclosing bindings, so calls
    and closures cost the same however many names are in scope. Chains are
    flattened every FLATTEN levels to keep lookups short in long let chains.
    A frame with one binding stores it inline instead of in a dict.
    """
    __slots__ = ('key', 'value', 'names', 'parent', 'depth', 'root')
    FLATTEN = 24
    _MISSING = object()
    _RAISE = object()

    def __init__(self, names, parent=None):
        self.key = self.value = None
        self.names = names
        self.parent = parent
        if parent is None:
            self.depth = 0
            self.root = names
        else:
            self.depth = parent.depth + 1
            self.root = parent.root

    @classmethod
    def of(cls, env):
        return env if isinstance(env, Scope) else cls(env if isinstance(env, dict) else dict(env))

    def child(self, names):
        """Return a scope binding `names` over this one; never mutates self."""
        if not names:
            return self
        if self.depth >= self.FLATTEN:
            flat = self.flat()
            flat.update(names)
            return Scope(flat)
        if len(names) == 1:
            scope = Scope(None, self)
            (scope.key, scope.value), = names.items()
            return scope
        return Scope(dict(names), self)

    def bind(self, key, value):
        """Return a scope with one extra binding."""
        if self.depth >= self.FLATTEN:
            flat = self.flat()
            flat[key] = value
            return Scope(flat)
        scope = Scope(None, self)
        scope.key = key
        scope.value = value
        return scope

    def recursive(self, names):
        """A fresh scope whose bindings are filled in after closures capture it."""
        if self.depth >= self.FLATTEN:
            return Scope({**self.flat(), **dict.fromkeys(names)})
        return Scope(dict.fromkeys(names), self)

    def fill(self, bindings):
        self.names.update(bindings)

    def lookup(self, key, default=_RAISE):
        scope = self
        while scope is not None:
            names = scope.names
            if names is None:
                if scope.key == key:
                    return scope.value
            elif key in names:
                return names[key]
            scope = scope.parent
        if default is Scope._RAISE:
            raise KeyError(key)
        return default

    def flat(self):
        frames = []
        scope = self
        while scope is not None:
            frames.append(scope)
            scope = scope.parent
        result = {}
        for scope in reversed(frames):
            if scope.names is None:
                result[scope.key] = scope.value
            else:
                result.update(scope.names)
        return result

    # Read-only mapping protocol, for lookup_path, match and host callers.
    def __getitem__(self, key):
        return self.lookup(key)

    def __contains__(self, key):
        return self.lookup(key, Scope._MISSING) is not Scope._MISSING

    def get(self, key, default=None):
        return self.lookup(key, default)

    def keys(self):
        return self.flat().keys()

    def __iter__(self):
        return iter(self.flat())

    def __len__(self):
        return len(self.flat())

    def items(self):
        return self.flat().items()


def match_failure(node):
    """Runtime message for a match with no applicable arm, located when known."""
    where = getattr(node, 'where', None)
    return f'{where}: non-exhaustive match' if where else 'non-exhaustive match'


def extend(env, names):
    """Bind `names` over a closure environment without copying it."""
    return Scope.of(env).child(names)


def check_fuel(fuel):
    """Fuel is opt-in: None runs without a step bound."""
    if fuel is not None and (type(fuel) is not int or fuel < 1):
        raise DiagramError('fuel must be a positive integer or omitted')
    return fuel


# Continuation frame kinds for the reference evaluator.
_IF, _APP_FN, _APP_ARG, _PAIR_L, _PAIR_R, _LIST, _RECORD, _FIELD, _UPDATE_BASE, \
    _UPDATE, _LETREC, _LET_PATTERN, _LET, _MATCH = range(14)


class Evaluator:
    """Reference interpreter for the checked functional tree.

    Control lives in an explicit continuation stack, so non-tail recursion is
    bounded by memory rather than the Python stack. `fuel=None` is unbounded;
    a positive integer charges one step each time an expression is entered.
    """

    def __init__(self, fuel=None):
        self.fuel = check_fuel(fuel)

    def eval(self, e, env):
        env = Scope.of(env)
        fuel = self.fuel
        stack = []
        push = stack.append
        try:
            while True:
                # Evaluate expression e in env until it yields a value.
                if fuel is not None:
                    fuel -= 1
                    if fuel < 0:
                        raise DiagramError('evaluation fuel exhausted')
                tag = e[0]
                if tag == 'lit':
                    value = e[1]
                elif tag == 'var':
                    name = e[1]
                    value = env.lookup(name, Scope._MISSING) if '.' not in name else Scope._MISSING
                    if value is Scope._MISSING:
                        value, labels = lookup_path(name, env)
                        for label in labels:
                            value = value.get(label)
                elif tag == 'app':
                    push((_APP_FN, e[2], env))
                    e = e[1]
                    continue
                elif tag == 'if':
                    push((_IF, e, env))
                    e = e[1]
                    continue
                elif tag == 'lam':
                    value = Closure(e[1], e[2], env)
                elif tag == 'let':
                    if e[4]:
                        # `let rec`: the function closes over a scope that will hold itself.
                        env = env.recursive((e[1],))
                    push((_LET, e, env))
                    e = e[2]
                    continue
                elif tag == 'match':
                    push((_MATCH, e, env))
                    e = e[1]
                    continue
                elif tag == 'annotate':
                    e = e[1]
                    continue
                elif tag == 'pair':
                    push((_PAIR_L, e[2], env))
                    e = e[1]
                    continue
                elif tag == 'list':
                    items = e[1]
                    if items:
                        push((_LIST, e, env, 0, []))
                        e = items[0]
                        continue
                    if e[2] is not None:
                        push((_LIST, e, env, 0, []))
                        e = e[2]
                        continue
                    value = EMPTY_LIST
                elif tag == 'record':
                    fields = e[1]
                    if fields:
                        push((_RECORD, e, env, []))
                        e = fields[0][1]
                        continue
                    value = Record(())
                elif tag == 'field':
                    push((_FIELD, e[2]))
                    e = e[1]
                    continue
                elif tag == 'update':
                    push((_UPDATE_BASE, e, env))
                    e = e[1]
                    continue
                elif tag == 'let_pattern':
                    push((_LET_PATTERN, e, env))
                    e = e[2]
                    continue
                elif tag == 'letrec_group':
                    group = e[1]
                    scope = env.recursive([name for name, _ in group])
                    push((_LETREC, e, scope, []))
                    e, env = group[0][1], scope
                    continue
                else:
                    raise AssertionError(tag)

                # Deliver the value to pending continuations.
                while True:
                    if not stack:
                        return value
                    frame = stack.pop()
                    kind = frame[0]
                    if kind == _APP_FN:
                        push((_APP_ARG, value))
                        e, env = frame[1], frame[2]
                        break
                    if kind == _APP_ARG:
                        f = frame[1]
                        if isinstance(f, Builtin):
                            value = f.call(value)
                            continue
                        if not isinstance(f, Closure):
                            raise DiagramError('not a function')
                        e = f.body
                        env = Scope.of(f.env).bind(f.arg, value)
                        break
                    if kind == _IF:
                        node, env = frame[1], frame[2]
                        e = node[2] if value else node[3]
                        break
                    if kind == _LET:
                        node, env = frame[1], frame[2]
                        if node[4]:
                            env.fill({node[1]: value})
                        else:
                            env = env.bind(node[1], value)
                        e = node[3]
                        break
                    if kind == _MATCH:
                        node, env = frame[1], frame[2]
                        for p, body in node[2]:
                            bindings = match(p, value, env)
                            if bindings is not None:
                                env = env.child(bindings)
                                e = body
                                break
                        else:
                            raise DiagramError(match_failure(node))
                        break
                    if kind == _PAIR_L:
                        push((_PAIR_R, value))
                        e, env = frame[1], frame[2]
                        break
                    if kind == _PAIR_R:
                        value = (frame[1], value)
                        continue
                    if kind == _LIST:
                        node, env, index, items = frame[1], frame[2], frame[3], frame[4]
                        count = len(node[1])
                        if index < count:
                            items.append(value)
                            index += 1
                            if index < count:
                                push((_LIST, node, env, index, items))
                                e = node[1][index]
                                break
                            if node[2] is not None:
                                push((_LIST, node, env, index + 1, items))
                                e = node[2]
                                break
                            tail = EMPTY_LIST
                        else:
                            tail = value
                        for item in reversed(items):
                            tail = Cons(item, tail)
                        value = tail
                        continue
                    if kind == _RECORD:
                        node, env, values = frame[1], frame[2], frame[3]
                        values.append(value)
                        fields = node[1]
                        if len(values) < len(fields):
                            push(frame)
                            e = fields[len(values)][1]
                            break
                        value = Record(tuple((key, v) for (key, _), v in zip(fields, values)))
                        continue
                    if kind == _FIELD:
                        value = value.get(frame[1])
                        continue
                    if kind == _UPDATE_BASE:
                        node, env = frame[1], frame[2]
                        if node[2]:
                            push((_UPDATE, node, env, value, []))
                            e = node[2][0][1]
                            break
                        value = value.updated(())
                        continue
                    if kind == _UPDATE:
                        node, env, base, values = frame[1], frame[2], frame[3], frame[4]
                        values.append(value)
                        fields = node[2]
                        if len(values) < len(fields):
                            push(frame)
                            e = fields[len(values)][1]
                            break
                        value = base.updated((key, v) for (key, _), v in zip(fields, values))
                        continue
                    if kind == _LET_PATTERN:
                        node, env = frame[1], frame[2]
                        bindings = match(node[1], value, env)
                        if bindings is None:
                            raise DiagramError('value does not match let pattern')
                        env = env.child(bindings)
                        e = node[3]
                        break
                    if kind == _LETREC:
                        node, scope, values = frame[1], frame[2], frame[3]
                        values.append(value)
                        group = node[1]
                        if len(values) < len(group):
                            push(frame)
                            e, env = group[len(values)][1], scope
                            break
                        scope.fill({name: v for (name, _), v in zip(group, values)})
                        e, env = node[2], scope
                        break
                    raise AssertionError(kind)
        finally:
            self.fuel = fuel


def check(source,diagrams=None):
    from modules import prepare
    unit = prepare(source, diagrams)
    return unit.type, unit.expr, unit.values

def execute(source,diagrams=None,fuel=None):
    t,e,vals=check(source,diagrams)
    return t,Evaluator(check_fuel(fuel)).eval(e,vals)

def encode(x):
    """Convert a functional value to JSON data without using the host stack."""
    result = [None]
    list_next = object()
    pending = [(x, result, 0)]
    while pending:
        value, parent, key = pending.pop()
        if value is list_next:
            iterator, encoded = parent, key
            try:
                item = next(iterator)
            except StopIteration:
                continue
            index = len(encoded)
            encoded.append(None)
            pending.append((list_next, iterator, encoded))
            pending.append((item, encoded, index))
        elif isinstance(value, ListValue):
            encoded = []
            parent[key] = encoded
            pending.append((list_next, iter(value), encoded))
        elif isinstance(value, Record):
            encoded = {}
            parent[key] = encoded
            pending.extend((item, encoded, name) for name, item in reversed(value.fields))
        elif isinstance(value, Data):
            fields = [None] * len(value.fields)
            parent[key] = {'constructor': str(value.name), 'fields': fields}
            pending.extend((value.fields[index], fields, index)
                           for index in range(len(value.fields) - 1, -1, -1))
        elif isinstance(value, tuple):
            encoded = [None] * len(value)
            parent[key] = encoded
            pending.extend((value[index], encoded, index)
                           for index in range(len(value) - 1, -1, -1))
        elif isinstance(value, Plan):
            parent[key] = {'plan': value.graph.name,
                           'type': pretty(plan_type(value.source, value.target)),
                           'effects': value.effects(), 'graph': value.graph.serialize()}
        elif isinstance(value, Morphism):
            parent[key] = {'morphism': value.graph.name,
                           'type': pretty(hom(value.source, value.target)),
                           'graph': value.graph.serialize()}
        elif isinstance(value, (Closure, Builtin)):
            parent[key] = '<function>'
        else:
            parent[key] = value
    return result[0]
