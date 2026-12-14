"""Unicode Text and Unit host code generation for checked scalar flow.

Generated binaries carry the build Python's Unicode uppercase mapping. Text is
UTF-8 at the CLI boundary, with explicit rejection of invalid input bytes.
"""
from __future__ import annotations

from functools import lru_cache
from hashlib import sha256
from pathlib import Path

from core import DiagramError
from native import _literal
from flow_ir import LIST_OPS, LIST_TYPES
from flow_list_heap import (HEAP_HEADER, LIST_CODES, heap_setup, reference_list_input,
                            reference_list_operation, root_declarations, root_maps,
                            rooted_operation)

MAX_TEXT_CONSTANT = 65536
MAX_TEXT_MEMORY = 16 * 1024 * 1024
MAX_TEXT_WIDTH = 64
MAX_TEXT_BLOCK_OPS = 256
UPPER_TABLE = Path(__file__).resolve().parent / 'runtime' / 'unicode_upper_15_0.txt'


def _bytes_literal(data: bytes) -> str:
    return '"' + ''.join(f'\\{byte:03o}' for byte in data) + '"'


def _constant(value: str) -> bytes:
    try:
        data = value.encode('utf-8')
    except UnicodeEncodeError as error:
        raise DiagramError('native Text constant contains an invalid Unicode surrogate') from error
    if len(data) > MAX_TEXT_CONSTANT:
        raise DiagramError('native Text constant exceeds 65536 UTF-8 bytes')
    return data


@lru_cache(maxsize=1)
def _upper_table():
    result = []
    raw = UPPER_TABLE.read_text(encoding='ascii').splitlines()
    if not raw or raw[0] != '# Diagram Unicode uppercase table; UCD 15.0.0; scalar to UTF-8 bytes.':
        raise DiagramError('invalid frozen Unicode uppercase table header')
    previous = -1
    for row in raw[1:]:
        code_hex, bytes_hex = row.split(' ')
        code, mapped = int(code_hex, 16), bytes.fromhex(bytes_hex)
        if code <= previous or code > 0x10FFFF or 0xD800 <= code <= 0xDFFF or not mapped:
            raise DiagramError('invalid frozen Unicode uppercase table entry')
        mapped.decode('utf-8')
        result.append((code, mapped))
        previous = code
    return tuple(result)


