"""Run a checked-in native Diagram compiler helper during flow C generation."""
from __future__ import annotations

import atexit
from functools import lru_cache
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from core import DiagramError
from flow_functional import compile_unit
from modules import ModuleLoader

ROOT = Path(__file__).resolve().parent
SOURCE = ROOT / 'compiler' / 'emit_case.df'
BOOTSTRAP = ROOT / 'bootstrap' / 'emit_case.c'
SCAFFOLD_SOURCE = ROOT / 'compiler' / 'emit_scaffold_native.df'
SCAFFOLD_BOOTSTRAP = ROOT / 'bootstrap' / 'emit_scaffold.c'
IO_SOURCE = ROOT / 'compiler' / 'emit_io_native.df'
IO_BOOTSTRAP = ROOT / 'bootstrap' / 'emit_io.c'


def _expected_digest(source):
    return sha256(compile_unit(ModuleLoader.for_file(source).functional(source))
                  .dumps().encode()).hexdigest()


def _build_helper(source, bootstrap, label):
    compiler = os.environ.get('CC', 'cc')
    if shutil.which(compiler) is None:
        return None
    expected = _expected_digest(source)
    directory = tempfile.TemporaryDirectory(prefix=f'diagram-{label}-helper-')
    binary = Path(directory.name) / label
    try:
        result = subprocess.run([compiler, '-std=c11', '-O2', '-pthread', str(bootstrap),
                                 '-o', str(binary)], capture_output=True, text=True,
                                timeout=60)
        if result.returncode:
            raise DiagramError(f'native Diagram {label} helper compilation failed: {result.stderr[-4000:]}')
        digest = subprocess.run([binary, '--digest'], capture_output=True,
                                text=True, timeout=10, check=True).stdout.strip()
        if digest != expected:
            raise DiagramError(f'native Diagram {label} helper does not match Diagram source')
    except (OSError, subprocess.TimeoutExpired, subprocess.CalledProcessError) as error:
        directory.cleanup()
        raise DiagramError(f'native Diagram {label} helper unavailable: {error}') from error
    except Exception:
        directory.cleanup()
        raise
    atexit.register(directory.cleanup)
    return directory, binary


@lru_cache(maxsize=1)
def _helper():
    return _build_helper(SOURCE, BOOTSTRAP, 'case')


@lru_cache(maxsize=1)
def _scaffold_helper():
    return _build_helper(SCAFFOLD_SOURCE, SCAFFOLD_BOOTSTRAP, 'scaffold')


@lru_cache(maxsize=1)
def _io_helper():
    return _build_helper(IO_SOURCE, IO_BOOTSTRAP, 'io')


class NativeTextMemoryError(DiagramError):
    """Raised when a native Text helper exhausts its explicit Text memory budget."""


class NativeHelperTimeout(DiagramError):
    """Raised when a native helper exceeds its wall-clock budget."""


def _fragment(helper, label, arguments, *, stdin_arg=None, stdin_text=None, timeout=30):
    if helper is None:
        return None
    binary = helper[1]
    run_kwargs = {'capture_output': True, 'text': True, 'timeout': timeout}
    if stdin_arg is not None:
        run_kwargs['input'] = stdin_text
        run_kwargs['env'] = {**os.environ, 'DIAGRAM_STDIN_ARG': str(stdin_arg)}
    try:
        result = subprocess.run([binary, *map(str, arguments)], **run_kwargs)
    except subprocess.TimeoutExpired as error:
        raise NativeHelperTimeout(f'native Diagram {label} helper timed out: {error}') from error
    except OSError as error:
        raise DiagramError(f'native Diagram {label} helper failed: {error}') from error
    if result.returncode:
        message = f'native Diagram {label} helper failed: {result.stderr[-2000:]}'
        if result.returncode == 3 and 'Text memory limit exhausted' in result.stderr:
            raise NativeTextMemoryError(message)
        raise DiagramError(message)
    try:
        payload = json.loads(result.stdout)
    except ValueError as error:
        raise DiagramError(f'native Diagram {label} helper returned invalid JSON') from error
    if (type(payload) is not dict or set(payload) != {'values'} or
            type(payload['values']) is not list or len(payload['values']) != 1 or
            type(payload['values'][0]) is not str or '\0' in payload['values'][0]):
        raise DiagramError(f'native Diagram {label} helper returned invalid Text')
    return payload['values'][0]


def case_fragment(mode, block, start, count):
    return _fragment(_helper(), 'case', (mode, block, start, count))


def scaffold_fragment(section, mode, width, out_width, digest, param_count, memory_limit):
    return _fragment(_scaffold_helper(), 'scaffold',
                     (section, mode, width, out_width, digest, param_count, memory_limit))


def scaffold_fragments(mode, width, out_width, digest, param_count, memory_limit):
    fragment = scaffold_fragment(-1, mode, width, out_width, digest,
                                 param_count, memory_limit)
    if fragment is None:
        return None
    parts = fragment.split('\x1f')
    if len(parts) != 8:
        raise DiagramError('native Diagram scaffold returned invalid section count')
    return parts


def io_fragments(mode, input_kind, output_kind, index):
    fragment = _fragment(_io_helper(), 'io',
                         (mode, input_kind, output_kind, index))
    if fragment is None:
        return None
    parts = fragment.split('\x1f')
    if len(parts) != 2:
        raise DiagramError('native Diagram interface returned invalid section count')
    return parts
