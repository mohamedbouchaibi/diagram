#!/usr/bin/env python3
"""Command-line interface for the diagram language prototype."""
from __future__ import annotations
import argparse
from dataclasses import asdict
import json
from pathlib import Path as DiskPath
import re
import sys
from core import DiagramError, Permit, Path, File, Machine, optimize, LANGUAGE_VERSION
from modules import compile_file, ModuleLoader, split_imports
from effects import Cell, Outcome, Fragment
from permissions import Rights, Authority
from scalar import decimal_int, exact_json


def load_inputs(d, raw, vfs):
    vals = json.loads(raw)
    if not isinstance(vals, list) or len(vals) != len(d.inputs):
        raise DiagramError(f'--args must be a JSON array of {len(d.inputs)} values')
    result = []
    for t, value in zip(d.domain, vals):
        if t == 'Permit':
            if not isinstance(value, dict) or set(value) != {'permit'} or not isinstance(value['permit'], str) or not value['permit']:
                raise DiagramError('a Permit input must be {"permit":"unique-token"}')
            result.append(Permit(value['permit']))
        elif t == 'Path':
            if not isinstance(value, str) or value not in vfs:
                raise DiagramError(f'Path must name a file in the virtual filesystem: {value!r}')
            result.append(Path(value, vfs[value]))
        elif t == 'Cell':
            if type(value) is not str: raise DiagramError('Cell input must be a cell-name string')
            result.append(Cell(value))
        elif t == 'Outcome':
            if not isinstance(value, dict): raise DiagramError('Outcome input must be a JSON object')
            try: result.append(Outcome(**value))
            except TypeError as e: raise DiagramError('invalid Outcome input') from e
        elif t in ('Rights', 'Authority'):
            raise DiagramError('CLI cannot import protected capabilities; allocate them in the program')
        elif t == 'File':
            raise DiagramError('CLI cannot mint a File; obtain it by opening a Permit')
        else:
            result.append(value)
    return result


def encode(v):
    if isinstance(v, Rights):
        return {'type':'Rights','shares':[{'name':s.name,'generation':s.generation,
                 'numerator':s.amount.numerator,'denominator':s.amount.denominator} for s in v.shares]}
    if isinstance(v, Authority):
        return {'type':'Authority','keys':v.keys}
    if isinstance(v, (Permit, Path, File, Cell, Outcome)):
        return {'type': type(v).__name__, **asdict(v)}
    raise TypeError(f'not JSON serializable: {v!r}')


def show(value):
    print(exact_json(value, indent=2, default=encode, ensure_ascii=True))


def load_flow_program(source, name=None, *, artifact=True):
    """Compile source or load a checked flow artifact for compiler stages."""
    if source.endswith('.df'):
        if name is not None:
            raise DiagramError('a .df flow function takes no definition name')
        from flow_functional import compile_unit
        return compile_unit(ModuleLoader.for_file(source).functional(source))
    if source.endswith('.cat'):
        if not name:
            raise DiagramError('a .cat flow diagram needs a definition name')
        from flow_graph import compile_graph
        diagrams = compile_file(source)
        if name not in diagrams:
            raise DiagramError(f'unknown diagram {name}')
        return compile_graph(diagrams[name])
    if not artifact:
        raise DiagramError('flow-build expects a .df or .cat source')
    if name is not None:
        raise DiagramError('a flow artifact takes no definition name')
    from flow_ir import Program
    return Program.loads(DiskPath(source).read_bytes())


def pattern_warnings(loader, unit):
    """Match coverage issues in the project's own modules, not the standard library."""
    units = {id(dep): dep for dep in (*loader.units.values(), unit)}
    issues = (issue for dep in units.values() for issue in dep.pattern_issues
              if not issue['module'].startswith('@std/'))
    return sorted(issues, key=lambda issue: (issue['module'], issue['line'], issue['column']))


def source_error(args, error):
    """Show a source caret for errors located in the command's own .df file."""
    path=DiskPath(getattr(args,'source',''))
    message=str(error)
    module=message.split(': at offset ',1)[0] if ': at offset ' in message else None
    # Compile errors name the file; runtime errors name the module path.
    if module and module!=path.name and path.suffix=='.df':
        try:
            if path.resolve().as_posix().endswith('/'+module.lstrip('/')):
                message=path.name+message[len(module):]
        except OSError:
            pass
    prefix=f'{path.name}: at offset '
    if path.suffix!='.df' or not message.startswith(prefix):
        return f'error: {message}'
    match=re.match(re.escape(prefix)+r'(\d+): (.*)',message,re.S)
    if match is None:
        return f'error: {message}'
    source=path.read_text(encoding='utf-8')
    offset=min(int(match[1]),len(source))
    line=source.count('\n',0,offset)+1
    start=source.rfind('\n',0,offset)+1
    end=source.find('\n',offset)
    if end<0: end=len(source)
    excerpt=source[start:end].expandtabs(4)
    column=len(source[start:offset].expandtabs(4))+1
    return (f'error: {match[2]}\n  --> {path}:{line}:{column}\n'
            f'  {line} | {excerpt}\n    | {" "*(column-1)}^')


def world_data(world):
    result = {'cells': dict(world.cells), 'free': world.free, 'capacity': world.capacity}
    if world.vault or world.vault_capacity:
        result.update({'vault': {n:{'generation':g,'value':v,'active':v is not None} for n,g,v in world.vault},
                       'vault_free':world.vault_free,'vault_capacity':world.vault_capacity})
    return result


def world_json(m):
    return world_data(m.world)