RUNTIME = r'''
#define DIAGRAM_TEXT_LIMIT ((size_t)16 * 1024 * 1024)
#define DIAGRAM_SLAB_SIZE ((size_t)65536)
#define DIAGRAM_GC_MIN_STEP ((size_t)512 * 1024)

typedef struct TextAllocHdr {
  struct TextAllocHdr *next;
  size_t bytes;
  size_t used;
  size_t cap;
  unsigned char is_chunk;
  unsigned char in_scope;
  unsigned char keep;
} TextAllocHdr;

typedef struct TextRope TextRope;
typedef struct {
  const unsigned char *s;
  size_t len;
  const TextRope *rope;
  TextAllocHdr *owner;
} TextRef;
struct TextRope { TextRef left; TextRef right; };
typedef struct {
  int64_t n;
  const unsigned char *s;
  size_t len;
  const TextRope *rope;
  TextAllocHdr *owner;
} Value;
#define DIAGRAM_MAYBE_UNUSED __attribute__((unused))

typedef struct {
  const unsigned char *s;
  size_t len;
  int64_t index;
  size_t pos;
  TextAllocHdr *owner;
} TextCursor;
typedef struct TextStdinBuf {
  struct TextStdinBuf *next;
  unsigned char *buf;
} TextStdinBuf;
static TextCursor diagram_cursor = {NULL, 0, 0, 0, NULL};

static TextAllocHdr *diagram_arena_head = NULL;
static size_t diagram_arena_bytes = 0;
static size_t diagram_gc_since = 0;
static size_t diagram_gc_limit = DIAGRAM_GC_MIN_STEP;
static TextAllocHdr *diagram_slab_hdr = NULL;
static unsigned char *diagram_slab = NULL;
static size_t diagram_slab_left = 0;
static TextStdinBuf *diagram_stdin_head = NULL;
static int diagram_cleanup_registered = 0;

static DIAGRAM_MAYBE_UNUSED void text_arena_free_all(void) {
  TextAllocHdr *h = diagram_arena_head;
  while (h) {
    TextAllocHdr *next = h->next;
    free(h);
    h = next;
  }
  diagram_arena_head = NULL;
  diagram_arena_bytes = 0;
  diagram_gc_since = 0;
  diagram_gc_limit = DIAGRAM_GC_MIN_STEP;
  diagram_slab_hdr = NULL;
  diagram_slab = NULL;
  diagram_slab_left = 0;
  diagram_cursor.s = NULL;
  diagram_cursor.len = 0;
  diagram_cursor.index = 0;
  diagram_cursor.pos = 0;
  diagram_cursor.owner = NULL;
  TextStdinBuf *sb = diagram_stdin_head;
  while (sb) {
    TextStdinBuf *next = sb->next;
    free(sb->buf);
    free(sb);
    sb = next;
  }
  diagram_stdin_head = NULL;
}

static inline DIAGRAM_MAYBE_UNUSED void text_arena_register_cleanup(void) {
  if (!diagram_cleanup_registered) {
    diagram_cleanup_registered = 1;
    (void)atexit(text_arena_free_all);
  }
}

static inline DIAGRAM_MAYBE_UNUSED TextAllocHdr *text_gc_enter(unsigned depth) {
  return depth ? diagram_arena_head : NULL;
}

static inline DIAGRAM_MAYBE_UNUSED int text_alloc_raw(size_t size, size_t *memory, void **out, TextAllocHdr **owner_out) {
  size_t aligned = (size + 7u) & ~(size_t)7u;
  if (aligned < size || aligned > *memory) return 6;
  if (aligned <= 4096) {
    if (!diagram_slab_hdr || diagram_slab_left < aligned) {
      TextAllocHdr *hdr = malloc(sizeof(TextAllocHdr) + DIAGRAM_SLAB_SIZE);
      if (!hdr) return 6;
      hdr->next = diagram_arena_head;
      hdr->bytes = 0;
      hdr->used = 0;
      hdr->cap = DIAGRAM_SLAB_SIZE;
      hdr->is_chunk = 0;
      hdr->in_scope = 0;
      hdr->keep = 0;
      diagram_arena_head = hdr;
      diagram_slab_hdr = hdr;
      diagram_slab = (unsigned char *)(hdr + 1);
      diagram_slab_left = DIAGRAM_SLAB_SIZE;
      text_arena_register_cleanup();
    }
    *out = diagram_slab;
    *owner_out = diagram_slab_hdr;
    diagram_slab += aligned;
    diagram_slab_left -= aligned;
    diagram_slab_hdr->bytes += aligned;
    diagram_arena_bytes += aligned;
    diagram_gc_since += aligned;
    *memory -= aligned;
    return 0;
  }
  TextAllocHdr *hdr = malloc(sizeof(TextAllocHdr) + aligned);
  if (!hdr) return 6;
  hdr->next = diagram_arena_head;
  hdr->bytes = aligned;
  hdr->used = aligned;
  hdr->cap = aligned;
  hdr->is_chunk = 0;
  hdr->in_scope = 0;
  hdr->keep = 0;
  diagram_arena_head = hdr;
  diagram_arena_bytes += aligned;
  diagram_gc_since += aligned;
  *memory -= aligned;
  text_arena_register_cleanup();
  *out = (void *)(hdr + 1);
  *owner_out = hdr;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_alloc_chunk(size_t cap, size_t *memory, TextAllocHdr **out) {
  if (cap > DIAGRAM_TEXT_LIMIT || cap > *memory) return 6;
  TextAllocHdr *hdr = malloc(sizeof(TextAllocHdr) + cap + 1);
  if (!hdr) return 6;
  hdr->next = diagram_arena_head;
  hdr->bytes = cap;
  hdr->used = 0;
  hdr->cap = cap;
  hdr->is_chunk = 1;
  hdr->in_scope = 0;
  hdr->keep = 0;
  diagram_arena_head = hdr;
  diagram_arena_bytes += cap;
  diagram_gc_since += cap;
  *memory -= cap;
  text_arena_register_cleanup();
  *out = hdr;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_alloc(size_t len, size_t *memory, unsigned char **out, TextAllocHdr **owner_out) {
  if (len == SIZE_MAX) return 6;
  void *p = NULL;
  if (text_alloc_raw(len + 1, memory, &p, owner_out)) return 6;
  unsigned char *bytes = p;
  bytes[len] = 0;
  *out = bytes;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_copy_bytes(Value input, unsigned char *dst) {
  if (!input.rope) {
    if (input.len) memcpy(dst, input.s, input.len);
    return 0;
  }
  size_t cap = 64, sp = 0, written = 0;
  TextRef *stack = malloc(cap * sizeof(TextRef));
  if (!stack) return 6;
  TextRef cur = {input.s, input.len, input.rope, input.owner};
  for (;;) {
    while (cur.rope) {
      if (sp == cap) {
        size_t next = cap * 2;
        TextRef *grown = realloc(stack, next * sizeof(TextRef));
        if (!grown) { free(stack); return 6; }
        stack = grown;
        cap = next;
      }
      stack[sp++] = cur.rope->right;
      cur = cur.rope->left;
    }
    if (cur.len) {
      memcpy(dst + written, cur.s, cur.len);
      written += cur.len;
    }
    if (!sp) break;
    cur = stack[--sp];
  }
  free(stack);
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_rope_in_scope(Value input) {
  if (input.owner && input.owner->in_scope) return 1;
  if (!input.rope) return 0;
  size_t cap = 64, sp = 0;
  TextRef *stack = malloc(cap * sizeof(TextRef));
  if (!stack) return -1;
  TextRef cur = {input.s, input.len, input.rope, input.owner};
  for (;;) {
    while (cur.rope) {
      if (cur.owner && cur.owner->in_scope) { free(stack); return 1; }
      if (sp == cap) {
        if (cap > SIZE_MAX / 2 / sizeof(TextRef)) { free(stack); return -1; }
        size_t next = cap * 2;
        TextRef *grown = realloc(stack, next * sizeof(TextRef));
        if (!grown) { free(stack); return -1; }
        stack = grown;
        cap = next;
      }
      stack[sp++] = cur.rope->right;
      cur = cur.rope->left;
    }
    if (cur.owner && cur.owner->in_scope) { free(stack); return 1; }
    if (!sp) break;
    cur = stack[--sp];
  }
  free(stack);
  return 0;
}

static DIAGRAM_MAYBE_UNUSED int text_gc_collect(Value *args, size_t arg_count, TextAllocHdr *mark, size_t *memory) {
  TextAllocHdr *scope_head = diagram_arena_head;
  if (scope_head == mark) {
    diagram_gc_since = 0;
    return 0;
  }
  for (TextAllocHdr *h = scope_head; h && h != mark; h = h->next) {
    h->in_scope = 1;
    h->keep = 0;
  }
  TextAllocHdr *new_head = NULL;
  TextAllocHdr *new_tail = NULL;
  size_t new_bytes = 0;
  Value seen_old[64];
  Value seen_new[64];
  size_t seen_count = 0;

  for (size_t i = 0; i < arg_count; ++i) {
    Value *v = &args[i];
    if (!v->rope) {
      if (!v->owner || !v->owner->in_scope) continue;
    }
    int matched = 0;
    for (size_t j = 0; j < seen_count; ++j) {
      if (seen_old[j].s == v->s && seen_old[j].len == v->len &&
          seen_old[j].rope == v->rope && seen_old[j].owner == v->owner) {
        *v = seen_new[j];
        matched = 1;
        break;
      }
    }
    if (matched) continue;
    if (v->rope) {
      int in_scope = text_rope_in_scope(*v);
      if (in_scope < 0) {
        for (TextAllocHdr *h = scope_head; h && h != mark; h = h->next) { h->in_scope = 0; h->keep = 0; }
        while (new_head) { TextAllocHdr *n = new_head->next; free(new_head); new_head = n; }
        return 6;
      }
      if (!in_scope) continue;
    }
    if (!v->rope && v->owner && v->owner->is_chunk) {
      unsigned char *base = (unsigned char *)(v->owner + 1);
      if (v->s == base && v->len * 2 >= v->owner->cap) {
        v->owner->keep = 1;
        if (seen_count < 64) {
          seen_old[seen_count] = *v;
          seen_new[seen_count] = *v;
          ++seen_count;
        }
        continue;
      }
    }
    if (v->len > DIAGRAM_TEXT_LIMIT) {
      for (TextAllocHdr *h = scope_head; h && h != mark; h = h->next) { h->in_scope = 0; h->keep = 0; }
      while (new_head) { TextAllocHdr *n = new_head->next; free(new_head); new_head = n; }
      return 6;
    }
    size_t ecap = v->len;
    if (ecap > 0) {
      size_t grow = ecap < (256u * 1024u) ? (ecap * 2) : (ecap + ecap / 4);
      if (grow < 256) grow = 256;
      size_t soft_max = DIAGRAM_TEXT_LIMIT > (256u * 1024u) ? (DIAGRAM_TEXT_LIMIT - (256u * 1024u)) : DIAGRAM_TEXT_LIMIT;
      size_t near_max = DIAGRAM_TEXT_LIMIT > (32u * 1024u) ? (DIAGRAM_TEXT_LIMIT - (32u * 1024u)) : DIAGRAM_TEXT_LIMIT;
      if (ecap <= soft_max) {
        if (grow > soft_max) grow = soft_max;
      } else if (ecap <= near_max) {
        grow = near_max;
      } else {
        grow = DIAGRAM_TEXT_LIMIT;
      }
      ecap = grow;
    } else {
      ecap = 1;
    }
    TextAllocHdr *nh = malloc(sizeof(TextAllocHdr) + ecap + 1);
    if (!nh) {
      for (TextAllocHdr *h = scope_head; h && h != mark; h = h->next) { h->in_scope = 0; h->keep = 0; }
      while (new_head) { TextAllocHdr *n = new_head->next; free(new_head); new_head = n; }
      return 6;
    }
    unsigned char *nbase = (unsigned char *)(nh + 1);
    if (text_copy_bytes(*v, nbase)) {
      free(nh);
      for (TextAllocHdr *h = scope_head; h && h != mark; h = h->next) { h->in_scope = 0; h->keep = 0; }
      while (new_head) { TextAllocHdr *n = new_head->next; free(new_head); new_head = n; }
      return 6;
    }
    nbase[v->len] = 0;
    nh->next = new_head;
    nh->bytes = ecap;
    nh->used = v->len;
    nh->cap = ecap;
    nh->is_chunk = 1;
    nh->in_scope = 0;
    nh->keep = 0;
    new_head = nh;
    if (!new_tail) new_tail = nh;
    new_bytes += ecap;

    Value old_v = *v;
    v->s = nbase;
    v->rope = NULL;
    v->owner = nh;
    if (seen_count < 64) {
      seen_old[seen_count] = old_v;
      seen_new[seen_count] = *v;
      ++seen_count;
    }
  }

  TextAllocHdr *kept_head = mark;
  TextAllocHdr *h = scope_head;
  while (h && h != mark) {
    TextAllocHdr *next = h->next;
    if (h->keep) {
      h->in_scope = 0;
      h->keep = 0;
      h->next = kept_head;
      kept_head = h;
    } else {
      if (diagram_cursor.owner == h) {
        diagram_cursor.s = NULL;
        diagram_cursor.len = 0;
        diagram_cursor.index = 0;
        diagram_cursor.pos = 0;
        diagram_cursor.owner = NULL;
      }
      if (diagram_slab_hdr == h) {
        diagram_slab_hdr = NULL;
        diagram_slab = NULL;
        diagram_slab_left = 0;
      }
      diagram_arena_bytes -= h->bytes;
      free(h);
    }
    h = next;
  }
  if (new_tail) {
    new_tail->next = kept_head;
    diagram_arena_head = new_head;
  } else {
    diagram_arena_head = kept_head;
  }
  diagram_arena_bytes += new_bytes;
  diagram_gc_since = 0;
  if (diagram_arena_bytes > DIAGRAM_TEXT_LIMIT) {
    *memory = 0;
    return 6;
  }
  *memory = DIAGRAM_TEXT_LIMIT - diagram_arena_bytes;
  size_t avail = *memory;
  if (avail >= 2 * DIAGRAM_GC_MIN_STEP) {
    size_t step = avail / 8;
    diagram_gc_limit = step > DIAGRAM_GC_MIN_STEP ? step : DIAGRAM_GC_MIN_STEP;
  } else if (avail >= 8192) {
    diagram_gc_limit = avail / 2;
  } else {
    diagram_gc_limit = 4096;
  }
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_gc_poll(Value *args, size_t arg_count, TextAllocHdr *mark, size_t *memory) {
  if (__builtin_expect(diagram_gc_since < diagram_gc_limit, 1)) return 0;
  if (diagram_arena_head == mark) return 0;
  return text_gc_collect(args, arg_count, mark, memory);
}

static inline DIAGRAM_MAYBE_UNUSED int utf8_step(const unsigned char *s, size_t len, size_t *at, uint32_t *cp) {
  size_t i = *at;
  if (i >= len) return 0;
  unsigned b0 = s[i];
  unsigned width;
  uint32_t value;
  if (b0 < 0x80) { width = 1; value = b0; }
  else if (b0 >= 0xC2 && b0 <= 0xDF) { width = 2; value = b0 & 0x1F; }
  else if (b0 >= 0xE0 && b0 <= 0xEF) { width = 3; value = b0 & 0x0F; }
  else if (b0 >= 0xF0 && b0 <= 0xF4) { width = 4; value = b0 & 0x07; }
  else return 0;
  if (width > len - i) return 0;
  for (unsigned j = 1; j < width; ++j) {
    unsigned b = s[i + j];
    if ((b & 0xC0) != 0x80) return 0;
    value = (value << 6) | (b & 0x3F);
  }
  if ((width == 3 && value < 0x800) || (width == 4 && value < 0x10000) ||
      (value >= 0xD800 && value <= 0xDFFF) || value > 0x10FFFF) return 0;
  *at = i + width;
  *cp = value;
  return 1;
}

static inline DIAGRAM_MAYBE_UNUSED int valid_utf8(const unsigned char *s, size_t len) {
  size_t at = 0;
  uint32_t cp;
  while (at < len) if (!utf8_step(s, len, &at, &cp)) return 0;
  return 1;
}

static inline DIAGRAM_MAYBE_UNUSED int text_cli_input(const char *arg, int index, Value *out) {
  const char *stdin_env = getenv("DIAGRAM_STDIN_ARG");
  if (stdin_env && stdin_env[0] >= '0' && stdin_env[0] <= '9') {
    char *end;
    long target = strtol(stdin_env, &end, 10);
    if (!*end && target == (long)index) {
      size_t cap = 4096, len = 0;
      unsigned char *buf = malloc(cap);
      if (!buf) return 1;
      for (;;) {
        if (len == cap) {
          if (cap >= DIAGRAM_TEXT_LIMIT) {
            int extra = fgetc(stdin);
            if (extra != EOF) { free(buf); return 1; }
            break;
          }
          size_t next = cap * 2;
          if (next > DIAGRAM_TEXT_LIMIT) next = DIAGRAM_TEXT_LIMIT;
          unsigned char *grown = realloc(buf, next);
          if (!grown) { free(buf); return 1; }
          buf = grown;
          cap = next;
        }
        size_t got = fread(buf + len, 1, cap - len, stdin);
        len += got;
        if (got == 0) {
          if (ferror(stdin)) { free(buf); return 1; }
          break;
        }
      }
      if (!valid_utf8(buf, len)) { free(buf); return 1; }
      TextStdinBuf *sb = malloc(sizeof(TextStdinBuf));
      if (!sb) { free(buf); return 1; }
      sb->next = diagram_stdin_head;
      sb->buf = buf;
      diagram_stdin_head = sb;
      text_arena_register_cleanup();
      out->s = buf;
      out->len = len;
      out->rope = NULL;
      out->owner = NULL;
      return 0;
    }
  }
  out->s = (const unsigned char*)arg;
  out->len = strlen(arg);
  out->rope = NULL;
  out->owner = NULL;
  return !valid_utf8(out->s, out->len);
}

static inline DIAGRAM_MAYBE_UNUSED int text_flat(Value input, Value *out, size_t *memory) {
  if (!input.rope) {
    *out = input;
    return 0;
  }
  unsigned char *p;
  TextAllocHdr *owner = NULL;
  if (text_alloc(input.len, memory, &p, &owner)) return 6;
  if (text_copy_bytes(input, p)) return 6;
  out->s = p;
  out->len = input.len;
  out->rope = NULL;
  out->owner = owner;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_concat(Value a, Value b, Value *out, size_t *memory) {
  if (b.len > SIZE_MAX - a.len) return 6;
  size_t len = a.len + b.len;
  if (len > DIAGRAM_TEXT_LIMIT) return 6;
  if (!a.len) { *out = b; return 0; }
  if (!b.len) { *out = a; return 0; }
  if (!a.rope && a.owner && a.owner->is_chunk) {
    TextAllocHdr *ch = a.owner;
    unsigned char *base = (unsigned char *)(ch + 1);
    if (a.s >= base && (size_t)(a.s - base) + a.len == ch->used) {
      if (b.len <= ch->cap - ch->used) {
        if (text_copy_bytes(b, base + ch->used)) return 6;
        ch->used += b.len;
        base[ch->used] = 0;
        out->s = a.s;
        out->len = len;
        out->rope = NULL;
        out->owner = ch;
        return 0;
      }
      if (a.s == base) {
        size_t next_cap = ch->cap < 256 ? 256 : (ch->cap < (256u * 1024u) ? ch->cap * 2 : ch->cap + ch->cap / 4);
        if (next_cap < len) next_cap = len + (len < (256u * 1024u) ? len : len / 4);
        if (next_cap > DIAGRAM_TEXT_LIMIT) next_cap = DIAGRAM_TEXT_LIMIT;
        if (next_cap > *memory && len <= *memory) next_cap = len;
        if (next_cap <= *memory) {
          TextAllocHdr *nh = NULL;
          if (!text_alloc_chunk(next_cap, memory, &nh)) {
            unsigned char *nbase = (unsigned char *)(nh + 1);
            memcpy(nbase, a.s, a.len);
            if (text_copy_bytes(b, nbase + a.len)) return 6;
            nh->used = len;
            nbase[len] = 0;
            out->s = nbase;
            out->len = len;
            out->rope = NULL;
            out->owner = nh;
            return 0;
          }
        } else if (ch->cap < DIAGRAM_TEXT_LIMIT - (64u * 1024u)) {
          diagram_gc_limit = 0;
        }
      }
    }
  }
  if (!a.rope && !b.rope && len <= 96) {
    unsigned char *p;
    TextAllocHdr *owner = NULL;
    if (text_alloc(len, memory, &p, &owner)) return 6;
    memcpy(p, a.s, a.len);
    memcpy(p + a.len, b.s, b.len);
    out->s = p;
    out->len = len;
    out->rope = NULL;
    out->owner = owner;
    return 0;
  }
  if (!a.rope && !b.rope && len <= 1024) {
    size_t cap = len * 2;
    if (cap < 256) cap = 256;
    if (cap > DIAGRAM_TEXT_LIMIT) cap = DIAGRAM_TEXT_LIMIT;
    if (cap <= *memory) {
      TextAllocHdr *nh = NULL;
      if (!text_alloc_chunk(cap, memory, &nh)) {
        unsigned char *nbase = (unsigned char *)(nh + 1);
        memcpy(nbase, a.s, a.len);
        memcpy(nbase + a.len, b.s, b.len);
        nh->used = len;
        nbase[len] = 0;
        out->s = nbase;
        out->len = len;
        out->rope = NULL;
        out->owner = nh;
        return 0;
      }
    }
  }
  void *raw = NULL;
  TextAllocHdr *owner = NULL;
  if (text_alloc_raw(sizeof(TextRope), memory, &raw, &owner)) return 6;
  TextRope *node = raw;
  node->left = (TextRef){a.s, a.len, a.rope, a.owner};
  node->right = (TextRef){b.s, b.len, b.rope, b.owner};
  out->s = NULL;
  out->len = len;
  out->rope = node;
  out->owner = owner;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_reverse(Value input, Value *out, size_t *memory) {
  Value flat = {0};
  if (text_flat(input, &flat, memory)) return 6;
  unsigned char *p;
  TextAllocHdr *owner = NULL;
  if (text_alloc(flat.len, memory, &p, &owner)) return 6;
  size_t end = flat.len, at = 0;
  while (end) {
    size_t start = end - 1;
    while (start && (flat.s[start] & 0xC0) == 0x80) --start;
    size_t width = end - start;
    memcpy(p + at, flat.s + start, width);
    at += width;
    end = start;
  }
  out->s = p;
  out->len = flat.len;
  out->rope = NULL;
  out->owner = owner;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_length(Value input, Value *out) {
  int64_t count = 0;
  if (!input.rope) {
    for (size_t i = 0; i < input.len; ++i)
      if ((input.s[i] & 0xC0) != 0x80) {
        if (count == INT64_MAX) return 1;
        ++count;
      }
    out->n = count;
    return 0;
  }
  size_t cap = 64, sp = 0;
  TextRef *stack = malloc(cap * sizeof(TextRef));
  if (!stack) return 6;
  TextRef cur = {input.s, input.len, input.rope, input.owner};
  for (;;) {
    while (cur.rope) {
      if (sp == cap) {
        size_t next = cap * 2;
        TextRef *grown = realloc(stack, next * sizeof(TextRef));
        if (!grown) { free(stack); return 6; }
        stack = grown;
        cap = next;
      }
      stack[sp++] = cur.rope->right;
      cur = cur.rope->left;
    }
    for (size_t i = 0; i < cur.len; ++i)
      if ((cur.s[i] & 0xC0) != 0x80) {
        if (count == INT64_MAX) { free(stack); return 1; }
        ++count;
      }
    if (!sp) break;
    cur = stack[--sp];
  }
  free(stack);
  out->n = count;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_from_int(Value input, Value *out, size_t *memory) {
  char buffer[32];
  int written = snprintf(buffer, sizeof buffer, "%" PRId64, input.n);
  if (written < 0 || (size_t)written >= sizeof buffer) return 6;
  unsigned char *p;
  TextAllocHdr *owner = NULL;
  if (text_alloc((size_t)written, memory, &p, &owner)) return 6;
  memcpy(p, buffer, (size_t)written);
  out->s = p;
  out->len = (size_t)written;
  out->rope = NULL;
  out->owner = owner;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_eq(Value a, Value b, Value *out, size_t *memory) {
  if (a.len != b.len) { out->n = 0; return 0; }
  if (!a.len) { out->n = 1; return 0; }
  Value fa = {0}, fb = {0};
  if (text_flat(a, &fa, memory)) return 6;
  if (text_flat(b, &fb, memory)) return 6;
  out->n = !memcmp(fa.s, fb.s, fa.len);
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_lt(Value a, Value b, Value *out, size_t *memory) {
  Value fa = {0}, fb = {0};
  if (text_flat(a, &fa, memory)) return 6;
  if (text_flat(b, &fb, memory)) return 6;
  size_t min_len = fa.len < fb.len ? fa.len : fb.len;
  int cmp = min_len ? memcmp(fa.s, fb.s, min_len) : 0;
  out->n = cmp < 0 || (cmp == 0 && fa.len < fb.len);
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_seek(Value flat, int64_t target, size_t *out_pos, int *found) {
  if (target < 0) { *found = 0; return 0; }
  size_t pos = 0;
  int64_t idx = 0;
  if (diagram_cursor.s == flat.s && diagram_cursor.len == flat.len && diagram_cursor.owner == flat.owner) {
    if (target >= diagram_cursor.index) {
      idx = diagram_cursor.index;
      pos = diagram_cursor.pos;
    } else if (diagram_cursor.index - target <= target) {
      idx = diagram_cursor.index;
      pos = diagram_cursor.pos;
      while (idx > target && pos > 0) {
        --pos;
        while (pos > 0 && (flat.s[pos] & 0xC0) == 0x80) --pos;
        --idx;
      }
    }
  }
  while (pos < flat.len && idx < target) {
    if (flat.s[pos] < 0x80) { ++pos; ++idx; }
    else {
      uint32_t cp;
      if (!utf8_step(flat.s, flat.len, &pos, &cp)) return 6;
      ++idx;
    }
  }
  diagram_cursor.s = flat.s;
  diagram_cursor.len = flat.len;
  diagram_cursor.index = idx;
  diagram_cursor.pos = pos;
  diagram_cursor.owner = flat.owner;
  *out_pos = pos;
  *found = (pos < flat.len && idx == target);
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_char_at(Value input, int64_t index, Value *out, size_t *memory) {
  out->s = (const unsigned char*)"";
  out->len = 0;
  out->rope = NULL;
  out->owner = NULL;
  if (index < 0) return 0;
  Value flat = {0};
  if (text_flat(input, &flat, memory)) return 6;
  size_t pos = 0;
  int found = 0;
  int status = text_seek(flat, index, &pos, &found);
  if (status) return status;
  if (!found) return 0;
  size_t start = pos;
  uint32_t cp;
  if (!utf8_step(flat.s, flat.len, &pos, &cp)) return 6;
  out->s = flat.s + start;
  out->len = pos - start;
  out->owner = flat.owner;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED int text_codepoint_at(Value input, int64_t index, Value *out, size_t *memory) {
  out->n = -1;
  if (index < 0) return 0;
  Value flat = {0};
  if (text_flat(input, &flat, memory)) return 6;
  size_t pos = 0;
  int found = 0;
  int status = text_seek(flat, index, &pos, &found);
  if (status) return status;
  if (!found) return 0;
  uint32_t cp;
  if (!utf8_step(flat.s, flat.len, &pos, &cp)) return 6;
  out->n = (int64_t)cp;
  return 0;
}

static inline DIAGRAM_MAYBE_UNUSED void json_text_bytes(const unsigned char *s, size_t len) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < len; ++i) {
    unsigned c = s[i];
    if (c == '"' || c == '\\') { fputc('\\', stdout); fputc((int)c, stdout); }
    else if (c < 0x20) {
      fputs("\\u00", stdout);
      fputc(hex[(c >> 4) & 15], stdout);
      fputc(hex[c & 15], stdout);
    } else fputc((int)c, stdout);
  }
}

static inline DIAGRAM_MAYBE_UNUSED void json_text(Value value) {
  fputc('"', stdout);
  if (!value.rope) {
    json_text_bytes(value.s, value.len);
    fputc('"', stdout);
    return;
  }
  size_t cap = 64, sp = 0;
  TextRef *stack = malloc(cap * sizeof(TextRef));
  if (!stack) { fputc('"', stdout); return; }
  TextRef cur = {value.s, value.len, value.rope, value.owner};
  for (;;) {
    while (cur.rope) {
      if (sp == cap) {
        size_t next = cap * 2;
        TextRef *grown = realloc(stack, next * sizeof(TextRef));
        if (!grown) { free(stack); fputc('"', stdout); return; }
        stack = grown;
        cap = next;
      }
      stack[sp++] = cur.rope->right;
      cur = cur.rope->left;
    }
    json_text_bytes(cur.s, cur.len);
    if (!sp) break;
    cur = stack[--sp];
  }
  free(stack);
  fputc('"', stdout);
}
'''

