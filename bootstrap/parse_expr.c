/* Diagram native Text flow: checked UTF-8 scalar execution. */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#define ARG_WIDTH 15
#define OUT_WIDTH 1
static const char *diagram_digest = "279d4c7a5364f63d5d78d7145ccc9c2c114e473200eb2d8002a7c1829c2e553b";
#define DIAGRAM_STACK_BYTES ((size_t)512 << 20)
static uintptr_t diagram_stack_base;
static size_t diagram_stack_budget;
static inline int diagram_stack_exhausted(void) {
  char marker;
  uintptr_t here = (uintptr_t)&marker;
  if (!diagram_stack_base) return 0;
  return (here < diagram_stack_base ? diagram_stack_base - here : here - diagram_stack_base) > diagram_stack_budget;
}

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
static int run_block(int block, const Value *initial, Value *out, uint64_t *fuel, unsigned depth, size_t *memory) {
  (void)depth; (void)memory;
  TextAllocHdr *gc_mark = text_gc_enter(depth);
  Value args[ARG_WIDTH] = {0};
  for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = initial[i];
  for (;;) {
    if (text_gc_poll(args, ARG_WIDTH, gc_mark, memory)) return 6;
    switch (block) {
      case 0: {
        Value r0 = args[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r1 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca2[ARG_WIDTH] = {0};
        ca2[0] = r0;
        ca2[1] = r1;
        Value cr2[2] = {0};
        int status2 = run_block(7, ca2, cr2, fuel, depth + 1, memory);
        if (status2) return status2;
        Value r2 = cr2[0];
        Value r3 = cr2[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=r2.n < r4.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r0;
          next[2] = r2;
          next[3] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 19;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r0;
          next[2] = r2;
          next[3] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 20;
          continue;
        }
      }
      case 1: {
        Value r0 = args[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r1 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {0};
        if (__builtin_sub_overflow(r1.n, r0.n, &r2.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {0};
        if (__builtin_sub_overflow(r2.n, r3.n, &r4.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r4;
        out[1] = r5;
        return 0;
      }
      case 2: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {0};
        int text_status2 = text_from_int(r1, &r2, memory);
        if (text_status2) return text_status2;
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_concat(r0, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.s=(const unsigned char*)"\073", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        int text_status5 = text_concat(r3, r4, &r5, memory);
        if (text_status5) return text_status5;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        return 0;
      }
      case 3: {
        Value r0 = args[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r1 = {.s=(const unsigned char*)"\174", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {0};
        int text_status2 = text_eq(r0, r1, &r2, memory);
        if (text_status2) return text_status2;
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r0;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 23;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r0;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 24;
          continue;
        }
      }
      case 4: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {0};
        int text_status2 = text_char_at(r0, r1.n, &r2, memory);
        if (text_status2) return text_status2;
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {0};
        int text_status4 = text_eq(r2, r3, &r4, memory);
        if (text_status4) return text_status4;
        if (!*fuel) return 3;
        --*fuel;
        if (r4.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r0;
          next[3] = r1;
          next[4] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 60;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r0;
          next[3] = r1;
          next[4] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 61;
          continue;
        }
      }
      case 5: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_char_at(r0, r1.n, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        int text_status5 = text_eq(r3, r4, &r5, memory);
        if (text_status5) return text_status5;
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          next[6] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 65;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          next[6] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 66;
          continue;
        }
      }
      case 6: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_char_at(r0, r1.n, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        int text_status5 = text_eq(r3, r4, &r5, memory);
        if (text_status5) return text_status5;
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          next[6] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 86;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          next[6] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 87;
          continue;
        }
      }
      case 7: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {0};
        int text_status2 = text_char_at(r0, r1.n, &r2, memory);
        if (text_status2) return text_status2;
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {.s=(const unsigned char*)"\111", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {0};
        int text_status4 = text_eq(r2, r3, &r4, memory);
        if (text_status4) return text_status4;
        if (!*fuel) return 3;
        --*fuel;
        if (r4.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r0;
          next[3] = r1;
          next[4] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 92;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r0;
          next[3] = r1;
          next[4] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 93;
          continue;
        }
      }
      case 8: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca4[ARG_WIDTH] = {0};
        ca4[0] = r0;
        ca4[1] = r1;
        Value cr4[1] = {0};
        int status4 = run_block(4, ca4, cr4, fuel, depth + 1, memory);
        if (status4) return status4;
        Value r4 = cr4[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=r1.n == r4.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          next[8] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 141;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          next[8] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 142;
          continue;
        }
      }
      case 9: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r2.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca7[ARG_WIDTH] = {0};
        ca7[0] = r0;
        ca7[1] = r6;
        Value cr7[2] = {0};
        int status7 = run_block(7, ca7, cr7, fuel, depth + 1, memory);
        if (status7) return status7;
        Value r7 = cr7[0];
        Value r8 = cr7[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r7.n < r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r0;
          next[6] = r1;
          next[7] = r2;
          next[8] = r3;
          next[9] = r4;
          next[10] = r7;
          next[11] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 152;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r0;
          next[6] = r1;
          next[7] = r2;
          next[8] = r3;
          next[9] = r4;
          next[10] = r7;
          next[11] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 153;
          continue;
        }
      }
      case 10: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {0};
        int text_status4 = text_char_at(r0, r1.n, &r4, memory);
        if (text_status4) return text_status4;
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=!r6.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 158;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 159;
          continue;
        }
      }
      case 11: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca3[ARG_WIDTH] = {0};
        ca3[0] = r0;
        ca3[1] = r1;
        Value cr3[2] = {0};
        int status3 = run_block(13, ca3, cr3, fuel, depth + 1, memory);
        if (status3) return status3;
        Value r3 = cr3[0];
        Value r4 = cr3[1];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r3;
        next[2] = r2;
        next[3] = r4;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 12;
        continue;
      }
      case 12: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {0};
        int text_status4 = text_char_at(r0, r1.n, &r4, memory);
        if (text_status4) return text_status4;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca5[ARG_WIDTH] = {0};
        ca5[0] = r4;
        Value cr5[1] = {0};
        int status5 = run_block(3, ca5, cr5, fuel, depth + 1, memory);
        if (status5) return status5;
        Value r5 = cr5[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=r1.n < r6.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          next[8] = r5;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 172;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          next[8] = r5;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 173;
          continue;
        }
      }
      case 13: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {0};
        int text_status2 = text_char_at(r0, r1.n, &r2, memory);
        if (text_status2) return text_status2;
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {.s=(const unsigned char*)"\055", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {0};
        int text_status4 = text_eq(r2, r3, &r4, memory);
        if (text_status4) return text_status4;
        if (!*fuel) return 3;
        --*fuel;
        if (r4.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r0;
          next[3] = r1;
          next[4] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 179;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r0;
          next[3] = r1;
          next[4] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 180;
          continue;
        }
      }
      case 14: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        if (__builtin_add_overflow(r1.n, r4.n, &r5.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca7[ARG_WIDTH] = {0};
        ca7[0] = r0;
        ca7[1] = r5;
        ca7[2] = r6;
        Value cr7[1] = {0};
        int status7 = run_block(5, ca7, cr7, fuel, depth + 1, memory);
        if (status7) return status7;
        Value r7 = cr7[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        if (__builtin_sub_overflow(r7.n, r8.n, &r9.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_char_at(r0, r9.n, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\051", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_eq(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=!r12.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r13.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          next[8] = r7;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 236;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          next[8] = r7;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 237;
          continue;
        }
      }
      case 15: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {0};
        int text_status4 = text_char_at(r0, r1.n, &r4, memory);
        if (text_status4) return text_status4;
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\056", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 238;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r0;
          next[5] = r1;
          next[6] = r2;
          next[7] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 239;
          continue;
        }
      }
      case 16: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        int text_status5 = text_char_at(r0, r1.n, &r5, memory);
        if (text_status5) return text_status5;
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_eq(r5, r6, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=!r7.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r8.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r0;
          next[6] = r1;
          next[7] = r2;
          next[8] = r3;
          next[9] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 256;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r0;
          next[6] = r1;
          next[7] = r2;
          next[8] = r3;
          next[9] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 257;
          continue;
        }
      }
      case 17: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_char_at(r0, r1.n, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.s=(const unsigned char*)"\056", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        int text_status5 = text_eq(r3, r4, &r5, memory);
        if (text_status5) return text_status5;
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 267;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 268;
          continue;
        }
      }
      case 18: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca3[ARG_WIDTH] = {0};
        ca3[0] = r0;
        ca3[1] = r1;
        Value cr3[2] = {0};
        int status3 = run_block(7, ca3, cr3, fuel, depth + 1, memory);
        if (status3) return status3;
        Value r3 = cr3[0];
        Value r4 = cr3[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=r3.n < r5.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          next[6] = r3;
          next[7] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 275;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          next[6] = r3;
          next[7] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 276;
          continue;
        }
      }
      case 19: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.s=(const unsigned char*)"\041", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_sub_overflow(r5.n, r2.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_sub_overflow(r6.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_from_int(r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r4, r9, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r10;
        return 0;
      }
      case 20: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {0};
        int text_status4 = text_length(r1, &r4);
        if (text_status4) return text_status4;
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=r2.n == r4.n};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=!r5.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 21;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 22;
          continue;
        }
      }
      case 21: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.s=(const unsigned char*)"\041", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        int text_status5 = text_from_int(r2, &r5, memory);
        if (text_status5) return text_status5;
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_concat(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r6;
        return 0;
      }
      case 22: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r3;
        return 0;
      }
      case 23: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r2;
        return 0;
      }
      case 24: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\046", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        if (r3.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 25;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 26;
          continue;
        }
      }
      case 25: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r2;
        return 0;
      }
      case 26: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\161", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        if (r3.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 27;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 28;
          continue;
        }
      }
      case 27: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 29;
        continue;
      }
      case 28: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\156", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 29;
        continue;
      }
      case 29: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 30;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 31;
          continue;
        }
      }
      case 30: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 32;
        continue;
      }
      case 31: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\074", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 32;
        continue;
      }
      case 32: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 33;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 34;
          continue;
        }
      }
      case 33: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 35;
        continue;
      }
      case 34: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\076", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 35;
        continue;
      }
      case 35: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 36;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 37;
          continue;
        }
      }
      case 36: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 38;
        continue;
      }
      case 37: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\114", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 38;
        continue;
      }
      case 38: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 39;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 40;
          continue;
        }
      }
      case 39: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 41;
        continue;
      }
      case 40: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\107", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 41;
        continue;
      }
      case 41: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 42;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 43;
          continue;
        }
      }
      case 42: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(3)};
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r2;
        return 0;
      }
      case 43: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\053", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        if (r3.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 44;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 45;
          continue;
        }
      }
      case 44: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 46;
        continue;
      }
      case 45: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\055", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 46;
        continue;
      }
      case 46: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 47;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 48;
          continue;
        }
      }
      case 47: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 49;
        continue;
      }
      case 48: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\103", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 49;
        continue;
      }
      case 49: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 50;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 51;
          continue;
        }
      }
      case 50: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(4)};
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r2;
        return 0;
      }
      case 51: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\052", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        if (r3.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 52;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 53;
          continue;
        }
      }
      case 52: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 54;
        continue;
      }
      case 53: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\057", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 54;
        continue;
      }
      case 54: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 55;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 56;
          continue;
        }
      }
      case 55: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 57;
        continue;
      }
      case 56: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.s=(const unsigned char*)"\045", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r3 = {0};
        int text_status3 = text_eq(r1, r2, &r3, memory);
        if (text_status3) return text_status3;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 57;
        continue;
      }
      case 57: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (r2.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 58;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 59;
          continue;
        }
      }
      case 58: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(5)};
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r2;
        return 0;
      }
      case 59: {
        Value r0 = args[0];
        Value r1 = args[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r2 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r2;
        return 0;
      }
      case 60: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 62;
        continue;
      }
      case 61: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\101", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 62;
        continue;
      }
      case 62: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 63;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 64;
          continue;
        }
      }
      case 63: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r3;
        return 0;
      }
      case 64: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 4;
        continue;
      }
      case 65: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 67;
        continue;
      }
      case 66: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=r5.n == r7.n};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 67;
        continue;
      }
      case 67: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 68;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 69;
          continue;
        }
      }
      case 68: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r4;
        return 0;
      }
      case 69: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\050", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        if (r8.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 70;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 71;
          continue;
        }
      }
      case 70: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 72;
        continue;
      }
      case 71: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\173", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 72;
        continue;
      }
      case 72: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 73;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 74;
          continue;
        }
      }
      case 73: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 75;
        continue;
      }
      case 74: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\133", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 75;
        continue;
      }
      case 75: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 76;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 77;
          continue;
        }
      }
      case 76: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r4.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r5.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r8;
        next[2] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 5;
        continue;
      }
      case 77: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\051", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        if (r8.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 78;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 79;
          continue;
        }
      }
      case 78: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 80;
        continue;
      }
      case 79: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\175", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 80;
        continue;
      }
      case 80: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 81;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 82;
          continue;
        }
      }
      case 81: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 83;
        continue;
      }
      case 82: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\135", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 83;
        continue;
      }
      case 83: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 84;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 85;
          continue;
        }
      }
      case 84: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r4.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_sub_overflow(r5.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r8;
        next[2] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 5;
        continue;
      }
      case 85: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r4.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r8;
        next[2] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 5;
        continue;
      }
      case 86: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r4.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\146", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca10[ARG_WIDTH] = {0};
        ca10[0] = r9;
        ca10[1] = r4;
        Value cr10[1] = {0};
        int status10 = run_block(2, ca10, cr10, fuel, depth + 1, memory);
        if (status10) return status10;
        Value r10 = cr10[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r10, r5, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r8;
        next[2] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 6;
        continue;
      }
      case 87: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\050", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        if (r8.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 88;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 89;
          continue;
        }
      }
      case 88: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r4.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca10[ARG_WIDTH] = {0};
        ca10[0] = r3;
        ca10[1] = r8;
        ca10[2] = r9;
        Value cr10[1] = {0};
        int status10 = run_block(5, ca10, cr10, fuel, depth + 1, memory);
        if (status10) return status10;
        Value r10 = cr10[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        if (__builtin_sub_overflow(r10.n, r11.n, &r12.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_char_at(r3, r12.n, &r13, memory);
        if (text_status13) return text_status13;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.s=(const unsigned char*)"\051", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_eq(r13, r14, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.n=!r15.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r16.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 90;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 91;
          continue;
        }
      }
      case 89: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r4;
        out[1] = r5;
        return 0;
      }
      case 90: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r4;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 91: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\146", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca9[ARG_WIDTH] = {0};
        ca9[0] = r8;
        ca9[1] = r4;
        Value cr9[1] = {0};
        int status9 = run_block(2, ca9, cr9, fuel, depth + 1, memory);
        if (status9) return status9;
        Value r9 = cr9[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r9, r5, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r7;
        next[2] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 6;
        continue;
      }
      case 92: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca7[ARG_WIDTH] = {0};
        ca7[0] = r2;
        ca7[1] = r6;
        Value cr7[2] = {0};
        int status7 = run_block(7, ca7, cr7, fuel, depth + 1, memory);
        if (status7) return status7;
        Value r7 = cr7[0];
        Value r8 = cr7[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r7.n < r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 94;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 95;
          continue;
        }
      }
      case 93: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\115", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 104;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 105;
          continue;
        }
      }
      case 94: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        out[1] = r6;
        return 0;
      }
      case 95: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r5.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\124", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=!r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 96;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 97;
          continue;
        }
      }
      case 96: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 97: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r5.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca9[ARG_WIDTH] = {0};
        ca9[0] = r2;
        ca9[1] = r8;
        Value cr9[2] = {0};
        int status9 = run_block(7, ca9, cr9, fuel, depth + 1, memory);
        if (status9) return status9;
        Value r9 = cr9[0];
        Value r10 = cr9[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=r9.n < r11.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r9;
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 98;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r9;
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 99;
          continue;
        }
      }
      case 98: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r7;
        out[1] = r8;
        return 0;
      }
      case 99: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_char_at(r2, r7.n, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\105", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_eq(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=!r11.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 100;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 101;
          continue;
        }
      }
      case 100: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 101: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r7.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca11[ARG_WIDTH] = {0};
        ca11[0] = r2;
        ca11[1] = r10;
        Value cr11[2] = {0};
        int status11 = run_block(7, ca11, cr11, fuel, depth + 1, memory);
        if (status11) return status11;
        Value r11 = cr11[0];
        Value r12 = cr11[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.n=r11.n < r13.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r14.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r11;
          next[10] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 102;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r11;
          next[10] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 103;
          continue;
        }
      }
      case 102: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r9;
        out[1] = r10;
        return 0;
      }
      case 103: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r6, r8, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r11, r10, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\151", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca14[ARG_WIDTH] = {0};
        ca14[0] = r13;
        ca14[1] = r3;
        Value cr14[1] = {0};
        int status14 = run_block(2, ca14, cr14, fuel, depth + 1, memory);
        if (status14) return status14;
        Value r14 = cr14[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_concat(r12, r14, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r9;
        out[1] = r15;
        return 0;
      }
      case 104: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca7[ARG_WIDTH] = {0};
        ca7[0] = r2;
        ca7[1] = r6;
        Value cr7[2] = {0};
        int status7 = run_block(7, ca7, cr7, fuel, depth + 1, memory);
        if (status7) return status7;
        Value r7 = cr7[0];
        Value r8 = cr7[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r7.n < r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 106;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 107;
          continue;
        }
      }
      case 105: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\106", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 113;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 114;
          continue;
        }
      }
      case 106: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        out[1] = r6;
        return 0;
      }
      case 107: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r5.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\127", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=!r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 108;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 109;
          continue;
        }
      }
      case 108: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 109: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r5.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_char_at(r2, r8.n, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\120", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_eq(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        if (r11.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 110;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r2;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 111;
          continue;
        }
      }
      case 110: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        if (__builtin_add_overflow(r5.n, r8.n, &r9.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 112;
        continue;
      }
      case 111: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        if (__builtin_add_overflow(r5.n, r8.n, &r9.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 112;
        continue;
      }
      case 112: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r7;
        next[1] = r8;
        next[2] = r3;
        next[3] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 8;
        continue;
      }
      case 113: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca8[ARG_WIDTH] = {0};
        ca8[0] = r2;
        ca8[1] = r6;
        ca8[2] = r7;
        Value cr8[2] = {0};
        int status8 = run_block(6, ca8, cr8, fuel, depth + 1, memory);
        if (status8) return status8;
        Value r8 = cr8[0];
        Value r9 = cr8[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=r8.n < r10.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r11.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r8;
          next[6] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 115;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r8;
          next[6] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 116;
          continue;
        }
      }
      case 114: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\102", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 124;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 125;
          continue;
        }
      }
      case 115: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        out[1] = r6;
        return 0;
      }
      case 116: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r3.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=r5.n == r8.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 117;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 118;
          continue;
        }
      }
      case 117: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 119;
        continue;
      }
      case 118: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r5.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\101", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=!r9.n};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 119;
        continue;
      }
      case 119: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 120;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 121;
          continue;
        }
      }
      case 120: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 121: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r5.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca9[ARG_WIDTH] = {0};
        ca9[0] = r2;
        ca9[1] = r8;
        Value cr9[2] = {0};
        int status9 = run_block(7, ca9, cr9, fuel, depth + 1, memory);
        if (status9) return status9;
        Value r9 = cr9[0];
        Value r10 = cr9[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=r9.n < r11.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r9;
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 122;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r9;
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 123;
          continue;
        }
      }
      case 122: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r7;
        out[1] = r8;
        return 0;
      }
      case 123: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_concat(r8, r6, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r7;
        out[1] = r9;
        return 0;
      }
      case 124: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\122", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 126;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 127;
          continue;
        }
      }
      case 125: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r3;
        next[2] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 11;
        continue;
      }
      case 126: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        next[2] = r3;
        next[3] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 10;
        continue;
      }
      case 127: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\050", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 128;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 129;
          continue;
        }
      }
      case 128: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 130;
        continue;
      }
      case 129: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\173", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 130;
        continue;
      }
      case 130: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 131;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 132;
          continue;
        }
      }
      case 131: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca8[ARG_WIDTH] = {0};
        ca8[0] = r2;
        ca8[1] = r6;
        ca8[2] = r7;
        Value cr8[1] = {0};
        int status8 = run_block(5, ca8, cr8, fuel, depth + 1, memory);
        if (status8) return status8;
        Value r8 = cr8[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_char_at(r2, r8.n, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\075", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_eq(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=!r11.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 133;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 134;
          continue;
        }
      }
      case 132: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=!r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 135;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 136;
          continue;
        }
      }
      case 133: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 134: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\164", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        next[2] = r5;
        next[3] = r3;
        next[4] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 9;
        continue;
      }
      case 135: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 136: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca8[ARG_WIDTH] = {0};
        ca8[0] = r2;
        ca8[1] = r6;
        ca8[2] = r7;
        Value cr8[2] = {0};
        int status8 = run_block(6, ca8, cr8, fuel, depth + 1, memory);
        if (status8) return status8;
        Value r8 = cr8[0];
        Value r9 = cr8[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=r8.n < r10.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r11.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r8;
          next[6] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 137;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r8;
          next[6] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 138;
          continue;
        }
      }
      case 137: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        out[1] = r6;
        return 0;
      }
      case 138: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r5.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\075", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=!r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 139;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 140;
          continue;
        }
      }
      case 139: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 140: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r3.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\142", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        next[2] = r5;
        next[3] = r8;
        next[4] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 9;
        continue;
      }
      case 141: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 143;
        continue;
      }
      case 142: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_char_at(r4, r8.n, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\101", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_eq(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=!r11.n};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r12;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 143;
        continue;
      }
      case 143: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 144;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 145;
          continue;
        }
      }
      case 144: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 145: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r8.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca11[ARG_WIDTH] = {0};
        ca11[0] = r4;
        ca11[1] = r10;
        Value cr11[2] = {0};
        int status11 = run_block(7, ca11, cr11, fuel, depth + 1, memory);
        if (status11) return status11;
        Value r11 = cr11[0];
        Value r12 = cr11[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.n=r11.n < r13.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r14.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r11;
          next[10] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 146;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r11;
          next[10] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 147;
          continue;
        }
      }
      case 146: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r9;
        out[1] = r10;
        return 0;
      }
      case 147: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r7, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\161", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca13[ARG_WIDTH] = {0};
        ca13[0] = r12;
        ca13[1] = r5;
        Value cr13[1] = {0};
        int status13 = run_block(2, ca13, cr13, fuel, depth + 1, memory);
        if (status13) return status13;
        Value r13 = cr13[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r11, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_char_at(r4, r9.n, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.s=(const unsigned char*)"\120", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {0};
        int text_status17 = text_eq(r15, r16, &r17, memory);
        if (text_status17) return text_status17;
        if (!*fuel) return 3;
        --*fuel;
        if (r17.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r14;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 148;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r14;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 149;
          continue;
        }
      }
      case 148: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        if (__builtin_add_overflow(r9.n, r12.n, &r13.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r4;
        next[1] = r13;
        next[2] = r6;
        next[3] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 8;
        continue;
      }
      case 149: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_char_at(r4, r9.n, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\113", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_eq(r12, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        if (r14.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 150;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 151;
          continue;
        }
      }
      case 150: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        if (__builtin_add_overflow(r9.n, r12.n, &r13.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.s=(const unsigned char*)"\115", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca15[ARG_WIDTH] = {0};
        ca15[0] = r14;
        ca15[1] = r6;
        Value cr15[1] = {0};
        int status15 = run_block(2, ca15, cr15, fuel, depth + 1, memory);
        if (status15) return status15;
        Value r15 = cr15[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_concat(r11, r15, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r13;
        out[1] = r16;
        return 0;
      }
      case 151: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 152: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r10;
        out[1] = r11;
        return 0;
      }
      case 153: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_char_at(r5, r10.n, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\116", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_eq(r12, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {.n=!r14.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r15.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 154;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 155;
          continue;
        }
      }
      case 154: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 155: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        if (__builtin_add_overflow(r10.n, r12.n, &r13.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca14[ARG_WIDTH] = {0};
        ca14[0] = r5;
        ca14[1] = r13;
        Value cr14[2] = {0};
        int status14 = run_block(7, ca14, cr14, fuel, depth + 1, memory);
        if (status14) return status14;
        Value r14 = cr14[0];
        Value r15 = cr14[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {.n=r14.n < r16.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r17.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r14;
          next[13] = r15;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 156;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r14;
          next[13] = r15;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 157;
          continue;
        }
      }
      case 156: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        Value r13 = args[13];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r12;
        out[1] = r13;
        return 0;
      }
      case 157: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        Value r13 = args[13];
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r11, r6, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_concat(r14, r13, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca16[ARG_WIDTH] = {0};
        ca16[0] = r9;
        ca16[1] = r8;
        Value cr16[1] = {0};
        int status16 = run_block(2, ca16, cr16, fuel, depth + 1, memory);
        if (status16) return status16;
        Value r16 = cr16[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {0};
        int text_status17 = text_concat(r15, r16, &r17, memory);
        if (text_status17) return text_status17;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r12;
        out[1] = r17;
        return 0;
      }
      case 158: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 159: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        if (__builtin_add_overflow(r5.n, r8.n, &r9.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca11[ARG_WIDTH] = {0};
        ca11[0] = r4;
        ca11[1] = r9;
        ca11[2] = r10;
        Value cr11[2] = {0};
        int status11 = run_block(6, ca11, cr11, fuel, depth + 1, memory);
        if (status11) return status11;
        Value r11 = cr11[0];
        Value r12 = cr11[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.n=r11.n < r13.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r14.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r11;
          next[9] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 160;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r11;
          next[9] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 161;
          continue;
        }
      }
      case 160: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r8;
        out[1] = r9;
        return 0;
      }
      case 161: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_char_at(r4, r8.n, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\075", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_eq(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=!r12.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r13.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 162;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 163;
          continue;
        }
      }
      case 162: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 163: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        if (__builtin_add_overflow(r8.n, r10.n, &r11.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca12[ARG_WIDTH] = {0};
        ca12[0] = r4;
        ca12[1] = r11;
        Value cr12[2] = {0};
        int status12 = run_block(7, ca12, cr12, fuel, depth + 1, memory);
        if (status12) return status12;
        Value r12 = cr12[0];
        Value r13 = cr12[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {.n=r12.n < r14.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r15.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r12;
          next[11] = r13;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 164;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r12;
          next[11] = r13;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 165;
          continue;
        }
      }
      case 164: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r10;
        out[1] = r11;
        return 0;
      }
      case 165: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r7, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r12, r9, &r13, memory);
        if (text_status13) return text_status13;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.s=(const unsigned char*)"\147", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca15[ARG_WIDTH] = {0};
        ca15[0] = r14;
        ca15[1] = r5;
        Value cr15[1] = {0};
        int status15 = run_block(2, ca15, cr15, fuel, depth + 1, memory);
        if (status15) return status15;
        Value r15 = cr15[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_concat(r13, r15, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {0};
        int text_status17 = text_char_at(r4, r10.n, &r17, memory);
        if (text_status17) return text_status17;
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {.s=(const unsigned char*)"\104", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r19 = {0};
        int text_status19 = text_eq(r17, r18, &r19, memory);
        if (text_status19) return text_status19;
        if (!*fuel) return 3;
        --*fuel;
        if (r19.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r16;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 166;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r16;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 167;
          continue;
        }
      }
      case 166: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        if (__builtin_add_overflow(r10.n, r13.n, &r14.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r4;
        next[1] = r14;
        next[2] = r6;
        next[3] = r12;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 10;
        continue;
      }
      case 167: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_char_at(r4, r10.n, &r13, memory);
        if (text_status13) return text_status13;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.s=(const unsigned char*)"\116", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_eq(r13, r14, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.n=!r15.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r16.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 168;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 169;
          continue;
        }
      }
      case 168: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 169: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        if (__builtin_add_overflow(r10.n, r13.n, &r14.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca15[ARG_WIDTH] = {0};
        ca15[0] = r4;
        ca15[1] = r14;
        Value cr15[2] = {0};
        int status15 = run_block(7, ca15, cr15, fuel, depth + 1, memory);
        if (status15) return status15;
        Value r15 = cr15[0];
        Value r16 = cr15[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {.n=r15.n < r17.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r18.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r12;
          next[13] = r15;
          next[14] = r16;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 170;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r12;
          next[13] = r15;
          next[14] = r16;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 171;
          continue;
        }
      }
      case 170: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        Value r13 = args[13];
        Value r14 = args[14];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r13;
        out[1] = r14;
        return 0;
      }
      case 171: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        Value r13 = args[13];
        Value r14 = args[14];
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_concat(r12, r14, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.s=(const unsigned char*)"\172", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca17[ARG_WIDTH] = {0};
        ca17[0] = r16;
        ca17[1] = r6;
        Value cr17[1] = {0};
        int status17 = run_block(2, ca17, cr17, fuel, depth + 1, memory);
        if (status17) return status17;
        Value r17 = cr17[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {0};
        int text_status18 = text_concat(r15, r17, &r18, memory);
        if (text_status18) return text_status18;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r13;
        out[1] = r18;
        return 0;
      }
      case 172: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 174;
        continue;
      }
      case 173: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=r8.n < r6.n};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 174;
        continue;
      }
      case 174: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 175;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 176;
          continue;
        }
      }
      case 175: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        out[1] = r7;
        return 0;
      }
      case 176: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r5.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        if (__builtin_add_overflow(r8.n, r11.n, &r12.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca13[ARG_WIDTH] = {0};
        ca13[0] = r4;
        ca13[1] = r10;
        ca13[2] = r12;
        Value cr13[2] = {0};
        int status13 = run_block(11, ca13, cr13, fuel, depth + 1, memory);
        if (status13) return status13;
        Value r13 = cr13[0];
        Value r14 = cr13[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.n=r13.n < r15.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r16.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r13;
          next[10] = r14;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 177;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r13;
          next[10] = r14;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 178;
          continue;
        }
      }
      case 177: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r9;
        out[1] = r10;
        return 0;
      }
      case 178: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r7, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\157", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca13[ARG_WIDTH] = {0};
        ca13[0] = r12;
        ca13[1] = r5;
        Value cr13[1] = {0};
        int status13 = run_block(2, ca13, cr13, fuel, depth + 1, memory);
        if (status13) return status13;
        Value r13 = cr13[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r11, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r4;
        next[1] = r9;
        next[2] = r6;
        next[3] = r14;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 12;
        continue;
      }
      case 179: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca7[ARG_WIDTH] = {0};
        ca7[0] = r2;
        ca7[1] = r6;
        Value cr7[2] = {0};
        int status7 = run_block(13, ca7, cr7, fuel, depth + 1, memory);
        if (status7) return status7;
        Value r7 = cr7[0];
        Value r8 = cr7[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r7.n < r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 181;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 182;
          continue;
        }
      }
      case 180: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 183;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 184;
          continue;
        }
      }
      case 181: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        out[1] = r6;
        return 0;
      }
      case 182: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\155", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca8[ARG_WIDTH] = {0};
        ca8[0] = r7;
        ca8[1] = r3;
        Value cr8[1] = {0};
        int status8 = run_block(2, ca8, cr8, fuel, depth + 1, memory);
        if (status8) return status8;
        Value r8 = cr8[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_concat(r6, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        out[1] = r9;
        return 0;
      }
      case 183: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\121", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 185;
        continue;
      }
      case 184: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 185;
        continue;
      }
      case 185: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 186;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 187;
          continue;
        }
      }
      case 186: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=!r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 188;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 189;
          continue;
        }
      }
      case 187: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 190;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 191;
          continue;
        }
      }
      case 188: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 189: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(3)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\126", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca8[ARG_WIDTH] = {0};
        ca8[0] = r7;
        ca8[1] = r3;
        Value cr8[1] = {0};
        int status8 = run_block(2, ca8, cr8, fuel, depth + 1, memory);
        if (status8) return status8;
        Value r8 = cr8[0];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        next[2] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 190: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 192;
        continue;
      }
      case 191: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\154", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 192;
        continue;
      }
      case 192: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        if (r5.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 193;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 194;
          continue;
        }
      }
      case 193: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca7[ARG_WIDTH] = {0};
        ca7[0] = r4;
        ca7[1] = r3;
        Value cr7[1] = {0};
        int status7 = run_block(2, ca7, cr7, fuel, depth + 1, memory);
        if (status7) return status7;
        Value r7 = cr7[0];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        next[2] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 194: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\133", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 195;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 196;
          continue;
        }
      }
      case 195: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\135", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 197;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 198;
          continue;
        }
      }
      case 196: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\173", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        if (r6.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 199;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 200;
          continue;
        }
      }
      case 197: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\163", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca8[ARG_WIDTH] = {0};
        ca8[0] = r7;
        ca8[1] = r3;
        Value cr8[1] = {0};
        int status8 = run_block(2, ca8, cr8, fuel, depth + 1, memory);
        if (status8) return status8;
        Value r8 = cr8[0];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        next[2] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 198: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        next[2] = r3;
        next[3] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 15;
        continue;
      }
      case 199: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        if (__builtin_add_overflow(r3.n, r8.n, &r9.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_char_at(r2, r9.n, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\175", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_eq(r7, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 201;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 202;
          continue;
        }
      }
      case 200: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.s=(const unsigned char*)"\050", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_eq(r4, r5, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=!r6.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 218;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 219;
          continue;
        }
      }
      case 201: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r3.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\150", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca10[ARG_WIDTH] = {0};
        ca10[0] = r9;
        ca10[1] = r3;
        Value cr10[1] = {0};
        int status10 = run_block(2, ca10, cr10, fuel, depth + 1, memory);
        if (status10) return status10;
        Value r10 = cr10[0];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r8;
        next[2] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 202: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r5, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        if (r8.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 203;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 204;
          continue;
        }
      }
      case 203: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\075", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        if (r8.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 206;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 207;
          continue;
        }
      }
      case 204: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 205;
        continue;
      }
      case 205: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 212;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 213;
          continue;
        }
      }
      case 206: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 208;
        continue;
      }
      case 207: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\054", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 208;
        continue;
      }
      case 208: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        if (r7.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 209;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 210;
          continue;
        }
      }
      case 209: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 211;
        continue;
      }
      case 210: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\175", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 211;
        continue;
      }
      case 211: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 205;
        continue;
      }
      case 212: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r3.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"", .len=0};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\150", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r8;
        next[2] = r3;
        next[3] = r9;
        next[4] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 16;
        continue;
      }
      case 213: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r3.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca9[ARG_WIDTH] = {0};
        ca9[0] = r2;
        ca9[1] = r8;
        Value cr9[2] = {0};
        int status9 = run_block(7, ca9, cr9, fuel, depth + 1, memory);
        if (status9) return status9;
        Value r9 = cr9[0];
        Value r10 = cr9[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=r9.n < r11.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r9;
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 214;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r9;
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 215;
          continue;
        }
      }
      case 214: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r7;
        out[1] = r8;
        return 0;
      }
      case 215: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_char_at(r2, r7.n, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\127", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_eq(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=!r11.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 216;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 217;
          continue;
        }
      }
      case 216: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 217: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r7.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\152", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r10;
        next[2] = r3;
        next[3] = r8;
        next[4] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 16;
        continue;
      }
      case 218: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 219: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r6.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\051", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 220;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 221;
          continue;
        }
      }
      case 220: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\165", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca8[ARG_WIDTH] = {0};
        ca8[0] = r7;
        ca8[1] = r3;
        Value cr8[1] = {0};
        int status8 = run_block(2, ca8, cr8, fuel, depth + 1, memory);
        if (status8) return status8;
        Value r8 = cr8[0];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r6;
        next[2] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 221: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        if (__builtin_add_overflow(r3.n, r5.n, &r6.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca7[ARG_WIDTH] = {0};
        ca7[0] = r2;
        ca7[1] = r6;
        Value cr7[2] = {0};
        int status7 = run_block(7, ca7, cr7, fuel, depth + 1, memory);
        if (status7) return status7;
        Value r7 = cr7[0];
        Value r8 = cr7[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r7.n < r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 222;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r7;
          next[6] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 223;
          continue;
        }
      }
      case 222: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r5;
        out[1] = r6;
        return 0;
      }
      case 223: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r5.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\051", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 224;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 225;
          continue;
        }
      }
      case 224: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r5.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\143", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca10[ARG_WIDTH] = {0};
        ca10[0] = r9;
        ca10[1] = r3;
        Value cr10[1] = {0};
        int status10 = run_block(2, ca10, cr10, fuel, depth + 1, memory);
        if (status10) return status10;
        Value r10 = cr10[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r6, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r8;
        next[2] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 225: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r5.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\072", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 226;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 227;
          continue;
        }
      }
      case 226: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r5;
        next[2] = r3;
        next[3] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 14;
        continue;
      }
      case 227: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        int text_status7 = text_char_at(r2, r5.n, &r7, memory);
        if (text_status7) return text_status7;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\054", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_eq(r7, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=!r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 228;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 229;
          continue;
        }
      }
      case 228: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 229: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_add_overflow(r5.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca9[ARG_WIDTH] = {0};
        ca9[0] = r2;
        ca9[1] = r8;
        Value cr9[2] = {0};
        int status9 = run_block(7, ca9, cr9, fuel, depth + 1, memory);
        if (status9) return status9;
        Value r9 = cr9[0];
        Value r10 = cr9[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=r9.n < r11.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r9;
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 230;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r9;
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 231;
          continue;
        }
      }
      case 230: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r7;
        out[1] = r8;
        return 0;
      }
      case 231: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_char_at(r2, r7.n, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\072", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_eq(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        if (r11.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 232;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 233;
          continue;
        }
      }
      case 232: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_concat(r6, r8, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\120", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca11[ARG_WIDTH] = {0};
        ca11[0] = r10;
        ca11[1] = r3;
        Value cr11[1] = {0};
        int status11 = run_block(2, ca11, cr11, fuel, depth + 1, memory);
        if (status11) return status11;
        Value r11 = cr11[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r9, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r7;
        next[2] = r3;
        next[3] = r12;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 14;
        continue;
      }
      case 233: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_char_at(r2, r7.n, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\051", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_eq(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=!r11.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 234;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 235;
          continue;
        }
      }
      case 234: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 235: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r7.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r6, r8, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\160", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca13[ARG_WIDTH] = {0};
        ca13[0] = r12;
        ca13[1] = r3;
        Value cr13[1] = {0};
        int status13 = run_block(2, ca13, cr13, fuel, depth + 1, memory);
        if (status13) return status13;
        Value r13 = cr13[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r11, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r2;
        next[1] = r10;
        next[2] = r14;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 236: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 237: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\124", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca10[ARG_WIDTH] = {0};
        ca10[0] = r9;
        ca10[1] = r5;
        Value cr10[1] = {0};
        int status10 = run_block(2, ca10, cr10, fuel, depth + 1, memory);
        if (status10) return status10;
        Value r10 = cr10[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r7, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\145", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca13[ARG_WIDTH] = {0};
        ca13[0] = r12;
        ca13[1] = r6;
        Value cr13[1] = {0};
        int status13 = run_block(2, ca13, cr13, fuel, depth + 1, memory);
        if (status13) return status13;
        Value r13 = cr13[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r11, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r4;
        next[1] = r8;
        next[2] = r14;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 238: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        if (__builtin_add_overflow(r5.n, r8.n, &r9.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_char_at(r4, r9.n, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\056", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_eq(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r12;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 240;
        continue;
      }
      case 239: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 240;
        continue;
      }
      case 240: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        if (r8.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 241;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r4;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 242;
          continue;
        }
      }
      case 241: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        if (__builtin_add_overflow(r5.n, r10.n, &r11.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        next[10] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 243;
        continue;
      }
      case 242: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        next[10] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 243;
        continue;
      }
      case 243: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca11[ARG_WIDTH] = {0};
        ca11[0] = r9;
        ca11[1] = r10;
        Value cr11[2] = {0};
        int status11 = run_block(7, ca11, cr11, fuel, depth + 1, memory);
        if (status11) return status11;
        Value r11 = cr11[0];
        Value r12 = cr11[1];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.n=r11.n < r13.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r14.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r11;
          next[10] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 244;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r11;
          next[10] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 245;
          continue;
        }
      }
      case 244: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r9;
        out[1] = r10;
        return 0;
      }
      case 245: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r7, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        if (r8.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 246;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 247;
          continue;
        }
      }
      case 246: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\171", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        next[10] = r10;
        next[11] = r11;
        next[12] = r12;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 248;
        continue;
      }
      case 247: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\170", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        next[10] = r10;
        next[11] = r11;
        next[12] = r12;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 248;
        continue;
      }
      case 248: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca13[ARG_WIDTH] = {0};
        ca13[0] = r12;
        ca13[1] = r5;
        Value cr13[1] = {0};
        int status13 = run_block(2, ca13, cr13, fuel, depth + 1, memory);
        if (status13) return status13;
        Value r13 = cr13[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r11, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_char_at(r4, r9.n, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.s=(const unsigned char*)"\135", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {0};
        int text_status17 = text_eq(r15, r16, &r17, memory);
        if (text_status17) return text_status17;
        if (!*fuel) return 3;
        --*fuel;
        if (r17.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r14;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 249;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r14;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 250;
          continue;
        }
      }
      case 249: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        if (__builtin_add_overflow(r9.n, r12.n, &r13.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.s=(const unsigned char*)"\163", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca15[ARG_WIDTH] = {0};
        ca15[0] = r14;
        ca15[1] = r6;
        Value cr15[1] = {0};
        int status15 = run_block(2, ca15, cr15, fuel, depth + 1, memory);
        if (status15) return status15;
        Value r15 = cr15[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_concat(r11, r15, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r4;
        next[1] = r13;
        next[2] = r16;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 250: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=!r8.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 251;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 252;
          continue;
        }
      }
      case 251: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_char_at(r4, r9.n, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\054", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_eq(r12, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        next[10] = r10;
        next[11] = r11;
        next[12] = r14;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 253;
        continue;
      }
      case 252: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        next[10] = r10;
        next[11] = r11;
        next[12] = r12;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 253;
        continue;
      }
      case 253: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        if (r12.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 254;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 255;
          continue;
        }
      }
      case 254: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        if (__builtin_add_overflow(r9.n, r12.n, &r13.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r4;
        next[1] = r13;
        next[2] = r6;
        next[3] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 15;
        continue;
      }
      case 255: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 256: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 257: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        if (__builtin_add_overflow(r6.n, r10.n, &r11.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_char_at(r5, r11.n, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\075", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_eq(r12, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        if (r14.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 258;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 259;
          continue;
        }
      }
      case 258: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        if (__builtin_add_overflow(r6.n, r10.n, &r11.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca12[ARG_WIDTH] = {0};
        ca12[0] = r5;
        ca12[1] = r11;
        Value cr12[2] = {0};
        int status12 = run_block(7, ca12, cr12, fuel, depth + 1, memory);
        if (status12) return status12;
        Value r12 = cr12[0];
        Value r13 = cr12[1];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        next[10] = r12;
        next[11] = r13;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 260;
        continue;
      }
      case 259: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        if (__builtin_add_overflow(r6.n, r10.n, &r11.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\153", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca13[ARG_WIDTH] = {0};
        ca13[0] = r12;
        ca13[1] = r6;
        Value cr13[1] = {0};
        int status13 = run_block(2, ca13, cr13, fuel, depth + 1, memory);
        if (status13) return status13;
        Value r13 = cr13[0];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r0;
        next[1] = r1;
        next[2] = r2;
        next[3] = r3;
        next[4] = r4;
        next[5] = r5;
        next[6] = r6;
        next[7] = r7;
        next[8] = r8;
        next[9] = r9;
        next[10] = r11;
        next[11] = r13;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 260;
        continue;
      }
      case 260: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.n=INT64_C(0)};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=r10.n < r12.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r13.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 261;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 262;
          continue;
        }
      }
      case 261: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r10;
        out[1] = r11;
        return 0;
      }
      case 262: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r8, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\156", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca14[ARG_WIDTH] = {0};
        ca14[0] = r13;
        ca14[1] = r6;
        Value cr14[1] = {0};
        int status14 = run_block(2, ca14, cr14, fuel, depth + 1, memory);
        if (status14) return status14;
        Value r14 = cr14[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_concat(r12, r14, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_char_at(r5, r10.n, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {.s=(const unsigned char*)"\175", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {0};
        int text_status18 = text_eq(r16, r17, &r18, memory);
        if (text_status18) return text_status18;
        if (!*fuel) return 3;
        --*fuel;
        if (r18.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r15;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 263;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r15;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 264;
          continue;
        }
      }
      case 263: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        if (__builtin_add_overflow(r10.n, r13.n, &r14.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca15[ARG_WIDTH] = {0};
        ca15[0] = r9;
        ca15[1] = r7;
        Value cr15[1] = {0};
        int status15 = run_block(2, ca15, cr15, fuel, depth + 1, memory);
        if (status15) return status15;
        Value r15 = cr15[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_concat(r12, r15, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        next[1] = r14;
        next[2] = r16;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 264: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_char_at(r5, r10.n, &r13, memory);
        if (text_status13) return text_status13;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.s=(const unsigned char*)"\054", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_eq(r13, r14, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        if (r15.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 265;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          next[9] = r9;
          next[10] = r10;
          next[11] = r11;
          next[12] = r12;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 266;
          continue;
        }
      }
      case 265: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        if (__builtin_add_overflow(r10.n, r13.n, &r14.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r5;
        next[1] = r14;
        next[2] = r7;
        next[3] = r12;
        next[4] = r9;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 16;
        continue;
      }
      case 266: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        Value r9 = args[9];
        Value r10 = args[10];
        Value r11 = args[11];
        Value r12 = args[12];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 267: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        if (__builtin_add_overflow(r4.n, r6.n, &r7.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_char_at(r3, r7.n, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\166", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_eq(r8, r9, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=!r10.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r11.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 269;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 270;
          continue;
        }
      }
      case 268: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {0};
        int text_status6 = text_char_at(r3, r4.n, &r6, memory);
        if (text_status6) return text_status6;
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\050", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_eq(r6, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=!r8.n};
        if (!*fuel) return 3;
        --*fuel;
        if (r9.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 271;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 272;
          continue;
        }
      }
      case 269: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        if (__builtin_add_overflow(r4.n, r6.n, &r7.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r7;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      case 270: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        if (__builtin_add_overflow(r4.n, r6.n, &r7.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\144", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r4.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca11[ARG_WIDTH] = {0};
        ca11[0] = r8;
        ca11[1] = r10;
        Value cr11[1] = {0};
        int status11 = run_block(2, ca11, cr11, fuel, depth + 1, memory);
        if (status11) return status11;
        Value r11 = cr11[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r5, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r7;
        next[2] = r12;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 271: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.s=(const unsigned char*)"\145", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        if (__builtin_sub_overflow(r4.n, r7.n, &r8.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca9[ARG_WIDTH] = {0};
        ca9[0] = r6;
        ca9[1] = r8;
        Value cr9[1] = {0};
        int status9 = run_block(2, ca9, cr9, fuel, depth + 1, memory);
        if (status9) return status9;
        Value r9 = cr9[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r5, r9, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r4;
        out[1] = r10;
        return 0;
      }
      case 272: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        if (__builtin_add_overflow(r4.n, r6.n, &r7.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_char_at(r3, r7.n, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\051", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_eq(r8, r9, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        if (r10.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 273;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 274;
          continue;
        }
      }
      case 273: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        if (__builtin_add_overflow(r4.n, r6.n, &r7.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {.s=(const unsigned char*)"\167", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca9[ARG_WIDTH] = {0};
        ca9[0] = r8;
        ca9[1] = r4;
        Value cr9[1] = {0};
        int status9 = run_block(2, ca9, cr9, fuel, depth + 1, memory);
        if (status9) return status9;
        Value r9 = cr9[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r5, r9, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\141", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca12[ARG_WIDTH] = {0};
        ca12[0] = r11;
        ca12[1] = r4;
        Value cr12[1] = {0};
        int status12 = run_block(2, ca12, cr12, fuel, depth + 1, memory);
        if (status12) return status12;
        Value r12 = cr12[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r10, r12, &r13, memory);
        if (text_status13) return text_status13;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r7;
        next[2] = r13;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 274: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {0};
        if (__builtin_add_overflow(r4.n, r6.n, &r7.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r7;
        next[2] = r5;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 18;
        continue;
      }
      case 275: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r6;
        out[1] = r7;
        return 0;
      }
      case 276: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_concat(r5, r7, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\141", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca10[ARG_WIDTH] = {0};
        ca10[0] = r9;
        ca10[1] = r4;
        Value cr10[1] = {0};
        int status10 = run_block(2, ca10, cr10, fuel, depth + 1, memory);
        if (status10) return status10;
        Value r10 = cr10[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r8, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_char_at(r3, r6.n, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\054", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_eq(r12, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        if (r14.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 277;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r11;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 278;
          continue;
        }
      }
      case 277: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r6.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r10;
        next[2] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 18;
        continue;
      }
      case 278: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_char_at(r3, r6.n, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\051", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_eq(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        if (r11.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 279;
          continue;
        } else {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r3;
          next[4] = r4;
          next[5] = r5;
          next[6] = r6;
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 280;
          continue;
        }
      }
      case 279: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        if (__builtin_add_overflow(r6.n, r9.n, &r10.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r3;
        next[1] = r10;
        next[2] = r8;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 17;
        continue;
      }
      case 280: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        Value r7 = args[7];
        Value r8 = args[8];
        if (!*fuel) return 3;
        --*fuel;
        Value next[ARG_WIDTH] = {0};
        next[0] = r6;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 1;
        continue;
      }
      default: return 2;
    }
  }
}
typedef struct { const Value *input; Value *output; uint64_t *fuel; size_t *memory; int status; } DiagramRun;
static void *diagram_run(void *data) {
  DiagramRun *run = data;
  char base;
  diagram_stack_base = (uintptr_t)&base;
  run->status = run_block(0, run->input, run->output, run->fuel, 0, run->memory);
  return NULL;
}
static int diagram_start(DiagramRun *run) {
  pthread_attr_t attr;
  pthread_t thread;
  diagram_stack_budget = DIAGRAM_STACK_BYTES - ((size_t)1 << 20);
  if (!pthread_attr_init(&attr)) {
    int started = !pthread_attr_setstacksize(&attr, DIAGRAM_STACK_BYTES) &&
                  !pthread_create(&thread, &attr, diagram_run, run);
    pthread_attr_destroy(&attr);
    if (started) { pthread_join(thread, NULL); return run->status; }
  }
  diagram_stack_budget = (size_t)4 << 20;
  diagram_run(run);
  return run->status;
}
int main(int argc, char **argv) {
  if (argc == 2 && strcmp(argv[1], "--digest") == 0) { puts(diagram_digest); return 0; }
  if (argc != 2) { fputs("wrong argument count\n", stderr); return 2; }
  Value input[ARG_WIDTH] = {0};
  if (text_cli_input(argv[1], 0, &input[0])) {
    fputs("expected valid UTF-8 Text argument\n", stderr); return 2;
  }
  Value output[OUT_WIDTH] = {0};
  uint64_t fuel = UINT64_MAX;
  const char *fuel_text = getenv("DIAGRAM_FUEL");
  if (fuel_text) {
    char *fuel_end;
    errno = 0;
    uintmax_t fuel_value = strtoumax(fuel_text, &fuel_end, 10);
    if (errno == ERANGE || !fuel_text[0] || *fuel_end || fuel_text[0] == '-' || !fuel_value) {
      fputs("DIAGRAM_FUEL must be a positive integer\n", stderr);
      return 2;
    }
    fuel = (uint64_t)fuel_value;
  }
  size_t memory = 16777216;
  DiagramRun run = {input, output, &fuel, &memory, 0};
  int status = diagram_start(&run);
  if (status) {
    const char *errors[] = {"ok", "integer overflow", "invalid block", "fuel exhausted", "call depth exceeded", "integer division by zero", "Text memory limit exhausted", "invalid internal UTF-8 Text"};
    fprintf(stderr, "%s\n", status <= 7 ? errors[status] : "native flow failure");
    return 3;
  }
  fputs("{\"values\":[", stdout);
  json_text(output[0]);
  fputs("]}\n", stdout);
  return 0;
}
