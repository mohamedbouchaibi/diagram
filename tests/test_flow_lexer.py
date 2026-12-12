"""Differential checks for the Diagram-authored native functional lexer."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from core import DiagramError
from flow_functional import compile_unit
from flow_lexer import _helper, scan
from flow_native import build_executable
from functional import TOKEN, Parser, encode
from modules import evaluate, prepare, with_arguments


class NativeLexer(unittest.TestCase):
    def setUp(self):
        # The native lexer is opt-in; these tests exercise it explicitly.
        patcher = patch.dict(os.environ, {'DIAGRAM_LEXER': 'native'})
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_python_lexer_is_the_default(self):
        with patch.dict(os.environ, {}, clear=False):
            os.environ.pop('DIAGRAM_LEXER', None)
            with patch('flow_lexer._helper', side_effect=AssertionError('native lexer used')):
                self.assertIsNone(scan('fun x -> x'))
                self.assertEqual(Parser('fun x -> x').ts[:3], ['fun', 'x', '->'])

    @unittest.skipUnless(shutil.which('cc'), 'C compiler required')
    def test_cached_native_helper_is_reused_and_rebuilt_if_corrupt(self):
        try:
            with tempfile.TemporaryDirectory() as directory, \
                 patch.dict(os.environ, {'XDG_CACHE_HOME': directory}):
                _helper.cache_clear()
                first = _helper()
                self.assertTrue(first[1].is_file())
                _helper.cache_clear()
                with patch('flow_native_bootstrap._build_helper',
                           side_effect=AssertionError('cache hit rebuilt helper')):
                    self.assertEqual(_helper()[1], first[1])
                first[1].unlink()
                first[1].write_text('corrupt binary')
                first[1].chmod(0o700)
                _helper.cache_clear()
                repaired = _helper()
                self.assertEqual(repaired[1], first[1])
                result = subprocess.run([repaired[1], '--digest'], capture_output=True,
                                        text=True, check=True)
                self.assertEqual(len(result.stdout.strip()), 64)
        finally:
            _helper.cache_clear()

    @unittest.skipUnless(shutil.which('cc'), 'C compiler required')
    def test_bootstrap_is_reproducible(self):
        root = Path(__file__).resolve().parents[1]
        generated = subprocess.run(
            [sys.executable, str(root / 'catlang.py'), 'flow-native-c',
             str(root / 'compiler' / 'lex_spans.df'), '--no-diagram-fold'],
            capture_output=True, text=True, check=True)
        self.assertEqual(generated.stdout,
                         (root / 'bootstrap' / 'lex_spans.c').read_text())

    @unittest.skipUnless(shutil.which('cc'), 'C compiler required')
    def test_repository_sources_match_python_reference(self):
        root = Path(__file__).resolve().parents[1]
        files = (sorted((root / 'compiler').glob('*.df')) +
                 sorted((root / 'examples').rglob('*.df')) +
                 sorted((root / 'stdlib').rglob('*.df')))
        self.assertGreater(len(files), 40)
        for path in files:
            source = path.read_text()
            expected = []
            offset = 0
            while offset < len(source):
                match = TOKEN.match(source, offset)
                if match is None:
                    raise AssertionError(f'Python lexer rejected repository source {path} at {offset}')
                expected.append((offset, match.end() - offset))
                offset = match.end()
            with self.subTest(path=path.relative_to(root)):
                self.assertEqual(scan(source), expected)

    @unittest.skipUnless(shutil.which('cc'), 'C compiler required')
    def test_unicode_errors_and_parser_use_native_spans(self):
        sources = ['let x = "é🙂\\n" in x', '// comment\nfun x -> x+1',
                   'a\u2003b', ':: -> == != <= >= && || ++ (){}[]<>:.,;=|+*/%-']
        for source in sources:
            expected = []
            offset = 0
            while offset < len(source):
                match = TOKEN.match(source, offset)
                self.assertIsNotNone(match)
                expected.append((offset, match.end() - offset))
                offset = match.end()
            self.assertEqual(scan(source), expected)
        with patch('flow_lexer.scan', wraps=scan) as native:
            Parser('fun x -> x+1')
            self.assertTrue(native.called)
        for source, offset in [('x!y', 1), ('"bad\\\n', 0), ('é', 0)]:
            with self.subTest(source=source), self.assertRaisesRegex(
                    DiagramError, f'unexpected character at offset {offset}'):
                Parser(source)
        with patch.dict('os.environ', {'DIAGRAM_LEXER': 'python'}):
            self.assertIsNone(scan('fun x -> x'))
            self.assertEqual(Parser('fun x -> x').ts[:3], ['fun', 'x', '->'])
        with patch('flow_lexer._helper', return_value=None):
            self.assertIsNone(scan('fun x -> x'))
            self.assertEqual(Parser('fun x -> x').ts[:3], ['fun', 'x', '->'])

    def test_invalid_helper_spans_are_rejected(self):
        with patch('flow_lexer._helper', return_value=(None, None)), \
             patch('flow_native_bootstrap._fragment', return_value='0:999;'):
            with self.assertRaisesRegex(DiagramError, 'invalid span boundary'):
                scan('abc')

    def test_native_helper_timeout_uses_fallback(self):
        from flow_native_bootstrap import NativeHelperTimeout, _fragment
        with patch('flow_native_bootstrap.subprocess.run',
                   side_effect=subprocess.TimeoutExpired('lexer', 1)):
            with self.assertRaises(NativeHelperTimeout):
                _fragment((None, Path('/unused')), 'lexer', ('x',), timeout=1)
        with patch('flow_lexer._helper', return_value=(None, None)), \
             patch('flow_native_bootstrap._fragment',
                   side_effect=NativeHelperTimeout('helper timed out')):
            self.assertIsNone(scan('fun x -> x'))
            self.assertEqual(Parser('fun x -> x').ts[:3], ['fun', 'x', '->'])

    @unittest.skipUnless(shutil.which('cc'), 'C compiler required')
    def test_single_process_and_large_stdin_source_are_linear(self):
        # Single helper process for ordinary files and >64 KiB files via stdin.
        from flow_native_bootstrap import _fragment
        medium = ''.join(f'let d{i} x = x + {i} in\n' for i in range(200)) + 'd199(1)\n'
        large = ''.join(f'let d{i} x = x + {i} in\n' for i in range(3000)) + 'd2999(1)\n'
        self.assertGreater(len(large.encode('utf-8')), 65536)
        for source in (medium, large):
            expected = []
            offset = 0
            while offset < len(source):
                match = TOKEN.match(source, offset)
                self.assertIsNotNone(match)
                expected.append((offset, match.end() - offset))
                offset = match.end()
            with patch('flow_native_bootstrap._fragment', wraps=_fragment) as wrapped:
                self.assertEqual(scan(source), expected)
                self.assertEqual(wrapped.call_count, 1)

    @unittest.skipUnless(shutil.which('cc'), 'C compiler required')
    def test_dense_and_large_sources_reclaim_memory_and_fallback_past_limit(self):
        from flow_native_bootstrap import NativeHelperTimeout, NativeTextMemoryError, _fragment
        dense = 'x ' * 85000
        megabyte = ''.join(f'let d{i} x = x + {i} in\n' for i in range(40000)) + 'd0(1)\n'
        self.assertGreater(len(megabyte.encode('utf-8')), 1024 * 1024)
        for source in (dense, megabyte):
            expected = []
            offset = 0
            while offset < len(source):
                match = TOKEN.match(source, offset)
                self.assertIsNotNone(match)
                expected.append((offset, match.end() - offset))
                offset = match.end()
            with patch('flow_native_bootstrap._fragment', wraps=_fragment) as wrapped:
                self.assertEqual(scan(source), expected)
                self.assertEqual(wrapped.call_count, 1)
                if source is megabyte:
                    self.assertGreater(wrapped.call_args.kwargs['timeout'], 30)
        # If serialized span output exceeds the 16 MiB native Text limit, fall back cleanly to Python.
        with patch('flow_native_bootstrap._fragment',
                   side_effect=NativeTextMemoryError('Text memory limit exhausted')):
            self.assertIsNone(scan('fun x -> x + 1'))
            self.assertEqual(Parser('fun x -> x + 1').ts[:4], ['fun', 'x', '->', 'x'])

    def test_unicode_lookup_parity(self):
        unit = prepare('fun text index -> (char_at(text,index),codepoint_at(text,index))')
        samples = [('aé🙂z', -1, '', -1), ('aé🙂z', 0, 'a', 97),
                   ('aé🙂z', 1, 'é', 233), ('aé🙂z', 2, '🙂', 128578),
                   ('aé🙂z', 3, 'z', 122), ('aé🙂z', 4, '', -1),
                   ('', 0, '', -1)]
        for source, index, char, point in samples:
            applied = with_arguments(unit, [source, index])
            self.assertEqual(encode(evaluate(applied)), [char, point])
            self.assertEqual(encode(evaluate(applied, engine='vm')), [char, point])
        for expression, position in [('char_at(text,index)', 0),
                                     ('codepoint_at(text,index)', 1)]:
            flow = compile_unit(prepare(f'fun text index -> {expression}'))
            for source, index, char, point in samples:
                self.assertEqual(flow.run([source, index]), ((char, point)[position],))
            if shutil.which('cc'):
                with tempfile.TemporaryDirectory() as directory:
                    binary = build_executable(flow, Path(directory) / 'lookup')
                    for source, index, char, point in samples:
                        result = subprocess.run([binary, source, str(index)],
                                                capture_output=True, text=True, check=True)
                        self.assertEqual(json.loads(result.stdout)['values'],
                                         [(char, point)[position]])


if __name__ == '__main__':
    unittest.main()