UPPER_RUNTIME = r'''
typedef struct { uint32_t code; const unsigned char *bytes; unsigned char len; } Upper;
static const Upper upper_table[] = {
'''

UPPER_FUNCTIONS = r'''
};
static inline DIAGRAM_MAYBE_UNUSED const Upper *upper_lookup(uint32_t code) {
  size_t lo = 0, hi = sizeof upper_table / sizeof upper_table[0];
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (upper_table[mid].code < code) lo = mid + 1;
    else hi = mid;
  }
  if (lo < sizeof upper_table / sizeof upper_table[0] && upper_table[lo].code == code)
    return &upper_table[lo];
  return NULL;
}
static inline DIAGRAM_MAYBE_UNUSED int text_upper(Value input, Value *out, size_t *memory) {
  Value flat = {0};
  if (text_flat(input, &flat, memory)) return 6;
  size_t at = 0, needed = 0;
  uint32_t cp;
  while (at < flat.len) {
    size_t start = at;
    if (!utf8_step(flat.s, flat.len, &at, &cp)) return 7;
    const Upper *entry = upper_lookup(cp);
    size_t width = entry ? entry->len : at - start;
    if (width > SIZE_MAX - needed) return 6;
    needed += width;
  }
  unsigned char *p;
  TextAllocHdr *owner = NULL;
  if (text_alloc(needed, memory, &p, &owner)) return 6;
  at = 0;
  size_t written = 0;
  while (at < flat.len) {
    size_t start = at;
    if (!utf8_step(flat.s, flat.len, &at, &cp)) return 7;
    const Upper *entry = upper_lookup(cp);
    const unsigned char *source = entry ? entry->bytes : flat.s + start;
    size_t width = entry ? entry->len : at - start;
    memcpy(p + written, source, width);
    written += width;
  }
  out->s = p;
  out->len = needed;
  out->rope = NULL;
  out->owner = owner;
  return 0;
}
'''


