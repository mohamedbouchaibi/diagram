"""Use the Diagram-authored native lexer for functional source token spans.

The native lexer is opt-in (DIAGRAM_LEXER=native). It scans an entire file in
one linear pass and one helper process (streaming larger inputs over stdin),
using the native Text cursor and non-copying rope output path.
"""
from __future__ import annotations

from functools import lru_cache
from hashlib import sha256
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile

from core import DiagramError

ROOT = Path(__file__).resolve().parent
SOURCE = ROOT / 'compiler' / 'lex_spans.df'
BOOTSTRAP = ROOT / 'bootstrap' / 'lex_spans.c'
MAX_ARGUMENT = 65536
MAX_SOURCE_BYTES = 16 * 1024 * 1024
SPAN = re.compile(r'(\d+):(\d+);|!(\d+)')
_building = False


@lru_cache(maxsize=1)
def _helper():
    global _building
    _building = True
    try:
        from flow_native_bootstrap import _build_helper, _expected_digest
        compiler = os.environ.get('CC', 'cc')
        resolved = shutil.which(compiler)
        if resolved is None:
            return None
        expected = _expected_digest(SOURCE)
        identity = b'\0'.join((SOURCE.read_bytes(), BOOTSTRAP.read_bytes(),
                               resolved.encode(), sys.platform.encode(),
                               platform.machine().encode(), b'-std=c11 -O2 -pthread'))
        key = sha256(identity).hexdigest()
        base = Path(os.environ.get('XDG_CACHE_HOME') or Path.home() / '.cache') / 'diagram' / 'lexer'
        try:
            base.mkdir(parents=True, exist_ok=True, mode=0o700)
        except OSError:
            return _build_helper(SOURCE, BOOTSTRAP, 'lexer')
        binary = base / key
        if binary.is_file():
            try:
                result = subprocess.run((str(binary), '--digest'), capture_output=True,
                                        text=True, timeout=10)
                if result.returncode == 0 and result.stdout.strip() == expected:
                    return None, binary
            except (OSError, subprocess.TimeoutExpired):
                pass
            binary.unlink(missing_ok=True)
        helper = _build_helper(SOURCE, BOOTSTRAP, 'lexer')
        if helper is None:
            return None
        try:
            with tempfile.TemporaryDirectory(prefix='.diagram-lexer-', dir=base) as directory:
                staged = Path(directory) / 'lexer'
                shutil.copy2(helper[1], staged)
                os.replace(staged, binary)
            return helper[0], binary
        except OSError:
            return helper
    finally:
        _building = False


def scan(source):
    """Return verified (offset, length) spans, or None for the Python fallback."""
    try:
        width = len(source.encode('utf-8'))
    except UnicodeEncodeError:
        return None
    if (_building or os.environ.get('DIAGRAM_LEXER') != 'native' or
            '\0' in source or width > MAX_SOURCE_BYTES):
        return None
    if not source:
        return []
    helper = _helper()
    if helper is None:
        return None
    from flow_native_bootstrap import NativeHelperTimeout, NativeTextMemoryError, _fragment
    # Large inputs need more wall time under AddressSanitizer. A slow optional
    # helper still returns control to the Python reference lexer after 120 s.
    timeout = min(120, 30 + width // 8192)
    try:
        if width <= MAX_ARGUMENT:
            payload = _fragment(helper, 'lexer', (source, 0, len(source)), timeout=timeout)
        else:
            payload = _fragment(helper, 'lexer', ('', 0, len(source)),
                                stdin_arg=0, stdin_text=source, timeout=timeout)
    except (NativeTextMemoryError, NativeHelperTimeout):
        return None
    if not payload:
        raise DiagramError('native Diagram lexer made no progress')
    spans = []
    cursor = 0
    position = 0
    while position < len(payload):
        match = SPAN.match(payload, position)
        if match is None:
            raise DiagramError('native Diagram lexer returned invalid spans')
        position = match.end()
        if match.group(3) is not None:
            if (position != len(payload) or int(match.group(3)) != cursor or
                    cursor >= len(source)):
                raise DiagramError('native Diagram lexer returned invalid error offset')
            raise DiagramError(f'unexpected character at offset {cursor}: {source[cursor]!r}')
        start, size = int(match.group(1)), int(match.group(2))
        if start != cursor or not 0 < size <= len(source) - start:
            raise DiagramError('native Diagram lexer returned invalid span boundary')
        spans.append((start, size))
        cursor += size
    if cursor != len(source):
        raise DiagramError('native Diagram lexer returned incomplete spans')
    return spans
