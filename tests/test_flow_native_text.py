"""Unicode Text and Unit in standalone flow executables."""
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

from core import DiagramError
from flow_ir import Program
from flow_native import build_executable


def program(results, blocks):
    return Program.from_data({'format': 'diagram-flow-v1', 'results': results,
                              'blocks': blocks})


def _asan_options():
    existing = os.environ.get('ASAN_OPTIONS', '')
    return (f'{existing}:detect_stack_use_after_return=0'
            if existing else 'detect_stack_use_after_return=0')


def _make_asan_wrapper(directory):
    """Build a temporary ASan compiler wrapper if the host toolchain supports it."""
    base_cc = os.environ.get('CC', 'cc')
    if shutil.which(base_cc) is None:
        return None
    wrapper = Path(directory) / 'cc-asan'
    wrapper.write_text(
        '#!/bin/sh\n'
        f'exec {shlex.quote(base_cc)} -fsanitize=address -fno-omit-frame-pointer -g "$@"\n',
        encoding='ascii',
    )
    wrapper.chmod(0o755)
    probe_c = Path(directory) / 'asan_probe.c'
    probe_bin = Path(directory) / 'asan_probe'
    probe_c.write_text('int main(void) { return 0; }\n', encoding='ascii')
    compile_res = subprocess.run(
        [str(wrapper), '-std=c11', '-pthread', str(probe_c), '-o', str(probe_bin)],
        capture_output=True, text=True, timeout=30,
    )
    if compile_res.returncode != 0:
        return None
    run_res = subprocess.run(
        [str(probe_bin)], capture_output=True, text=True, timeout=30,
        env={**os.environ, 'ASAN_OPTIONS': _asan_options()},
    )
    if run_res.returncode != 0:
        return None
    return str(wrapper)