def reference_operation(op, register):
    """Python reference for a single Value-register C operation."""
    rows = []
    tag = op[0]
    if tag in LIST_OPS:
        return reference_list_operation(op, register, value_mode=True)
    dest = f'r{register}'
    if tag in ('const', 'const_i64'):
        value = op[1]
        if type(value) is str:
            data = _constant(value)
            rows.append(f'        Value {dest} = {{.s=(const unsigned char*){_bytes_literal(data)}, .len={len(data)}}};')
        else:
            number = int(value) if value is not None else 0
            rows.append(f'        Value {dest} = {{.n={_literal(number)}}};')
    elif tag == 'const_w64':
        rows.append(f'        Value {dest} = {{.n=(int64_t)UINT64_C({op[1]})}};')
    elif tag in ('i64_from_int', 'i64_to_int', 'w64_from_int'):
        rows.append(f'        Value {dest} = {{.n=r{op[1]}.n}};')
    elif tag == 'w64_to_int':
        rows += [f'        if ((uint64_t)r{op[1]}.n > (uint64_t)INT64_MAX) return 1;',
                 f'        Value {dest} = {{.n=r{op[1]}.n}};']
    elif tag == 'call':
        target, refs = op[1:]
        rows += ['        if (diagram_stack_exhausted()) return 4;',
                  f'        Value ca{register}[ARG_WIDTH] = {{0}};']
        rows += [f'        ca{register}[{i}] = r{ref};' for i, ref in enumerate(refs)]
        rows += [f'        Value cr{register}[1] = {{0}};',
                  f'        int status{register} = run_block({target}, ca{register}, cr{register}, fuel, depth + 1, memory);',
                  f'        if (status{register}) return status{register};',
                  f'        Value {dest} = cr{register}[0];']
    elif tag == 'call_many':
        target, refs, count = op[1:]
        rows += ['        if (diagram_stack_exhausted()) return 4;',
                 f'        Value ca{register}[ARG_WIDTH] = {{0}};']
        rows += [f'        ca{register}[{i}] = r{ref};' for i, ref in enumerate(refs)]
        rows += [f'        Value cr{register}[{max(1, count)}] = {{0}};',
                 f'        int status{register} = run_block({target}, ca{register}, cr{register}, fuel, depth + 1, memory);',
                 f'        if (status{register}) return status{register};']
        rows += [f'        Value r{register+i} = cr{register}[{i}];' for i in range(count)]
    elif tag in ('add', 'sub', 'mul', 'neg', 'inc', 'dec', 'double',
                 'i64_add', 'i64_sub', 'i64_mul', 'i64_neg'):
        base = tag.removeprefix('i64_')
        if base in ('add', 'sub', 'mul'):
            fn, left, right = base, f'r{op[1]}.n', f'r{op[2]}.n'
        elif base == 'neg':
            fn, left, right = 'sub', 'INT64_C(0)', f'r{op[1]}.n'
        else:
            fn = 'mul' if base == 'double' else 'add' if base == 'inc' else 'sub'
            left = f'r{op[1]}.n'
            right = 'INT64_C(2)' if base == 'double' else 'INT64_C(1)'
        rows += [f'        Value {dest} = {{0}};',
                  f'        if (__builtin_{fn}_overflow({left}, {right}, &{dest}.n)) return 1;']
    elif tag in ('div_int', 'mod_int', 'i64_div', 'i64_mod'):
        left, right = f'r{op[1]}.n', f'r{op[2]}.n'
        if tag in ('div_int', 'i64_div'):
            rows += [f'        if ({right} == 0) return 5;',
                     f'        if ({left} == INT64_MIN && {right} == -1) return 1;',
                     f'        Value {dest} = {{0}};',
                     f'        {dest}.n = {left} / {right};',
                     f'        int64_t rem{register} = {left} % {right};',
                     f'        if (rem{register} && ((rem{register} < 0) != ({right} < 0))) --{dest}.n;']
        else:
            rows += [f'        if ({right} == 0) return 5;',
                     f'        Value {dest} = {{0}};',
                     f'        if (!({left} == INT64_MIN && {right} == -1)) {{',
                     f'          {dest}.n = {left} % {right};',
                     f'          if ({dest}.n && (({dest}.n < 0) != ({right} < 0))) {dest}.n += {right};',
                     '        }']
    elif tag in ('w64_add', 'w64_sub', 'w64_mul'):
        sym = {'w64_add': '+', 'w64_sub': '-', 'w64_mul': '*'}[tag]
        rows.append(f'        Value {dest} = {{.n=(int64_t)((uint64_t)r{op[1]}.n {sym} (uint64_t)r{op[2]}.n)}};')
    elif tag == 'w64_neg':
        rows.append(f'        Value {dest} = {{.n=(int64_t)(UINT64_C(0) - (uint64_t)r{op[1]}.n)}};')
    elif tag in ('w64_div', 'w64_mod'):
        sym = '/' if tag == 'w64_div' else '%'
        rows += [f'        if (r{op[2]}.n == 0) return 5;',
                 f'        Value {dest} = {{.n=(int64_t)((uint64_t)r{op[1]}.n {sym} (uint64_t)r{op[2]}.n)}};']
    elif tag in ('w64_eq', 'w64_lt', 'w64_le', 'w64_gt', 'w64_ge'):
        cmp = {'w64_eq': '==', 'w64_lt': '<', 'w64_le': '<=', 'w64_gt': '>', 'w64_ge': '>='}[tag]
        rows.append(f'        Value {dest} = {{.n=(uint64_t)r{op[1]}.n {cmp} (uint64_t)r{op[2]}.n}};')
    elif tag == 'not':
        rows.append(f'        Value {dest} = {{.n=!r{op[1]}.n}};')
    elif tag in ('eq_text', 'lt_text', 'char_at', 'codepoint_at'):
        function = {'eq_text': 'text_eq', 'lt_text': 'text_lt',
                    'char_at': 'text_char_at', 'codepoint_at': 'text_codepoint_at'}[tag]
        second = f'r{op[2]}.n' if tag in ('char_at', 'codepoint_at') else f'r{op[2]}'
        rows += [f'        Value {dest} = {{0}};',
                 f'        int text_status{register} = {function}(r{op[1]}, {second}, &{dest}, memory);',
                 f'        if (text_status{register}) return text_status{register};']
    elif tag in ('eq', 'eq_int', 'lt_int', 'le_int', 'gt_int', 'ge_int',
                 'i64_eq', 'i64_lt', 'i64_le', 'i64_gt', 'i64_ge'):
        cmp = {'eq': '==', 'eq_int': '==', 'lt_int': '<', 'le_int': '<=',
               'gt_int': '>', 'ge_int': '>=',
               'i64_eq': '==', 'i64_lt': '<', 'i64_le': '<=',
               'i64_gt': '>', 'i64_ge': '>='}[tag]
        rows.append(f'        Value {dest} = {{.n=r{op[1]}.n {cmp} r{op[2]}.n}};')
    elif tag in ('upper', 'reverse', 'concat', 'length', 'to_text'):
        function = {'upper': 'text_upper', 'reverse': 'text_reverse',
                    'concat': 'text_concat', 'length': 'text_length',
                    'to_text': 'text_from_int'}[tag]
        rows.append(f'        Value {dest} = {{0}};')
        args = ', '.join(f'r{ref}' for ref in op[1:])
        extra = '' if tag == 'length' else ', memory'
        rows += [f'        int text_status{register} = {function}({args}, &{dest}{extra});',
                  f'        if (text_status{register}) return text_status{register};']
    else:
        raise DiagramError(f'native Text flow does not support {tag}')
    return rows