def load_world(raw):
    w = json.loads(raw)
    if not isinstance(w, dict) or not {'cells','capacity'} <= set(w) or set(w)-{'cells','capacity','vault_capacity'}:
        raise DiagramError('--world requires cells and capacity; vault_capacity is optional')
    # No active capabilities can be supplied as JSON host credentials.
    return Fragment.world(w['cells'],w['capacity'],w.get('vault_capacity',0))


def snapshot(m):
    return {'executed': list(m.history), 'ready': m.ready(), 'live': m.live,
            'result': m.result() if len(m.history) == len(m.nodes) else None,
            'world': world_json(m), 'fused_pairs': list(m.fused_pairs)}


def main(argv=None):
    from functional import deep
    return deep(_main)(argv)


def _main(argv=None):
    p = argparse.ArgumentParser(description='Execute and transform typed computation diagrams')
    p.add_argument('--version', action='version', version=f'diagram-language {LANGUAGE_VERSION}')
    subs = p.add_subparsers(dest='command', required=True)
    for cmd in ('list', 'check', 'inspect', 'cost', 'dot', 'deps', 'effects', 'symbolic', 'rewrite', 'run', 'debug'):
        a = subs.add_parser(cmd)
        a.add_argument('source', help='source file (.cat)')
        if cmd not in ('list', 'check'):
            a.add_argument('name', help='definition to interpret')
        if cmd in ('inspect', 'cost', 'dot', 'deps', 'symbolic', 'run', 'debug'):
            a.add_argument('--optimize', action='store_true')
        if cmd in ('run', 'debug'):
            a.add_argument('--args', default='[]', help='JSON array of positional inputs')
            a.add_argument('--vfs', help='JSON mapping of virtual paths to immutable text')
            a.add_argument('--schedule', choices=['forward', 'reverse', 'random', 'parallel'], default='forward')
            a.add_argument('--seed', type=int, default=0)
            a.add_argument('--workers', type=int, default=4)
            a.add_argument('--world', default='{"cells":{},"capacity":0}', help='JSON shared store with cells and finite capacity')
            a.add_argument('--preserve-history', action='store_true', help='contract certified inverse pairs but retain original undo steps')
        if cmd == 'debug':
            a.add_argument('--undo', type=int, required=True, help='node ID to undo after execution')
            a.add_argument('--cascade', action='store_true', help='undo dependent nodes as well')
            a.add_argument('--rerun', action='store_true', help='re-execute after undo')
    for cmd in ('fun','fun-check','lower','plan-export'):
        a=subs.add_parser(cmd,help='pure functional frontend')
        a.add_argument('source',help='functional expression file (.df)')
        if cmd=='fun-check':
            a.add_argument('--effects', action='store_true', help='show inferred plan footprints or deferred tensor constraints')
            a.add_argument('--patterns', action='store_true', help='report uncovered or unreachable match cases in this module and its imports')
        if cmd=='fun':
            a.add_argument('--args',help='apply the exported function to a JSON array of arguments')
            a.add_argument('--engine', choices=('interpreter','vm'), default='interpreter',
                           help='evaluate directly or compile to the functional stack VM')
        a.add_argument('--import',dest='imports',action='append',nargs=2,default=[],metavar=('FILE','NAME'),help='import a named pure diagram')
        a.add_argument('--plan',dest='plans',action='append',nargs=2,default=[],metavar=('FILE','NAME'),help='import resource-aware diagram code, not a running resource')
        a.add_argument('--fuel',type=int,default=None,help='bound evaluation steps (default: unbounded)')
    for cmd in ('export','certify','verify','vm','plan','cert-run'):
        a=subs.add_parser(cmd)
        a.add_argument('source'); a.add_argument('name')
        if cmd in ('verify','cert-run'): a.add_argument('certificate')
        if cmd in ('vm','cert-run'): a.add_argument('--args',default='[]')
        if cmd=='plan': a.add_argument('--workers',type=int,default=4)
        if cmd=='cert-run': a.add_argument('--backend',choices=['serial','process'],default='serial')
    for cmd in ('bytecode-export','native-c','native-build','native-run'):
        a=subs.add_parser(cmd); a.add_argument('source'); a.add_argument('name')
        if cmd=='bytecode-export': a.add_argument('--backend',choices=['python','lean'],default='python')
        if cmd=='native-run':
            a.add_argument('--args',default='[]'); a.add_argument('--strict',action='store_true'); a.add_argument('--cc')
            a.add_argument('--trusted-library',help='load a locally trusted AOT library; not a sandbox')
        if cmd=='native-build': a.add_argument('output'); a.add_argument('--cc')
    a=subs.add_parser('plan-verify',help='verify a batch schedule and optionally export a Lean proof')
    a.add_argument('source'); a.add_argument('name'); a.add_argument('certificate')
    a.add_argument('--proof-out')
    a=subs.add_parser('bytecode-verify-translation',help='compare an existing bytecode artifact to the Lean translation')
    a.add_argument('source'); a.add_argument('name'); a.add_argument('bytecode')
    a.add_argument('--proof-out',help='write a kernel-checked Lean theorem for this pair')
    for cmd in ('bytecode-check','bytecode-run'):
        a=subs.add_parser(cmd); a.add_argument('source')
        if cmd=='bytecode-run': a.add_argument('--args',default='[]')
    a=subs.add_parser('flow-build',help='compile a pure scalar .df function or .cat diagram')
    a.add_argument('source'); a.add_argument('name',nargs='?',help='required for .cat definitions')
    for cmd in ('flow-check','flow-run'):
        a=subs.add_parser(cmd,help='check or run a typed flow artifact')
        a.add_argument('source')
        if cmd=='flow-run':
            a.add_argument('--args',default='[]'); a.add_argument('--fuel',type=int,default=None,help='bound flow steps (default: unbounded)')
    a=subs.add_parser('flow-native-build',help='build a standalone scalar executable from .df, .cat or flow JSON')
    a.add_argument('source'); a.add_argument('output')
    a.add_argument('--name',help='definition to compile from a .cat source')
    a.add_argument('--cc',help='trusted C compiler executable')
    a.add_argument('--no-diagram-fold',action='store_true',help='disable Diagram-authored optimization passes')
    a=subs.add_parser('flow-native-c',help='emit checked standalone flow C source')
    a.add_argument('source'); a.add_argument('--name',help='definition to compile from a .cat source')
    a.add_argument('--cc',help='trusted C compiler for Diagram folding')
    a.add_argument('--no-diagram-fold',action='store_true',help='disable Diagram-authored optimization passes')
    a=subs.add_parser('flow-optimize',help='emit checked flow JSON after Diagram-authored reachability and constant propagation')
    a.add_argument('source'); a.add_argument('--name',help='definition to compile from a .cat source')
    a.add_argument('--cc',help='trusted C compiler executable')
    a.add_argument('--output',help='write canonical flow JSON atomically instead of printing it')
    a=subs.add_parser('rewrite-search',help='bounded search using independently checked user rules')
    a.add_argument('source'); a.add_argument('name'); a.add_argument('rules')
    a.add_argument('--rule-source',help='optional separate .cat file containing rule diagrams')
    a.add_argument('--states',type=int,default=200); a.add_argument('--nodes',type=int,default=80); a.add_argument('--attempts',type=int,default=50000)
    a.add_argument('--objective',choices=['work','span','nodes'],default='work'); a.add_argument('--bidirectional',action='store_true')
    a=subs.add_parser('rewrite-verify',help='replay a self-contained graph rewrite certificate')
    a.add_argument('source'); a.add_argument('name'); a.add_argument('certificate')
    a=subs.add_parser('memo-run',help='execute with logical-history-preserving scalar memoization')
    a.add_argument('source'); a.add_argument('name'); a.add_argument('--args',default='[]'); a.add_argument('--vfs')
    a.add_argument('--world',default='{"cells":{},"capacity":0}'); a.add_argument('--schedule',choices=['forward','reverse','random'],default='forward'); a.add_argument('--seed',type=int,default=0)
    a=subs.add_parser('graph-check'); a.add_argument('source')
    a=subs.add_parser('graph-run'); a.add_argument('source'); a.add_argument('--args',default='[]'); a.add_argument('--world',default='{"cells":{},"capacity":0}'); a.add_argument('--vfs')
    a=subs.add_parser('countermodel'); a.add_argument('source'); a.add_argument('--limit',type=int,default=100000)
    a=subs.add_parser('theory-prove',help='search for an equality proof in a category presentation')
    a.add_argument('source'); a.add_argument('--states',type=int,default=1000); a.add_argument('--length',type=int,default=16); a.add_argument('--attempts',type=int,default=50000)
    a=subs.add_parser('theory-verify',help='check a path equality certificate against its presentation')
    a.add_argument('source'); a.add_argument('certificate')
    a=subs.add_parser('theory-map',help='infer sufficient proofs for a typed map between presentations')
    a.add_argument('source'); a.add_argument('--states',type=int,default=1000); a.add_argument('--length',type=int,default=16); a.add_argument('--attempts',type=int,default=50000)
    a=subs.add_parser('theory-map-check',help='check a serialized theory map')
    a.add_argument('source')
    a=subs.add_parser('theory-map-compose',help='compose checked theory maps by transporting proofs')
    a.add_argument('source'); a.add_argument('second')
    a=subs.add_parser('theory-pullback',help='restrict a finite-set model along a checked theory map')
    a.add_argument('source'); a.add_argument('model')
    a=subs.add_parser('theory-eval',help='evaluate a path in a checked finite-set model')
    a.add_argument('source'); a.add_argument('--input',type=int,required=True)
    a=subs.add_parser('theory-compile',help='compile a path using a checked pure diagram model')
    a.add_argument('source'); a.add_argument('diagrams'); a.add_argument('--args',help='execute the compiled path on a JSON array instead of exporting the graph'); a.add_argument('--certificate',help='compile both sides of a checked equality instead of a single path')
    a=subs.add_parser('tasks',help='execute a structured typed task program (.json)')
    a.add_argument('source'); a.add_argument('--args',default='[]'); a.add_argument('--vfs')
    a.add_argument('--world',default='{"cells":{},"capacity":0}')
    a.add_argument('--schedule',choices=['forward','reverse','random'],default='forward')
    a.add_argument('--seed',type=int,default=0); a.add_argument('--max-steps',type=int)
    a.add_argument('--undo',type=int); a.add_argument('--cascade',action='store_true'); a.add_argument('--rerun',action='store_true')
    a.add_argument('--trace',action='store_true'); a.add_argument('--explore',type=int,help='enumerate schedules up to this prefix limit')
    for cmd in ('audit','trace-export','trace-verify','trace-prove-undo'):
        a=subs.add_parser(cmd,help='independent finite graph trace verification')
        a.add_argument('source'); a.add_argument('name'); a.add_argument('--args',default='[]'); a.add_argument('--vfs')
        a.add_argument('--world',default='{"cells":{},"capacity":0}')
        if cmd=='audit':
            a.add_argument('--limit',type=int,default=10000); a.add_argument('--rollback',action='store_true')
        elif cmd=='trace-export':
            a.add_argument('--schedule',choices=['forward','reverse','parallel','random'],default='forward'); a.add_argument('--seed',type=int,default=0)
        else:
            a.add_argument('certificate')
            if cmd=='trace-prove-undo':
                a.add_argument('--undo',type=int,required=True)
                a.add_argument('--proof-out',required=True)
    a=subs.add_parser('debugger',help='interactive branching logical debugger'); a.add_argument('source'); a.add_argument('name'); a.add_argument('--args',default='[]'); a.add_argument('--world',default='{"cells":{},"capacity":0}'); a.add_argument('--vfs')
    a=subs.add_parser('repl',help='interactive functional frontend'); a.add_argument('--fuel',type=int,default=None,help='bound evaluation steps (default: unbounded)')
    a=subs.add_parser('format',help='format .df or .cat source while preserving parsed syntax')
    a.add_argument('source')
    format_mode=a.add_mutually_exclusive_group()
    format_mode.add_argument('--check',action='store_true',help='exit nonzero if formatting would change the file')
    format_mode.add_argument('--write',action='store_true',help='replace the file with formatted source')
    a=subs.add_parser('lsp',help='language server over stdio')
    a=subs.add_parser('project-init',help='create a local project manifest'); a.add_argument('directory'); a.add_argument('name')
    for cmd in ('project-lock','project-verify'):
        a=subs.add_parser(cmd); a.add_argument('directory',nargs='?',default='.')
    a=subs.add_parser('rpc-serve',help='serve deployed pure scalar diagrams on loopback')
    a.add_argument('source'); a.add_argument('name'); a.add_argument('--db',required=True)
    a.add_argument('--port',type=int,default=8765)
    a.add_argument('--also',action='append',nargs=2,default=[],metavar=('SOURCE','NAME'))
    a=subs.add_parser('rpc-call',help='call a pinned scalar deployment, with retry')
    a.add_argument('source'); a.add_argument('name'); a.add_argument('--service')
    a.add_argument('--port',type=int,default=8765); a.add_argument('--args',default='[]')
    a.add_argument('--client',required=True); a.add_argument('--id',required=True)
    a.add_argument('--attempts',type=int,default=3)
    a=subs.add_parser('distributed-run',help='run a typed plan over loopback RPC workers')
    a.add_argument('source'); a.add_argument('--args',default='[]')
    a.add_argument('--worker',action='append',nargs=2,required=True,metavar=('NAME','PORT'))
    a.add_argument('--client',required=True); a.add_argument('--id',required=True)
    a.add_argument('--attempts',type=int,default=3); a.add_argument('--parallel',action='store_true')
    for cmd in ('system-check','system-run','system-trace','system-verify'):
        a=subs.add_parser(cmd,help='finite capability-based system VM')
        a.add_argument('source')
        if cmd in ('system-run','system-trace'): a.add_argument('--limit',type=int,default=2048)
        if cmd=='system-verify': a.add_argument('trace')
    a=subs.add_parser('kernel-check',help='check a closed paired systems program (.dsk)'); a.add_argument('source')
    a=subs.add_parser('kernel-emit',help='emit checked RV64 user assembly'); a.add_argument('source'); a.add_argument('role',choices=['parent','child'])
    args = p.parse_args(argv)
    try:
        if args.command == 'format':
            import os
            import tempfile
            from formatting import format_source
            path=DiskPath(args.source)
            if path.is_symlink(): raise DiagramError('format does not replace symlinks')
            original=path.read_text(encoding='utf-8')
            formatted=format_source(original,path.suffix)
            if args.check:
                if original != formatted: print(f'{path}: needs formatting',file=sys.stderr)
                return int(original != formatted)
            if args.write:
                if original != formatted:
                    with tempfile.NamedTemporaryFile(mode='w',encoding='utf-8',dir=path.parent,
                                                     prefix=f'.{path.name}.',delete=False) as temporary:
                        temporary.write(formatted)
                    os.chmod(temporary.name,path.stat().st_mode)
                    os.replace(temporary.name,path)
                print(path)
            else:
                print(formatted,end='')
            return 0
        if args.command in ('kernel-check','kernel-emit'):
            from kernel_lang import compile_source, emit_assembly
            with DiskPath(args.source).open('r',encoding='ascii') as f: source=f.read(16385)
            if args.command=='kernel-check': show(compile_source(source).report())
            else: print(emit_assembly(source,args.role),end='')
            return 0
        if args.command.startswith('system-'):
            from system_vm import Spec, Machine as SystemMachine, verify_trace, loads as system_loads, MAX_FILE
            def read_bounded(path):
                with DiskPath(path).open('rb') as f: return f.read(MAX_FILE+1)
            spec=Spec.loads(read_bounded(args.source))
            if args.command=='system-check': show({'verified':True,'digest':spec.digest()})
            elif args.command=='system-verify':
                vm=verify_trace(spec,system_loads(read_bounded(args.trace)))
                show({'verified':True,**vm.summary()})
            else:
                vm=SystemMachine(spec); result=vm.run(args.limit)
                show(vm.trace() if args.command=='system-trace' else result)
                if args.command=='system-run' and (result['status']!='complete' or any(p['status']!='exited' for p in result['processes'].values())): return 2
            return 0
        if args.command in ('rpc-serve','rpc-call','distributed-run'):
            import rpc
            import sqlite3
            from bytecode import compile as compile_bytecode
            def deployment(source,name):
                ds=compile_file(source)
                if name not in ds: raise DiagramError(f'unknown definition {name}')
                return compile_bytecode(ds[name])
            if args.command=='rpc-serve':
                services={args.name:deployment(args.source,args.name)}
                for source,name in args.also:
                    if name in services: raise DiagramError('duplicate deployment name')
                    services[name]=deployment(source,name)
                try:
                    with rpc.Inbox(args.db,services) as inbox, rpc.Worker(args.port,inbox) as server:
                        print(json.dumps({'host':'127.0.0.1','port':server.server_address[1],
                                          'services':{n:b.digest() for n,b in services.items()}}),flush=True)
                        try: server.serve_forever()
                        except KeyboardInterrupt: pass
                except sqlite3.Error as e: raise DiagramError(f'RPC storage: {e}') from e
            elif args.command=='rpc-call':
                bc=deployment(args.source,args.name)
                req=rpc.request(args.client,args.id,args.service or args.name,bc,json.loads(args.args))
                result=rpc.call(lambda r:rpc.tcp_exchange(args.port,r),req,bc,args.attempts)
                show(result.data())
                return 0 if result.status=='ok' else 2
            else:
                from distributed import read_plan
                plan=read_plan(args.source); exchanges={}
                for name,port in args.worker:
                    rpc.label(name)
                    if name in exchanges: raise DiagramError('duplicate worker name')
                    port=int(port)
                    exchanges[name]=lambda r,p=port:rpc.tcp_exchange(p,r)
                result=plan.run(json.loads(args.args),exchanges,args.client,args.id,args.attempts,args.parallel)
                show(result)
                return 0 if result['status']=='ok' else 2
            return 0
        if args.command=='debugger':
            from debugger import interact
            ds=compile_file(args.source)
            if args.name not in ds: raise DiagramError(f'unknown definition {args.name}')
            d=ds[args.name]
            vfs=json.loads(DiskPath(args.vfs).read_text(encoding='utf-8')) if args.vfs else {}
            if not isinstance(vfs,dict) or not all(isinstance(k,str) and isinstance(v,str) for k,v in vfs.items()): raise DiagramError('VFS must map paths to strings')
            return interact(d,load_inputs(d,args.args,vfs),load_world(args.world))
        if args.command=='repl':
            from repl import run_repl
            return run_repl(args.fuel)
        if args.command=='lsp':
            from language_server import serve
            return serve()
        if args.command.startswith('project-'):
            from modules import init_project, write_lock, verify_lock
            if args.command=='project-init': print(init_project(args.directory,args.name))
            elif args.command=='project-lock': show(write_lock(args.directory))
            else: show({'verified':verify_lock(args.directory)})
            return 0
        if args.command in ('bytecode-check','bytecode-run'):
            from bytecode import Bytecode, MAX_BYTES
            with DiskPath(args.source).open('rb') as f: bc=Bytecode.loads(f.read(MAX_BYTES+1))
            if args.command=='bytecode-check': show({'verified':True,'digest':bc.digest(),'instructions':len(bc.code),'domain':bc.domain,'codomain':bc.codomain})
            else: show({'result':bc.run(json.loads(args.args))})
            return 0
        if args.command.startswith('theory-'):
            from presentations import (read_theory, read_path, read_equation, search, verify,
                TheoryMap, infer_map, DiagramModel, fingerprint)
            spec=json.loads(DiskPath(args.source).read_text(encoding='utf-8'))
            if not isinstance(spec,dict): raise DiagramError('theory command requires a JSON object')
            try:
                if args.command in ('theory-prove','theory-verify'):
                    t=read_theory(spec); e=read_equation(spec['query'])
                    if args.command=='theory-prove':
                        cert,report=search(t,e,max_states=args.states,max_length=args.length,max_attempts=args.attempts)
                        show({'certificate':cert,'search':report}); return 0
                    data=json.loads(DiskPath(args.certificate).read_text(encoding='utf-8'))
                    steps=verify(t,data.get('certificate',data) if isinstance(data,dict) else data,e)
                    show({'verified':True,'steps':len(steps),'theory':fingerprint(t)}); return 0
                if args.command=='theory-map':
                    f,reports=infer_map(read_theory(spec['source']),read_theory(spec['target']),spec['objects'],
                        {n:read_path(p) for n,p in spec['arrows'].items()},max_states=args.states,max_length=args.length,max_attempts=args.attempts)
                    show({'map':None if f is None else f.data(),'search':reports}); return 0
                if args.command in ('theory-map-check','theory-map-compose'):
                    f=TheoryMap.read(spec.get('map',spec))
                    if args.command=='theory-map-compose':
                        data=json.loads(DiskPath(args.second).read_text(encoding='utf-8'))
                        g=TheoryMap.read(data.get('map',data) if isinstance(data,dict) else data)
                        show({'map':f.then(g).data()})
                    else: show({'verified':True,'source':fingerprint(f.source),'target':fingerprint(f.target)})
                    return 0
                if args.command=='theory-pullback':
                    f=TheoryMap.read(spec.get('map',spec)); data=json.loads(DiskPath(args.model).read_text(encoding='utf-8'))
                    model=read_theory(data).model(data['sizes'],data['tables']); result=f.pullback(model)
                    from presentations import theory_data
                    show({**theory_data(result.theory),'sizes':dict(result.sizes),'tables':dict(result.tables)}); return 0
                t=read_theory(spec)
                if args.command=='theory-eval':
                    model=t.model(spec['sizes'],spec['tables']); show({'result':model.evaluate(read_path(spec['path']),args.input)}); return 0
                definitions=compile_file(args.diagrams)
                model=DiagramModel(t,spec['object_types'],{n:definitions[name] for n,name in spec['diagram_generators'].items()},spec['methods'])
                if args.certificate is not None:
                    if args.args is not None: raise DiagramError('--certificate exports both graphs; do not combine it with --args')
                    data=json.loads(DiskPath(args.certificate).read_text(encoding='utf-8'))
                    lhs,rhs=model.compile_equal(data.get('certificate',data) if isinstance(data,dict) else data)
                    show({'left':lhs.serialize(),'right':rhs.serialize(),'guarantee':'extensional equality in the checked pure model'}); return 0
                graph=model.path(read_path(spec['path']))
                if args.args is None: show(graph.serialize())
                else: show({'result':Machine(graph,load_inputs(graph,args.args,{})).run()})
                return 0
            except (KeyError,TypeError,AttributeError) as err:
                raise DiagramError(f'invalid theory command data: {err}') from err
        if args.command=='tasks':
            from tasks import from_json, Machine as TaskMachine, explore
            program=from_json(json.loads(DiskPath(args.source).read_text(encoding='utf-8')))
            root=next(t for t in program.tasks if t.name==program.root)
            vfs=json.loads(DiskPath(args.vfs).read_text()) if args.vfs else {}
            if not isinstance(vfs,dict) or not all(isinstance(x,str) and isinstance(y,str) for x,y in vfs.items()): raise DiagramError('VFS must map paths to strings')
            inputs=load_inputs(root,args.args,vfs); world=load_world(args.world)
            if args.explore is not None:
                if args.undo is not None or args.rerun or args.cascade or args.max_steps is not None or args.trace:
                    raise DiagramError('--explore cannot be combined with tracing, stepping or undo')
                report=explore(program,inputs,world,args.explore)
                report['outcomes']=[{'status':g['observation'][0],'result':g['observation'][1],
                    'world':world_data(g['observation'][2]),
                    'count':g['count'],'witness':g['witness']} for g in report['outcomes']]
                show(report); return 0
            m=TaskMachine(program,inputs,world)
            m.run(args.schedule,args.seed,args.max_steps)
            undone=() if args.undo is None else m.undo(args.undo,args.cascade)
            if args.rerun: m.run(args.schedule,args.seed,args.max_steps)
            result={**m.snapshot(),'world':world_json(m),'undone':undone,'result':m.result() if m.status()=='complete' else None}
            if args.trace: result['trace']=[{'id':e.id,'task':e.task,'pc':e.pc,'kind':e.kind,'dependencies':sorted(e.dependencies)} for e in m.history]
            show(result); return 0
        if args.command in ('fun','fun-check','lower','plan-export'):
            from functional import pretty,encode as encode_fun,Plan
            from modules import evaluate
            ds={}
            for file,name in args.imports:
                declarations=compile_file(file)
                if name in ds or name not in declarations: raise DiagramError(f'invalid or duplicate import {name}')
                ds[name]=declarations[name]
            for file,name in args.plans:
                declarations=compile_file(file)
                if name in ds or name not in declarations: raise DiagramError(f'invalid or duplicate import {name}')
                ds[name]=Plan.import_diagram(declarations[name])
            check_patterns = args.command == 'fun-check' and args.patterns
            warn_patterns = args.command in ('fun', 'fun-check') and not check_patterns
            loader = ModuleLoader.for_file(args.source, check_patterns=check_patterns or warn_patterns)
            u = loader.functional(args.source, ds)
            if warn_patterns:
                # Coverage is checked with the types; issues are warnings, as in ML.
                for issue in pattern_warnings(loader, u):
                    print(f"warning: {issue['message']}\n  --> {issue['module']}:{issue['line']}:{issue['column']}",
                          file=sys.stderr)
            if args.command == 'fun-check' and (check_patterns or args.effects):
                units = {id(dep): dep for dep in (*loader.units.values(), u)}
                issues = sorted((issue for dep in units.values() for issue in dep.pattern_issues),
                                key=lambda issue: (issue['module'], issue['line'], issue['column']))
                report = {'type':pretty(u.type)}
                if check_patterns: report['issues'] = issues
                if args.effects:
                    from plan_effects import describe
                    report['planEffects'] = describe(u.plan_info)
                show(report)
                return int(bool(issues))
            if args.command=='lower':
                from lower import lower_unit
                show(lower_unit(u,fuel=args.fuel).graph.serialize())
                return 0
            if args.command=='fun' and args.args is not None:
                from modules import with_arguments
                def unique_fields(pairs):
                    obj = dict(pairs)
                    if len(obj) != len(pairs): raise DiagramError('duplicate field in JSON argument')
                    return obj
                u = with_arguments(u, json.loads(args.args, object_pairs_hook=unique_fields,
                                                 parse_int=decimal_int))
            if args.command=='fun-check': print(pretty(u.type))
            else:
                engine = args.engine if args.command == 'fun' else 'interpreter'
                t,v=u.type,evaluate(u,args.fuel,engine=engine)
                if args.command=='plan-export':
                    if not isinstance(v,Plan): raise DiagramError('plan-export expects a Plan value')
                    show(v.graph.serialize())
                else: show({'type':pretty(t),'value':encode_fun(v)})
            return 0
        if args.command=='flow-build':
            program=load_flow_program(args.source,args.name,artifact=False)
            show(program.to_data()); return 0
        if args.command=='flow-optimize':
            from flow_diagram_fold import fold
            program=fold(load_flow_program(args.source,args.name),args.cc)
            raw=program.dumps()+'\n'
            if args.output:
                import os
                import tempfile
                output=DiskPath(args.output).absolute()
                output.parent.mkdir(parents=True,exist_ok=True)
                with tempfile.NamedTemporaryFile(mode='w',encoding='ascii',dir=output.parent,
                                                 prefix='.diagram-flow-',delete=False) as temporary:
                    temporary.write(raw)
                os.replace(temporary.name,output)
                print(output)
            else:
                print(raw,end='')
            return 0
        if args.command in ('flow-native-build','flow-native-c'):
            from flow_native import build_executable, emit_c
            program=load_flow_program(args.source,args.name)
            if not args.no_diagram_fold:
                from flow_diagram_fold import fold
                program=fold(program,args.cc)
            if args.command=='flow-native-c':
                print(emit_c(program),end='')
                return 0
            print(build_executable(program,args.output,args.cc))
            return 0
        if args.command in ('flow-check','flow-run'):
            from flow_ir import Program
            program=Program.loads(DiskPath(args.source).read_bytes())
            if args.command=='flow-check':
                show({'params':program.params,'results':program.results,'blocks':len(program.blocks)})
            else:
                values=json.loads(args.args)
                show({'values':program.run(values,args.fuel)})
            return 0
        if args.command=='graph-check':
            from graph import deserialize
            d=deserialize(json.loads(DiskPath(args.source).read_text())); show({'name':d.name,'hash':d.digest(),'domain':d.domain,'codomain':d.codomain}); return 0
        if args.command=='graph-run':
            from graph import deserialize
            d=deserialize(json.loads(DiskPath(args.source).read_text())); w=load_world(args.world)
            vfs=json.loads(DiskPath(args.vfs).read_text()) if args.vfs else {}
            if not isinstance(vfs,dict) or not all(isinstance(x,str) and isinstance(y,str) for x,y in vfs.items()): raise DiagramError('VFS must map paths to strings')
            m=Machine(d,load_inputs(d,args.args,vfs),w); show({'result':m.run(),'world':world_json(m)}); return 0
        if args.command=='countermodel':
            from theory import from_json
            spec=json.loads(DiskPath(args.source).read_text()); t,e=from_json(spec)
            if e is None: raise DiagramError('countermodel needs a query equation')
            m,n=t.countermodel(e,spec['sizes'],args.limit)
            show({'models_examined':n,'countermodel':None if m is None else {'tables':dict(m.tables),'witness':m.witness(e)},'scope':spec['sizes']}); return 0
        ds = compile_file(args.source)
        if args.command in ('list', 'check'):
            if args.command == 'check': print(f'OK: {len(ds)} definition(s) type-checked')
            else:
                for name, d in ds.items(): print(f'{name}: {d.domain} -> {d.codomain}')
            return 0
        if args.name not in ds: raise DiagramError(f'unknown definition {args.name}')
        d = ds[args.name]
        if getattr(args, 'optimize', False) and getattr(args, 'preserve_history', False):
            raise DiagramError('--optimize deletes history; cannot combine with --preserve-history')
        if getattr(args, 'optimize', False): d = optimize(d)
        if args.command in ('audit','trace-export','trace-verify','trace-prove-undo'):
            from audit import explore, certificate, verify_certificate
            vfs=json.loads(DiskPath(args.vfs).read_text(encoding='utf-8')) if args.vfs else {}
            if not isinstance(vfs,dict) or not all(type(k) is str and type(v) is str for k,v in vfs.items()): raise DiagramError('VFS must map paths to strings')
            inputs=load_inputs(d,args.args,vfs); world=load_world(args.world)
            if args.command=='audit': show(explore(d,inputs,world,limit=args.limit,rollback=args.rollback))
            elif args.command=='trace-export':
                m=Machine(d,inputs,world); m.run(args.schedule,args.seed)
                show(certificate(d,inputs,world,m.history.values()))
            elif args.command=='trace-prove-undo':
                from audit import prove_causal_cut
                path = DiskPath(args.proof_out).resolve()
                if path in (DiskPath(args.source).resolve(), DiskPath(args.certificate).resolve()):
                    raise DiagramError("proof output must differ from the input files")
                data = json.loads(DiskPath(args.certificate).read_text(encoding='utf-8'))
                show(prove_causal_cut(d, inputs, world, data, args.undo, path))
            else:
                ref=verify_certificate(d,inputs,world,json.loads(DiskPath(args.certificate).read_text(encoding='utf-8')))
                show({'verified':True,'records':len(ref.history),'complete':len(ref.history)==len(d.nodes),'world':world_data(ref.world)})
        elif args.command=='rewrite-search':
            from rewriting import load_rules,search
            definitions=compile_file(args.rule_source) if args.rule_source else ds
            rules=load_rules(definitions,json.loads(DiskPath(args.rules).read_text(encoding='utf-8')))
            out,cert,report=search(d,rules,max_states=args.states,max_nodes=args.nodes,max_attempts=args.attempts,objective=args.objective,bidirectional=args.bidirectional)
            show({'before':d.cost(),'after':out.cost(),'search':report,'graph':out.serialize(),'certificate':cert})
        elif args.command=='rewrite-verify':
            from rewriting import verify
            data=json.loads(DiskPath(args.certificate).read_text(encoding='utf-8'))
            out=verify(d,data.get('certificate',data) if isinstance(data,dict) else data)
            show({'verified':True,'target':out.digest(),'cost':out.cost()})
        elif args.command=='memo-run':
            from replay_cache import ReplayCache
            vfs=json.loads(DiskPath(args.vfs).read_text(encoding='utf-8')) if args.vfs else {}
            if not isinstance(vfs,dict) or not all(isinstance(x,str) and isinstance(y,str) for x,y in vfs.items()): raise DiagramError('VFS must map paths to strings')
            m=Machine(d,load_inputs(d,args.args,vfs),load_world(args.world)); cache=ReplayCache(m)
            result=cache.run(args.schedule,args.seed)
            show({'result':result,'world':world_json(m),'logical_events':len(m.history),'cache_hits':cache.hits,'cache_misses':cache.misses})
        elif args.command=='export': show(d.serialize())
        elif args.command=='certify':
            from certificates import prove_optimize
            _,cert=prove_optimize(d); show(cert)
        elif args.command=='verify':
            from certificates import verify
            e=verify(d,json.loads(DiskPath(args.certificate).read_text())); show({'verified':True,'target':e.digest(),'cost':e.cost()})
        elif args.command=='bytecode-verify-translation':
            from bytecode import Bytecode, MAX_BYTES
            from lean_backend import verify_translation, write_proof
            with DiskPath(args.bytecode).open('rb') as stream:
                candidate = Bytecode.loads(stream.read(MAX_BYTES+1))
            if args.proof_out:
                proof_path = DiskPath(args.proof_out).resolve()
                if proof_path in (DiskPath(args.source).resolve(), DiskPath(args.bytecode).resolve()):
                    raise DiagramError("proof output must differ from the input files")
                show(write_proof(d, candidate, proof_path))
            else:
                show(verify_translation(d,candidate))
        elif args.command=='bytecode-export' and args.backend=='lean':
            from lean_backend import compile_lean
            print(compile_lean(d).dumps())
        elif args.command in ('bytecode-export','native-c','native-build','native-run'):
            from bytecode import compile as compile_vm
            bc=compile_vm(d)
            if args.command=='bytecode-export': print(bc.dumps())
            elif args.command=='native-c':
                from native import emit_c
                print(emit_c(bc),end='')
            elif args.command=='native-build':
                from native import build_library
                output=build_library(bc,args.output,args.cc)
                show({'output':str(output),'bytecode_digest':bc.digest()})
            else:
                from native import NativeKernel
                if args.cc and args.trusted_library: raise DiagramError('--cc and --trusted-library are mutually exclusive')
                with (NativeKernel.load_trusted(bc,args.trusted_library) if args.trusted_library else NativeKernel(bc,args.cc)) as kernel:
                    result,backend=kernel.execute(json.loads(args.args),fallback=not args.strict)
                    show({'result':result,'backend':backend})
        elif args.command=='vm':
            from bytecode import compile as compile_vm
            show({'result':compile_vm(d).run(json.loads(args.args))})
        elif args.command=='plan':
            from scheduler import plan
            show(plan(d,args.workers))
        elif args.command=='plan-verify':
            from scheduler import verify, prove_plan
            cert = json.loads(DiskPath(args.certificate).read_text(encoding='utf-8'))
            if args.proof_out:
                path = DiskPath(args.proof_out).resolve()
                if path in (DiskPath(args.source).resolve(), DiskPath(args.certificate).resolve()):
                    raise DiagramError("proof output must differ from the input files")
                show(prove_plan(d, cert, path))
            else:
                show({'verified': verify(d, cert)})
        elif args.command=='cert-run':
            from scheduler import execute
            m=execute(d,json.loads(args.args),json.loads(DiskPath(args.certificate).read_text()),backend=args.backend); show({'result':m.result()})
        elif args.command == 'inspect':
            from core import reversibility_grade
            show({'name': d.name, 'reversibility': reversibility_grade(d), 'inputs': [asdict(x) for x in d.inputs],
                  'nodes': [asdict(x) for x in d.nodes], 'outputs': [asdict(x) for x in d.outputs], 'effect_orders': d.orders, 'inferred_orders': d.inferred_orders})
        elif args.command == 'cost': show(d.cost())
        elif args.command == 'deps': show(d.dependencies())
        elif args.command == 'effects':
            show({'nodes': [{'node': i, 'reads': sorted(f.reads, key=repr), 'writes': sorted(f.writes, key=repr)} for i,f in d.effects().items()], 'orders': d.orders, 'inferred_orders': d.inferred_orders})
        elif args.command == 'symbolic': show(d.symbolic())
        elif args.command == 'dot': print(d.dot(), end='')
        elif args.command == 'rewrite':
            optimized = optimize(d)
            show({'before': d.cost(), 'after': optimized.cost(),
                  'optimized_nodes': [asdict(x) for x in optimized.nodes]})
        elif args.command in ('run', 'debug'):
            vfs = json.loads(DiskPath(args.vfs).read_text(encoding='utf-8')) if args.vfs else {}
            if not isinstance(vfs, dict) or not all(isinstance(x, str) and isinstance(y, str) for x, y in vfs.items()):
                raise DiagramError('VFS must be a JSON object mapping paths to strings')
            world = load_world(args.world)
            m = Machine(d, load_inputs(d, args.args, vfs), world)
            m.run(args.schedule, args.seed, args.workers, args.preserve_history)
            if args.command == 'run': show({'result': m.result(), 'world': world_json(m), 'fused_pairs': m.fused_pairs})
            else:
                before = snapshot(m)
                # The live dict is mutated in place, so snapshot it before undo.
                before['live'] = dict(before['live'])
                undone = m.undo(args.undo, args.cascade)
                after = snapshot(m); after['live'] = dict(after['live'])
                result = {'before': before, 'undone': undone, 'after': after}
                if args.rerun:
                    m.run(args.schedule, args.seed, args.workers, args.preserve_history)
                    result['rerun'] = snapshot(m)
                show(result)
        return 0
    except RecursionError:
        print(source_error(args,DiagramError('program is nested too deeply to compile')), file=sys.stderr)
        return 1
    except (DiagramError, OSError, ValueError, OverflowError) as e:
        print(source_error(args,e), file=sys.stderr)
        return 1


if __name__ == '__main__': raise SystemExit(main())