@unittest.skipUnless(shutil.which(os.environ.get('CC', 'cc')), 'C compiler required')
class NativeText(unittest.TestCase):
    def run_binary(self, executable, *args, input_text=None, extra_env=None):
        env = {**os.environ, 'PYTHONHOME': '/no-python-runtime'}
        if extra_env:
            env.update(extra_env)
        return subprocess.run([executable, *args], input=input_text,
                              capture_output=True, text=True, env=env)

    def test_unicode_upper_and_reverse_match_reference(self):
        for operation in ('upper', 'reverse'):
            source = program(['Text'], [{'params': ['Text'], 'ops': [[operation, 0]],
                                         'end': ['return', [1]]}])
            with tempfile.TemporaryDirectory() as directory:
                executable = build_executable(source, Path(directory) / 'text')
                for value in ('', 'Straße', 'ǰığ🙂', 'e\u0301', 'İstanbul', 'é\n"\\'):
                    with self.subTest(operation=operation, value=value):
                        result = self.run_binary(executable, value)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(json.loads(result.stdout)['values'],
                                         list(source.run([value])))

    def test_mixed_text_unit_and_json_escaping(self):
        mixed = program(['Text', 'Int'], [{'params': ['Text', 'Int'],
                                          'ops': [['to_text', 1], ['concat', 0, 2],
                                                  ['length', 3]],
                                          'end': ['return', [3, 4]]}])
        with tempfile.TemporaryDirectory() as directory:
            executable = build_executable(mixed, Path(directory) / 'mixed')
            result = self.run_binary(executable, 'é🙂', '-17')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)['values'], ['é🙂-17', 5])

            escaped = program(['Text'], [{'params': [],
                                          'ops': [['const', 'a\x00\n"\\\u2028']],
                                          'end': ['return', [0]]}])
            binary = build_executable(escaped, Path(directory) / 'escaped')
            self.assertEqual(json.loads(self.run_binary(binary).stdout)['values'],
                             list(escaped.run([])))

            unit = program(['Unit', 'Int'], [{'params': ['Unit', 'Int'],
                                             'ops': [['const', None]],
                                             'end': ['return', [2, 1]]}])
            binary = build_executable(unit, Path(directory) / 'unit')
            self.assertEqual(json.loads(self.run_binary(binary, 'null', '7').stdout)['values'],
                             [None, 7])
            self.assertIn('expected null', self.run_binary(binary, '()', '7').stderr)

    def test_text_branch_and_call(self):
        branched = program(['Text'], [
            {'params': ['Text', 'Bool'], 'ops': [],
             'end': ['branch', 1, 1, [0], 2, [0]]},
            {'params': ['Text'], 'ops': [['upper', 0]], 'end': ['return', [1]]},
            {'params': ['Text'], 'ops': [['reverse', 0]], 'end': ['return', [1]]},
        ])
        called = program(['Text'], [
            {'params': ['Text'], 'ops': [['call', 1, [0]]], 'end': ['return', [1]]},
            {'params': ['Text'], 'ops': [['upper', 0]], 'end': ['return', [1]]},
        ])
        with tempfile.TemporaryDirectory() as directory:
            branch_binary = build_executable(branched, Path(directory) / 'branch')
            call_binary = build_executable(called, Path(directory) / 'call')
            for flag in ('true', 'false'):
                result = self.run_binary(branch_binary, 'Straße', flag)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(json.loads(result.stdout)['values'],
                                 list(branched.run(['Straße', flag == 'true'])))
            result = self.run_binary(call_binary, 'Straße')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)['values'], ['STRASSE'])

    def test_invalid_utf8_and_explicit_text_limits(self):
        identity = program(['Text'], [{'params': ['Text'], 'ops': [],
                                       'end': ['return', [0]]}])
        with tempfile.TemporaryDirectory() as directory:
            executable = build_executable(identity, Path(directory) / 'identity')
            for bad in (b'\xff', b'\xc0\xaf', b'\xed\xa0\x80',
                        b'\xf4\x90\x80\x80', b'\xe2\x82'):
                with self.subTest(bad=bad):
                    invalid = subprocess.run([os.fsencode(executable), bad],
                                             capture_output=True)
                    self.assertEqual(invalid.returncode, 2)
                    self.assertIn(b'valid UTF-8', invalid.stderr)

        for value, message in (('\ud800', 'surrogate'), ('x' * 65537, '65536')):
            with self.subTest(message=message):
                constant = program(['Text'], [{'params': [], 'ops': [['const', value]],
                                               'end': ['return', [0]]}])
                with self.assertRaisesRegex(DiagramError, message):
                    build_executable(constant, Path(tempfile.gettempdir()) / 'invalid-text')

    def test_text_memory_budget(self):
        doubling = program(['Text'], [
            {'params': ['Text', 'Int'], 'ops': [], 'end': ['jump', 1, [0, 1]]},
            {'params': ['Text', 'Int'], 'ops': [['const', 0], ['gt_int', 1, 2]],
             'end': ['branch', 3, 2, [0, 1], 3, [0]]},
            {'params': ['Text', 'Int'], 'ops': [['concat', 0, 0], ['dec', 1]],
             'end': ['jump', 1, [2, 3]]},
            {'params': ['Text'], 'ops': [], 'end': ['return', [0]]},
        ])
        with tempfile.TemporaryDirectory() as directory:
            executable = build_executable(doubling, Path(directory) / 'doubling')
            result = self.run_binary(executable, 'x', '25')
            self.assertEqual(result.returncode, 3)
            self.assertIn('Text memory limit exhausted', result.stderr)

    def test_text_memory_reclamation_persistence_and_nested_calls(self):
        from flow_functional import compile_unit
        from modules import prepare

        # 1. Dead temporaries are reclaimed across >40 MiB cumulative allocations.
        churn_src = (
            'let rec churn (n : Int) (acc : Text) =\n'
            '  if n == 0 then acc\n'
            '  else\n'
            '    let tmp = to_text(n) ++ ":discarded-payload:" ++ to_text(n) in\n'
            '    churn(n - 1, to_text(length(tmp)))\n'
            'in fun (n : Int) -> churn(n, "")'
        )
        # 2. Persistent branching on a growing chunk survives GC without aliasing corruption.
        branch_src = (
            'let rec grow (n : Int) (acc : Text) =\n'
            '  if n == 0 then acc else grow(n - 1, acc ++ "0123456789abcdef")\n'
            'in\n'
            'let rec spin (n : Int) (a : Text) (x : Text) (y : Text) =\n'
            '  if n == 0 then\n'
            '    to_text(length(a)) ++ ":" ++ char_at(x, 512) ++ ":" ++ char_at(y, 512) ++ ":" ++ to_text(length(x))\n'
            '  else\n'
            '    let trash = to_text(n) ++ ":temporary-garbage:" ++ to_text(n) in\n'
            '    if length(trash) < 0 then trash else spin(n - 1, a, x, y)\n'
            'in fun (n : Int) ->\n'
            '  let a = grow(32, "") in\n'
            '  let x = a ++ "LEFT" in\n'
            '  let y = a ++ "RIGHT" in\n'
            '  spin(n, a, x, y)'
        )
        # 3. Non-tail callee (depth == 1) reclaims its own loop garbage while preserving caller locals.
        nested_src = (
            'let rec burn (n : Int) (last : Text) =\n'
            '  if n == 0 then last\n'
            '  else\n'
            '    let tmp = to_text(n) ++ ":inner-garbage:" ++ to_text(n) in\n'
            '    burn(n - 1, to_text(length(tmp)))\n'
            'in fun (n : Int) ->\n'
            '  let prefix = to_text(n) ++ ":kept:" ++ to_text(n + 1) in\n'
            '  let inner = burn(n, "") in\n'
            '  prefix ++ "=" ++ inner'
        )
        # 4. Two live strings totaling >16 MiB still fail cleanly with status 6.
        two_live_src = (
            'let rec dbl (n : Int) (s : Text) =\n'
            '  if n == 0 then s else dbl(n - 1, s ++ s)\n'
            'in fun (k : Int) ->\n'
            '  let a = dbl(k, "a") in\n'
            '  let b = dbl(k, "b") in\n'
            '  let c = dbl(20, "c") in\n'
            '  to_text(length(a) + length(b) + length(c))'
        )
        # 5. Rope node allocated in a pre-mark slab pointing to an in-scope child must
        #    not dangle after GC sweep (ASan heap-use-after-free regression).
        rope_premark_slab_src = (
            'let rec grow s k = if k <= 0 then s else grow(s ++ "abcdefghij", k - 1) in\n'
            'let rec loop base i keep acc = if i <= 0 then acc else\n'
            '  let seen = if length(keep) > 0 then codepoint_at(keep, 4000) + codepoint_at(keep, 7) else 0 in\n'
            '  let big = reverse(base) in\n'
            '  let other = big ++ "y" in\n'
            '  loop(base, i - 1, other, acc + seen) in\n'
            'let wrap base n = let r = loop(base, n, "", 0) in r + 1 in\n'
            'fun (n : Int) -> let base = grow("0123456789", 500) in let r = wrap(base, n) in (r, length(base))'
        )
        # 6. Nested/aliased ropes in a pre-mark slab with char_at slice and stdin input
        #    survive GC and exit cleanly without ASan/LSan errors.
        nested_rope_stdin_src = (
            'let rec grow s k = if k <= 0 then s else grow(s ++ "0123456789", k - 1) in\n'
            'let rec loop base i a b acc = if i <= 0 then acc else\n'
            '  let hit = if length(a) > 0 then\n'
            '    codepoint_at(a, 10) + codepoint_at(b, 5010) + codepoint_at(b, 5011) + codepoint_at(b, 5012)\n'
            '  else 0 in\n'
            '  let rev = reverse(base) in\n'
            '  let r = (rev ++ "X") ++ (char_at(rev, 5) ++ "Y") in\n'
            '  loop(base, i - 1, r, r, acc + hit) in\n'
            'let wrap base n = loop(base, n, "", "", 0) in\n'
            'fun (seed : Text) (n : Int) -> let base = grow(seed, 500) in wrap(base, n)'
        )
        churn_prog = compile_unit(prepare(churn_src))
        branch_prog = compile_unit(prepare(branch_src))
        nested_prog = compile_unit(prepare(nested_src))
        two_live_prog = compile_unit(prepare(two_live_src))
        rope_premark_prog = compile_unit(prepare(rope_premark_slab_src))
        nested_rope_prog = compile_unit(prepare(nested_rope_stdin_src))

        with tempfile.TemporaryDirectory() as directory:
            d = Path(directory)
            compilers = [('cc', None)]
            asan_wrapper = _make_asan_wrapper(d)
            if asan_wrapper is not None:
                compilers.append(('asan', asan_wrapper))

            for label, compiler in compilers:
                extra_env = {'ASAN_OPTIONS': _asan_options()} if label == 'asan' else None
                with self.subTest(compiler=label):
                    churn_bin = build_executable(churn_prog, d / f'churn_{label}', compiler=compiler)
                    res = self.run_binary(churn_bin, '250000', extra_env=extra_env)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    self.assertEqual(json.loads(res.stdout)['values'], ['21'])

                    branch_bin = build_executable(branch_prog, d / f'branch_{label}', compiler=compiler)
                    res = self.run_binary(branch_bin, '120000', extra_env=extra_env)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    self.assertEqual(json.loads(res.stdout)['values'], ['512:L:R:516'])

                    nested_bin = build_executable(nested_prog, d / f'nested_{label}', compiler=compiler)
                    res = self.run_binary(nested_bin, '200000', extra_env=extra_env)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    self.assertEqual(json.loads(res.stdout)['values'], ['200000:kept:200001=17'])

                    live_bin = build_executable(two_live_prog, d / f'two_live_{label}', compiler=compiler)
                    res = self.run_binary(live_bin, '23', extra_env=extra_env)
                    self.assertEqual(res.returncode, 3, res.stderr)
                    self.assertIn('Text memory limit exhausted', res.stderr)

                    rope_bin = build_executable(rope_premark_prog, d / f'rope_premark_{label}', compiler=compiler)
                    res = self.run_binary(rope_bin, '2000', extra_env=extra_env)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    self.assertEqual(json.loads(res.stdout)['values'], [409796, 5010])

                    nested_rope_bin = build_executable(nested_rope_prog, d / f'nested_rope_{label}', compiler=compiler)
                    stdin_env = {'DIAGRAM_STDIN_ARG': '0', **(extra_env or {})}
                    res = self.run_binary(nested_rope_bin, 'ignored', '500',
                                          input_text='0123456789',
                                          extra_env=stdin_env)
                    self.assertEqual(res.returncode, 0, res.stderr)
                    self.assertEqual(json.loads(res.stdout)['values'], [142714])

    def test_cat_source_builds_without_python_runtime(self):
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory) / 'shout'
            build = subprocess.run([sys.executable, root / 'catlang.py',
                                    'flow-native-build', root / 'examples' / 'demo.cat',
                                    executable, '--name', 'shout'],
                                   cwd=root, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            result = self.run_binary(executable, 'Straße')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)['values'], ['STRASSE'])

    def test_text_depth_and_block_limits(self):
        recursive = program(['Text'], [
            {'params': ['Text'], 'ops': [['call', 0, [0]]], 'end': ['return', [1]]},
        ])
        with tempfile.TemporaryDirectory() as directory:
            executable = build_executable(recursive, Path(directory) / 'recursive')
            result = self.run_binary(executable, 'x')
            self.assertEqual(result.returncode, 3)
            self.assertIn('call depth exceeded', result.stderr)
        too_large = program(['Text'], [
            {'params': ['Text'], 'ops': [['const', None]] * 257,
             'end': ['return', [0]]},
        ])
        with self.assertRaisesRegex(DiagramError, '256 operations'):
            build_executable(too_large, Path(tempfile.gettempdir()) / 'too-large-text')


if __name__ == '__main__':
    unittest.main()