def reference_terminator(end):
    """Python reference for Value-register return, jump and branch."""
    def transfer(target, refs):
        rows = ['        Value next[ARG_WIDTH] = {0};']
        rows += [f'        next[{i}] = r{ref};' for i, ref in enumerate(refs)]
        rows += ['        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];',
                 f'        block = {target};', '        continue;']
        return rows

    if end[0] == 'return':
        return ([f'        out[{i}] = r{ref};' for i, ref in enumerate(end[1])]
                + ['        return 0;'])
    if end[0] == 'jump':
        return transfer(end[1], end[2])
    rows = [f'        if (r{end[1]}.n) {{']
    rows += ['  ' + row for row in transfer(end[2], end[3])]
    rows.append('        } else {')
    rows += ['  ' + row for row in transfer(end[4], end[5])]
    rows.append('        }')
    return rows


def reference_input(typ, i):
    """Python reference for a Value-register CLI argument parser."""
    if typ in LIST_CODES:
        return reference_list_input(typ, i, '.n')
    if typ == 'Bool':
        return [f'  if (!strcmp(argv[{i+1}], "true") || !strcmp(argv[{i+1}], "1")) input[{i}].n = 1;',
                f'  else if (!strcmp(argv[{i+1}], "false") || !strcmp(argv[{i+1}], "0")) input[{i}].n = 0;',
                '  else { fputs("expected Boolean argument\\n", stderr); return 2; }']
    if typ == 'Unit':
        return [f'  if (strcmp(argv[{i+1}], "null")) {{',
                '    fputs("expected null Unit argument\\n", stderr); return 2;',
                '  }']
    if typ == 'Text':
        return [f'  if (text_cli_input(argv[{i+1}], {i}, &input[{i}])) {{',
                '    fputs("expected valid UTF-8 Text argument\\n", stderr); return 2;',
                '  }']
    if typ == 'Word64':
        return [f'  char *end{i}; errno = 0;',
                f'  uintmax_t value{i} = strtoumax(argv[{i+1}], &end{i}, 10);',
                f'  if (errno == ERANGE || argv[{i+1}][0] < \'0\' || argv[{i+1}][0] > \'9\' || *end{i} || value{i} > UINT64_MAX) {{',
                '    fputs("expected unsigned 64-bit integer\\n", stderr); return 2;',
                '  }', f'  input[{i}].n = (int64_t)(uint64_t)value{i};']
    return [f'  char *end{i}; errno = 0;',
            f'  intmax_t value{i} = strtoimax(argv[{i+1}], &end{i}, 10);',
            f'  if (errno == ERANGE || !argv[{i+1}][0] || *end{i} || value{i} < INT64_MIN || value{i} > INT64_MAX) {{',
            '    fputs("expected signed 64-bit integer\\n", stderr); return 2;',
            '  }', f'  input[{i}].n = (int64_t)value{i};']


