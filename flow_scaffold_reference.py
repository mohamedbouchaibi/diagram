"""Python reference for the native C scaffold emitted from Diagram source.

Generated executables run without a step bound unless DIAGRAM_FUEL is set.
Calls are bounded by stack bytes, not a fixed depth: the program runs on a
512 MiB thread stack and a call fails cleanly (status 4) before exhausting it.
"""

STACK = [
    '#define DIAGRAM_STACK_BYTES ((size_t)512 << 20)',
    'static uintptr_t diagram_stack_base;',
    'static size_t diagram_stack_budget;',
    'static inline int diagram_stack_exhausted(void) {',
    '  char marker;',
    '  uintptr_t here = (uintptr_t)&marker;',
    '  if (!diagram_stack_base) return 0;',
    '  return (here < diagram_stack_base ? diagram_stack_base - here : here - diagram_stack_base) > diagram_stack_budget;',
    '}',
]

START = [
    'static int diagram_start(DiagramRun *run) {',
    '  pthread_attr_t attr;',
    '  pthread_t thread;',
    '  diagram_stack_budget = DIAGRAM_STACK_BYTES - ((size_t)1 << 20);',
    '  if (!pthread_attr_init(&attr)) {',
    '    int started = !pthread_attr_setstacksize(&attr, DIAGRAM_STACK_BYTES) &&',
    '                  !pthread_create(&thread, &attr, diagram_run, run);',
    '    pthread_attr_destroy(&attr);',
    '    if (started) { pthread_join(thread, NULL); return run->status; }',
    '  }',
    '  diagram_stack_budget = (size_t)4 << 20;',
    '  diagram_run(run);',
    '  return run->status;',
    '}',
]

FUEL = [
    '  uint64_t fuel = UINT64_MAX;',
    '  const char *fuel_text = getenv("DIAGRAM_FUEL");',
    '  if (fuel_text) {',
    '    char *fuel_end;',
    '    errno = 0;',
    '    uintmax_t fuel_value = strtoumax(fuel_text, &fuel_end, 10);',
    "    if (errno == ERANGE || !fuel_text[0] || *fuel_end || fuel_text[0] == '-' || !fuel_value) {",
    '      fputs("DIAGRAM_FUEL must be a positive integer\\n", stderr);',
    '      return 2;',
    '    }',
    '    fuel = (uint64_t)fuel_value;',
    '  }',
]


def reference_scaffold(value_mode, width, out_width, digest, param_count, memory_limit):
    register_type = 'Value' if value_mode else 'int64_t'
    header = [
        ('/* Diagram native Text flow: checked UTF-8 scalar execution. */' if value_mode
         else '/* Diagram native flow v1: generated from a checked flow artifact. */'),
        '#define _POSIX_C_SOURCE 200809L',
        '#include <stdint.h>', '#include <inttypes.h>', '#include <stddef.h>',
        '#include <stdio.h>', '#include <stdlib.h>', '#include <string.h>',
        '#include <errno.h>', '#include <pthread.h>',
        f'#define ARG_WIDTH {width}', f'#define OUT_WIDTH {out_width}',
        f'static const char *diagram_digest = "{digest}";',
        *STACK,
    ]
    if value_mode:
        run_open = [
            'static int run_block(int block, const Value *initial, Value *out, uint64_t *fuel, unsigned depth, size_t *memory) {',
            '  (void)depth; (void)memory;',
            '  TextAllocHdr *gc_mark = text_gc_enter(depth);',
            '  Value args[ARG_WIDTH] = {0};',
            '  for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = initial[i];',
            '  for (;;) {', '    if (text_gc_poll(args, ARG_WIDTH, gc_mark, memory)) return 6;', '    switch (block) {',
        ]
        runner = [
            'typedef struct { const Value *input; Value *output; uint64_t *fuel; size_t *memory; int status; } DiagramRun;',
            'static void *diagram_run(void *data) {',
            '  DiagramRun *run = data;',
            '  char base;',
            '  diagram_stack_base = (uintptr_t)&base;',
            '  run->status = run_block(0, run->input, run->output, run->fuel, 0, run->memory);',
            '  return NULL;',
            '}',
        ]
        main_middle = [
            '  Value output[OUT_WIDTH] = {0};', *FUEL,
            f'  size_t memory = {memory_limit};',
            '  DiagramRun run = {input, output, &fuel, &memory, 0};',
            '  int status = diagram_start(&run);',
            '  if (status) {',
            '    const char *errors[] = {"ok", "integer overflow", "invalid block", "fuel exhausted", "call depth exceeded", "integer division by zero", "Text memory limit exhausted", "invalid internal UTF-8 Text"};',
            '    fprintf(stderr, "%s\\n", status <= 7 ? errors[status] : "native flow failure");',
            '    return 3;', '  }', '  fputs("{\\"values\\":[", stdout);',
        ]
    else:
        run_open = [
            'static int run_block(int block, const int64_t *initial, int64_t *out, uint64_t *fuel, unsigned depth) {',
            '  int64_t args[ARG_WIDTH] = {0};',
            '  for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = initial[i];',
            '  for (;;) {', '    switch (block) {',
        ]
        runner = [
            'typedef struct { const int64_t *input; int64_t *output; uint64_t *fuel; int status; } DiagramRun;',
            'static void *diagram_run(void *data) {',
            '  DiagramRun *run = data;',
            '  char base;',
            '  diagram_stack_base = (uintptr_t)&base;',
            '  run->status = run_block(0, run->input, run->output, run->fuel, 0);',
            '  return NULL;',
            '}',
        ]
        main_middle = [
            '  int64_t output[OUT_WIDTH] = {0};', *FUEL,
            '  DiagramRun run = {input, output, &fuel, 0};',
            '  int status = diagram_start(&run);',
            '  if (status) {',
            '    const char *errors[] = {"ok", "integer overflow", "invalid block", "fuel exhausted", "call depth exceeded", "integer division by zero"};',
            '    fprintf(stderr, "%s\\n", status <= 5 ? errors[status] : "native flow failure");',
            '    return 3;', '  }', '  fputs("{\\"values\\":[", stdout);',
        ]
    return {
        'header': header,
        'run_open': run_open,
        'tick': ['        if (!*fuel) return 3;', '        --*fuel;'],
        'case_close': '      }',
        'run_close': ['      default: return 2;', '    }', '  }', '}'],
        'main_open': [
            *runner, *START,
            'int main(int argc, char **argv) {',
            '  if (argc == 2 && strcmp(argv[1], "--digest") == 0) { puts(diagram_digest); return 0; }',
            f'  if (argc != {param_count + 1}) {{ fputs("wrong argument count\\n", stderr); return 2; }}',
            f'  {register_type} input[ARG_WIDTH] = {{0}};',
        ],
        'main_middle': main_middle,
        'main_close': ['  fputs("]}\\n", stdout);', '  return 0;', '}', ''],
    }


def reference_case(value_mode, block, start, count):
    kind = 'Value' if value_mode else 'int64_t'
    return {'open': f'      case {block}: {{',
            'regs': [f'        {kind} r{i} = args[{i}];'
                     for i in range(start, start + count)]}