def reference_output(typ, i):
    """Python reference for one Value-register JSON result."""
    rows = ["  fputc(',', stdout);"] if i else []
    if typ in LIST_CODES:
        rows.append(f'  list_output(output[{i}].n, {LIST_CODES[typ]-6});')
    elif typ == 'Bool':
        rows.append(f'  fputs(output[{i}].n ? "true" : "false", stdout);')
    elif typ == 'Unit':
        rows.append('  fputs("null", stdout);')
    elif typ == 'Text':
        rows.append(f'  json_text(output[{i}]);')
    elif typ == 'Word64':
        rows.append(f'  printf("%" PRIu64, (uint64_t)output[{i}].n);')
    else:
        rows.append(f'  printf("%" PRId64, output[{i}].n);')
    return rows


def emit_c_text(program, *, uses_lists=False):
    from flow_ir import operation_width
    from flow_diagram_codegen import emit_value_block, emit_case, emit_io, emit_scaffold
    if any(len(b.signature.params) > MAX_TEXT_WIDTH for b in program.blocks):
        raise DiagramError('native Text flow supports at most 64 parameters per block')
    if any(len(b.ops) > MAX_TEXT_BLOCK_OPS for b in program.blocks):
        raise DiagramError('native Text flow supports at most 256 operations per block')
    input_rows, output_rows = emit_io(program, True)
    if len(input_rows) != len(program.params) or len(output_rows) != len(program.results):
        raise DiagramError('Diagram native interface omitted a boundary')
    digest = sha256(program.dumps().encode()).hexdigest()
    width = max(1, *(len(b.signature.params) for b in program.blocks))
    outputs = max(1, len(program.results))
    uses_upper = any(op[0] == 'upper' for b in program.blocks for op in b.ops)
    scaffold = emit_scaffold(True, width, outputs, digest, len(program.params), MAX_TEXT_MEMORY)
    lines = [*scaffold['header'], *RUNTIME.splitlines()]
    maps = root_maps(program) if uses_lists else [{} for _ in program.blocks]
    if uses_lists:
        lines.append(HEAP_HEADER.read_text(encoding='ascii'))
    if uses_upper:
        lines += UPPER_RUNTIME.splitlines()
        for code, value in _upper_table():
            lines.append(f'  {{{code}, (const unsigned char*){_bytes_literal(value)}, {len(value)}}},')
        lines += UPPER_FUNCTIONS.splitlines()
    lines += scaffold['run_open']

    def tick():
        return scaffold['tick']

    for index, block in enumerate(program.blocks):
        case_open, registers = emit_case(True, index, len(block.signature.params))
        lines += [case_open, *registers]
        lines += root_declarations(maps[index])
        register = len(block.signature.params)
        diagram_ops, diagram_end = emit_value_block(block)
        if len(diagram_ops) != len(block.ops):
            raise DiagramError('Diagram Value codegen omitted an operation')
        for position, (op, emitted) in enumerate(zip(block.ops, diagram_ops)):
            lines += tick()
            expected = reference_operation(op, register)
            if emitted != expected:
                raise DiagramError(f'Diagram Value codegen disagrees with Python for {op[0]}')
            lines += rooted_operation(emitted, maps[index].get(position), '.n')
            register += operation_width(op)
        lines += tick()
        expected_end = reference_terminator(block.end)
        if diagram_end != expected_end:
            raise DiagramError(f'Diagram Value codegen disagrees with Python for {block.end[0]} terminator')
        lines += diagram_end
        lines.append(scaffold['case_close'])
    lines += scaffold['run_close']
    lines += scaffold['main_open']
    if uses_lists:
        lines += heap_setup(program.params)
    for i, (typ, emitted) in enumerate(zip(program.params, input_rows)):
        if typ in LIST_TYPES:
            lines.append(f'  list_push(&input_roots[{i}], &input[{i}].n, 1);')
        if emitted != reference_input(typ, i):
            raise DiagramError(f'Diagram native interface disagrees with Python for argument {i}')
        lines += emitted
    lines.extend('  list_pop();' for t in program.params if t in LIST_TYPES)
    lines += scaffold['main_middle']
    for i, (typ, emitted) in enumerate(zip(program.results, output_rows)):
        if emitted != reference_output(typ, i):
            raise DiagramError(f'Diagram native interface disagrees with Python for result {i}')
        lines += emitted
    lines += scaffold['main_close']
    return '\n'.join(lines)
