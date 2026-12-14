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
#define ARG_WIDTH 11
#define OUT_WIDTH 1
static const char *diagram_digest = "50918196d3142c1e9537e839c6216404ce3e91158d01a2dc808e5ba16a6cdc1c";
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
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        if (__builtin_sub_overflow(INT64_C(0), r4.n, &r5.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r6 = {.n=r1.n == r5.n};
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
          block = 4;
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
          block = 5;
          continue;
        }
      }
      case 1: {
        Value r0 = args[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r1 = {0};
        int text_status1 = text_from_int(r0, &r1, memory);
        if (text_status1) return text_status1;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r1;
        return 0;
      }
      case 2: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca3[ARG_WIDTH] = {0};
        ca3[0] = r2;
        Value cr3[1] = {0};
        int status3 = run_block(1, ca3, cr3, fuel, depth + 1, memory);
        if (status3) return status3;
        Value r3 = cr3[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r4 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r5 = {0};
        if (__builtin_add_overflow(r2.n, r4.n, &r5.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca6[ARG_WIDTH] = {0};
        ca6[0] = r5;
        Value cr6[1] = {0};
        int status6 = run_block(1, ca6, cr6, fuel, depth + 1, memory);
        if (status6) return status6;
        Value r6 = cr6[0];
        if (!*fuel) return 3;
        --*fuel;
        if (r0.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          next[6] = r3;
          next[7] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 10;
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
          next[7] = r6;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 11;
          continue;
        }
      }
      case 3: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca3[ARG_WIDTH] = {0};
        ca3[0] = r2;
        Value cr3[1] = {0};
        int status3 = run_block(1, ca3, cr3, fuel, depth + 1, memory);
        if (status3) return status3;
        Value r3 = cr3[0];
        if (!*fuel) return 3;
        --*fuel;
        if (r0.n) {
          Value next[ARG_WIDTH] = {0};
          next[0] = r0;
          next[1] = r1;
          next[2] = r2;
          next[3] = r0;
          next[4] = r1;
          next[5] = r2;
          next[6] = r3;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 23;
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
          block = 24;
          continue;
        }
      }
      case 4: {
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
        Value r8 = {.s=(const unsigned char*)"", .len=0};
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
        block = 6;
        continue;
      }
      case 5: {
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
        Value r9 = {.n=r4.n == r8.n};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca10[ARG_WIDTH] = {0};
        ca10[0] = r9;
        ca10[1] = r5;
        ca10[2] = r7;
        Value cr10[1] = {0};
        int status10 = run_block(2, ca10, cr10, fuel, depth + 1, memory);
        if (status10) return status10;
        Value r10 = cr10[0];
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
        next[8] = r10;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 6;
        continue;
      }
      case 6: {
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
        Value r9 = {.s=(const unsigned char*)"\037", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r8, r9, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=INT64_C(1)};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        if (__builtin_sub_overflow(INT64_C(0), r11.n, &r12.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=r6.n == r12.n};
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
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 7;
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
          next[8] = r10;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 8;
          continue;
        }
      }
      case 7: {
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
        Value r9 = {.s=(const unsigned char*)"", .len=0};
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
        block = 9;
        continue;
      }
      case 8: {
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
        Value r10 = {.n=r4.n == r9.n};
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca11[ARG_WIDTH] = {0};
        ca11[0] = r10;
        ca11[1] = r6;
        ca11[2] = r7;
        Value cr11[1] = {0};
        int status11 = run_block(3, ca11, cr11, fuel, depth + 1, memory);
        if (status11) return status11;
        Value r11 = cr11[0];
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
        next[9] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 9;
        continue;
      }
      case 9: {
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
        int text_status10 = text_concat(r8, r9, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r10;
        return 0;
      }
      case 10: {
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
        Value r8 = {.s=(const unsigned char*)"\151\156\160\165\164\133", .len=6};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_concat(r8, r6, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\135\056\156", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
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
        next[8] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 12;
        continue;
      }
      case 11: {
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
        Value r8 = {.s=(const unsigned char*)"\151\156\160\165\164\133", .len=6};
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {0};
        int text_status9 = text_concat(r8, r6, &r9, memory);
        if (text_status9) return text_status9;
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.s=(const unsigned char*)"\135", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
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
        next[8] = r11;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 12;
        continue;
      }
      case 12: {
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
        Value r9 = {.n=INT64_C(6)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r4.n >= r9.n};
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
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 13;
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
          block = 14;
          continue;
        }
      }
      case 13: {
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
        Value r9 = {.s=(const unsigned char*)"\040\040\151\146\040\050\154\151\163\164\137\151\156\160\165\164\050\141\162\147\166\133", .len=22};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r9, r7, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\135\054\040", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.n=INT64_C(6)};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        if (__builtin_sub_overflow(r4.n, r13.n, &r14.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca15[ARG_WIDTH] = {0};
        ca15[0] = r14;
        Value cr15[1] = {0};
        int status15 = run_block(1, ca15, cr15, fuel, depth + 1, memory);
        if (status15) return status15;
        Value r15 = cr15[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_concat(r12, r15, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {.s=(const unsigned char*)"\054\040\046", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {0};
        int text_status18 = text_concat(r16, r17, &r18, memory);
        if (text_status18) return text_status18;
        if (!*fuel) return 3;
        --*fuel;
        Value r19 = {0};
        int text_status19 = text_concat(r18, r8, &r19, memory);
        if (text_status19) return text_status19;
        if (!*fuel) return 3;
        --*fuel;
        Value r20 = {.s=(const unsigned char*)"\051\051\040\173\012", .len=5};
        if (!*fuel) return 3;
        --*fuel;
        Value r21 = {0};
        int text_status21 = text_concat(r19, r20, &r21, memory);
        if (text_status21) return text_status21;
        if (!*fuel) return 3;
        --*fuel;
        Value r22 = {.s=(const unsigned char*)"\040\040\040\040\146\160\165\164\163\050\042\151\156\166\141\154\151\144\040\154\151\163\164\040\141\162\147\165\155\145\156\164\134\156\042\054\040\163\164\144\145\162\162\051\073\040\162\145\164\165\162\156\040\062\073\012", .len=56};
        if (!*fuel) return 3;
        --*fuel;
        Value r23 = {0};
        int text_status23 = text_concat(r21, r22, &r23, memory);
        if (text_status23) return text_status23;
        if (!*fuel) return 3;
        --*fuel;
        Value r24 = {.s=(const unsigned char*)"\040\040\175", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r25 = {0};
        int text_status25 = text_concat(r23, r24, &r25, memory);
        if (text_status25) return text_status25;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r25;
        return 0;
      }
      case 14: {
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
        Value r10 = {.n=r4.n == r9.n};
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
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 15;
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
          block = 16;
          continue;
        }
      }
      case 15: {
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
        Value r9 = {.s=(const unsigned char*)"\040\040\151\146\040\050\041\163\164\162\143\155\160\050\141\162\147\166\133", .len=19};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r9, r7, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\135\054\040\042\164\162\165\145\042\051\040\174\174\040\041\163\164\162\143\155\160\050\141\162\147\166\133", .len=27};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r12, r7, &r13, memory);
        if (text_status13) return text_status13;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.s=(const unsigned char*)"\135\054\040\042\061\042\051\051\040", .len=9};
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_concat(r13, r14, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_concat(r15, r8, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {.s=(const unsigned char*)"\040\075\040\061\073\012", .len=6};
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {0};
        int text_status18 = text_concat(r16, r17, &r18, memory);
        if (text_status18) return text_status18;
        if (!*fuel) return 3;
        --*fuel;
        Value r19 = {.s=(const unsigned char*)"\040\040\145\154\163\145\040\151\146\040\050\041\163\164\162\143\155\160\050\141\162\147\166\133", .len=24};
        if (!*fuel) return 3;
        --*fuel;
        Value r20 = {0};
        int text_status20 = text_concat(r18, r19, &r20, memory);
        if (text_status20) return text_status20;
        if (!*fuel) return 3;
        --*fuel;
        Value r21 = {0};
        int text_status21 = text_concat(r20, r7, &r21, memory);
        if (text_status21) return text_status21;
        if (!*fuel) return 3;
        --*fuel;
        Value r22 = {.s=(const unsigned char*)"\135\054\040\042\146\141\154\163\145\042\051\040\174\174\040\041\163\164\162\143\155\160\050\141\162\147\166\133", .len=28};
        if (!*fuel) return 3;
        --*fuel;
        Value r23 = {0};
        int text_status23 = text_concat(r21, r22, &r23, memory);
        if (text_status23) return text_status23;
        if (!*fuel) return 3;
        --*fuel;
        Value r24 = {0};
        int text_status24 = text_concat(r23, r7, &r24, memory);
        if (text_status24) return text_status24;
        if (!*fuel) return 3;
        --*fuel;
        Value r25 = {.s=(const unsigned char*)"\135\054\040\042\060\042\051\051\040", .len=9};
        if (!*fuel) return 3;
        --*fuel;
        Value r26 = {0};
        int text_status26 = text_concat(r24, r25, &r26, memory);
        if (text_status26) return text_status26;
        if (!*fuel) return 3;
        --*fuel;
        Value r27 = {0};
        int text_status27 = text_concat(r26, r8, &r27, memory);
        if (text_status27) return text_status27;
        if (!*fuel) return 3;
        --*fuel;
        Value r28 = {.s=(const unsigned char*)"\040\075\040\060\073\012", .len=6};
        if (!*fuel) return 3;
        --*fuel;
        Value r29 = {0};
        int text_status29 = text_concat(r27, r28, &r29, memory);
        if (text_status29) return text_status29;
        if (!*fuel) return 3;
        --*fuel;
        Value r30 = {.s=(const unsigned char*)"\040\040\145\154\163\145\040\173\040\146\160\165\164\163\050\042\145\170\160\145\143\164\145\144\040\102\157\157\154\145\141\156\040\141\162\147\165\155\145\156\164\134\156\042\054\040\163\164\144\145\162\162\051\073\040\162\145\164\165\162\156\040\062\073\040\175", .len=66};
        if (!*fuel) return 3;
        --*fuel;
        Value r31 = {0};
        int text_status31 = text_concat(r29, r30, &r31, memory);
        if (text_status31) return text_status31;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r31;
        return 0;
      }
      case 16: {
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
        Value r9 = {.n=INT64_C(2)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r4.n == r9.n};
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
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 17;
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
          block = 18;
          continue;
        }
      }
      case 17: {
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
        Value r9 = {.s=(const unsigned char*)"\040\040\151\146\040\050\163\164\162\143\155\160\050\141\162\147\166\133", .len=18};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r9, r7, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\135\054\040\042\156\165\154\154\042\051\051\040\173\012", .len=14};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\040\040\040\040\146\160\165\164\163\050\042\145\170\160\145\143\164\145\144\040\156\165\154\154\040\125\156\151\164\040\141\162\147\165\155\145\156\164\134\156\042\054\040\163\164\144\145\162\162\051\073\040\162\145\164\165\162\156\040\062\073\012", .len=62};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r12, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {.s=(const unsigned char*)"\040\040\175", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_concat(r14, r15, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r16;
        return 0;
      }
      case 18: {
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
        Value r9 = {.n=INT64_C(3)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r4.n == r9.n};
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
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 19;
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
          block = 20;
          continue;
        }
      }
      case 19: {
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
        Value r9 = {.s=(const unsigned char*)"\040\040\151\146\040\050\164\145\170\164\137\143\154\151\137\151\156\160\165\164\050\141\162\147\166\133", .len=26};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r9, r7, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\135\054\040", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r12, r6, &r13, memory);
        if (text_status13) return text_status13;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.s=(const unsigned char*)"\054\040\046\151\156\160\165\164\133", .len=9};
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_concat(r13, r14, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {0};
        int text_status16 = text_concat(r15, r6, &r16, memory);
        if (text_status16) return text_status16;
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {.s=(const unsigned char*)"\135\051\051\040\173\012", .len=6};
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {0};
        int text_status18 = text_concat(r16, r17, &r18, memory);
        if (text_status18) return text_status18;
        if (!*fuel) return 3;
        --*fuel;
        Value r19 = {.s=(const unsigned char*)"\040\040\040\040\146\160\165\164\163\050\042\145\170\160\145\143\164\145\144\040\166\141\154\151\144\040\125\124\106\055\070\040\124\145\170\164\040\141\162\147\165\155\145\156\164\134\156\042\054\040\163\164\144\145\162\162\051\073\040\162\145\164\165\162\156\040\062\073\012", .len=69};
        if (!*fuel) return 3;
        --*fuel;
        Value r20 = {0};
        int text_status20 = text_concat(r18, r19, &r20, memory);
        if (text_status20) return text_status20;
        if (!*fuel) return 3;
        --*fuel;
        Value r21 = {.s=(const unsigned char*)"\040\040\175", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r22 = {0};
        int text_status22 = text_concat(r20, r21, &r22, memory);
        if (text_status22) return text_status22;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r22;
        return 0;
      }
      case 20: {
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
        Value r9 = {.n=INT64_C(5)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r4.n == r9.n};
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
          next[7] = r7;
          next[8] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 21;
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
          block = 22;
          continue;
        }
      }
      case 21: {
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
        Value r9 = {.s=(const unsigned char*)"\040\040\143\150\141\162\040\052\145\156\144", .len=11};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r9, r6, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\073\040\145\162\162\156\157\040\075\040\060\073\012", .len=13};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\040\040\165\151\156\164\155\141\170\137\164\040\166\141\154\165\145", .len=17};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r12, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_concat(r14, r6, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.s=(const unsigned char*)"\040\075\040\163\164\162\164\157\165\155\141\170\050\141\162\147\166\133", .len=18};
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {0};
        int text_status17 = text_concat(r15, r16, &r17, memory);
        if (text_status17) return text_status17;
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {0};
        int text_status18 = text_concat(r17, r7, &r18, memory);
        if (text_status18) return text_status18;
        if (!*fuel) return 3;
        --*fuel;
        Value r19 = {.s=(const unsigned char*)"\135\054\040\046\145\156\144", .len=7};
        if (!*fuel) return 3;
        --*fuel;
        Value r20 = {0};
        int text_status20 = text_concat(r18, r19, &r20, memory);
        if (text_status20) return text_status20;
        if (!*fuel) return 3;
        --*fuel;
        Value r21 = {0};
        int text_status21 = text_concat(r20, r6, &r21, memory);
        if (text_status21) return text_status21;
        if (!*fuel) return 3;
        --*fuel;
        Value r22 = {.s=(const unsigned char*)"\054\040\061\060\051\073\012", .len=7};
        if (!*fuel) return 3;
        --*fuel;
        Value r23 = {0};
        int text_status23 = text_concat(r21, r22, &r23, memory);
        if (text_status23) return text_status23;
        if (!*fuel) return 3;
        --*fuel;
        Value r24 = {.s=(const unsigned char*)"\040\040\151\146\040\050\145\162\162\156\157\040\075\075\040\105\122\101\116\107\105\040\174\174\040\141\162\147\166\133", .len=30};
        if (!*fuel) return 3;
        --*fuel;
        Value r25 = {0};
        int text_status25 = text_concat(r23, r24, &r25, memory);
        if (text_status25) return text_status25;
        if (!*fuel) return 3;
        --*fuel;
        Value r26 = {0};
        int text_status26 = text_concat(r25, r7, &r26, memory);
        if (text_status26) return text_status26;
        if (!*fuel) return 3;
        --*fuel;
        Value r27 = {.s=(const unsigned char*)"\135\133\060\135\040\074\040\047\060\047\040\174\174\040\141\162\147\166\133", .len=19};
        if (!*fuel) return 3;
        --*fuel;
        Value r28 = {0};
        int text_status28 = text_concat(r26, r27, &r28, memory);
        if (text_status28) return text_status28;
        if (!*fuel) return 3;
        --*fuel;
        Value r29 = {0};
        int text_status29 = text_concat(r28, r7, &r29, memory);
        if (text_status29) return text_status29;
        if (!*fuel) return 3;
        --*fuel;
        Value r30 = {.s=(const unsigned char*)"\135\133\060\135\040\076\040\047\071\047\040\174\174\040\052\145\156\144", .len=18};
        if (!*fuel) return 3;
        --*fuel;
        Value r31 = {0};
        int text_status31 = text_concat(r29, r30, &r31, memory);
        if (text_status31) return text_status31;
        if (!*fuel) return 3;
        --*fuel;
        Value r32 = {0};
        int text_status32 = text_concat(r31, r6, &r32, memory);
        if (text_status32) return text_status32;
        if (!*fuel) return 3;
        --*fuel;
        Value r33 = {.s=(const unsigned char*)"\040\174\174\040\166\141\154\165\145", .len=9};
        if (!*fuel) return 3;
        --*fuel;
        Value r34 = {0};
        int text_status34 = text_concat(r32, r33, &r34, memory);
        if (text_status34) return text_status34;
        if (!*fuel) return 3;
        --*fuel;
        Value r35 = {0};
        int text_status35 = text_concat(r34, r6, &r35, memory);
        if (text_status35) return text_status35;
        if (!*fuel) return 3;
        --*fuel;
        Value r36 = {.s=(const unsigned char*)"\040\076\040\125\111\116\124\066\064\137\115\101\130\051\040\173\012", .len=17};
        if (!*fuel) return 3;
        --*fuel;
        Value r37 = {0};
        int text_status37 = text_concat(r35, r36, &r37, memory);
        if (text_status37) return text_status37;
        if (!*fuel) return 3;
        --*fuel;
        Value r38 = {.s=(const unsigned char*)"\040\040\040\040\146\160\165\164\163\050\042\145\170\160\145\143\164\145\144\040\165\156\163\151\147\156\145\144\040\066\064\055\142\151\164\040\151\156\164\145\147\145\162\134\156\042\054\040\163\164\144\145\162\162\051\073\040\162\145\164\165\162\156\040\062\073\012", .len=67};
        if (!*fuel) return 3;
        --*fuel;
        Value r39 = {0};
        int text_status39 = text_concat(r37, r38, &r39, memory);
        if (text_status39) return text_status39;
        if (!*fuel) return 3;
        --*fuel;
        Value r40 = {.s=(const unsigned char*)"\040\040\175\012", .len=4};
        if (!*fuel) return 3;
        --*fuel;
        Value r41 = {0};
        int text_status41 = text_concat(r39, r40, &r41, memory);
        if (text_status41) return text_status41;
        if (!*fuel) return 3;
        --*fuel;
        Value r42 = {.s=(const unsigned char*)"\040\040", .len=2};
        if (!*fuel) return 3;
        --*fuel;
        Value r43 = {0};
        int text_status43 = text_concat(r41, r42, &r43, memory);
        if (text_status43) return text_status43;
        if (!*fuel) return 3;
        --*fuel;
        Value r44 = {0};
        int text_status44 = text_concat(r43, r8, &r44, memory);
        if (text_status44) return text_status44;
        if (!*fuel) return 3;
        --*fuel;
        Value r45 = {.s=(const unsigned char*)"\040\075\040\050\151\156\164\066\064\137\164\051\050\165\151\156\164\066\064\137\164\051\166\141\154\165\145", .len=27};
        if (!*fuel) return 3;
        --*fuel;
        Value r46 = {0};
        int text_status46 = text_concat(r44, r45, &r46, memory);
        if (text_status46) return text_status46;
        if (!*fuel) return 3;
        --*fuel;
        Value r47 = {0};
        int text_status47 = text_concat(r46, r6, &r47, memory);
        if (text_status47) return text_status47;
        if (!*fuel) return 3;
        --*fuel;
        Value r48 = {.s=(const unsigned char*)"\073", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r49 = {0};
        int text_status49 = text_concat(r47, r48, &r49, memory);
        if (text_status49) return text_status49;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r49;
        return 0;
      }
      case 22: {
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
        Value r9 = {.s=(const unsigned char*)"\040\040\143\150\141\162\040\052\145\156\144", .len=11};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r9, r6, &r10, memory);
        if (text_status10) return text_status10;
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.s=(const unsigned char*)"\073\040\145\162\162\156\157\040\075\040\060\073\012", .len=13};
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {0};
        int text_status12 = text_concat(r10, r11, &r12, memory);
        if (text_status12) return text_status12;
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {.s=(const unsigned char*)"\040\040\151\156\164\155\141\170\137\164\040\166\141\154\165\145", .len=16};
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {0};
        int text_status14 = text_concat(r12, r13, &r14, memory);
        if (text_status14) return text_status14;
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        int text_status15 = text_concat(r14, r6, &r15, memory);
        if (text_status15) return text_status15;
        if (!*fuel) return 3;
        --*fuel;
        Value r16 = {.s=(const unsigned char*)"\040\075\040\163\164\162\164\157\151\155\141\170\050\141\162\147\166\133", .len=18};
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {0};
        int text_status17 = text_concat(r15, r16, &r17, memory);
        if (text_status17) return text_status17;
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {0};
        int text_status18 = text_concat(r17, r7, &r18, memory);
        if (text_status18) return text_status18;
        if (!*fuel) return 3;
        --*fuel;
        Value r19 = {.s=(const unsigned char*)"\135\054\040\046\145\156\144", .len=7};
        if (!*fuel) return 3;
        --*fuel;
        Value r20 = {0};
        int text_status20 = text_concat(r18, r19, &r20, memory);
        if (text_status20) return text_status20;
        if (!*fuel) return 3;
        --*fuel;
        Value r21 = {0};
        int text_status21 = text_concat(r20, r6, &r21, memory);
        if (text_status21) return text_status21;
        if (!*fuel) return 3;
        --*fuel;
        Value r22 = {.s=(const unsigned char*)"\054\040\061\060\051\073\012", .len=7};
        if (!*fuel) return 3;
        --*fuel;
        Value r23 = {0};
        int text_status23 = text_concat(r21, r22, &r23, memory);
        if (text_status23) return text_status23;
        if (!*fuel) return 3;
        --*fuel;
        Value r24 = {.s=(const unsigned char*)"\040\040\151\146\040\050\145\162\162\156\157\040\075\075\040\105\122\101\116\107\105\040\174\174\040\041\141\162\147\166\133", .len=31};
        if (!*fuel) return 3;
        --*fuel;
        Value r25 = {0};
        int text_status25 = text_concat(r23, r24, &r25, memory);
        if (text_status25) return text_status25;
        if (!*fuel) return 3;
        --*fuel;
        Value r26 = {0};
        int text_status26 = text_concat(r25, r7, &r26, memory);
        if (text_status26) return text_status26;
        if (!*fuel) return 3;
        --*fuel;
        Value r27 = {.s=(const unsigned char*)"\135\133\060\135\040\174\174\040\052\145\156\144", .len=12};
        if (!*fuel) return 3;
        --*fuel;
        Value r28 = {0};
        int text_status28 = text_concat(r26, r27, &r28, memory);
        if (text_status28) return text_status28;
        if (!*fuel) return 3;
        --*fuel;
        Value r29 = {0};
        int text_status29 = text_concat(r28, r6, &r29, memory);
        if (text_status29) return text_status29;
        if (!*fuel) return 3;
        --*fuel;
        Value r30 = {.s=(const unsigned char*)"\040\174\174\040\166\141\154\165\145", .len=9};
        if (!*fuel) return 3;
        --*fuel;
        Value r31 = {0};
        int text_status31 = text_concat(r29, r30, &r31, memory);
        if (text_status31) return text_status31;
        if (!*fuel) return 3;
        --*fuel;
        Value r32 = {0};
        int text_status32 = text_concat(r31, r6, &r32, memory);
        if (text_status32) return text_status32;
        if (!*fuel) return 3;
        --*fuel;
        Value r33 = {.s=(const unsigned char*)"\040\074\040\111\116\124\066\064\137\115\111\116\040\174\174\040\166\141\154\165\145", .len=21};
        if (!*fuel) return 3;
        --*fuel;
        Value r34 = {0};
        int text_status34 = text_concat(r32, r33, &r34, memory);
        if (text_status34) return text_status34;
        if (!*fuel) return 3;
        --*fuel;
        Value r35 = {0};
        int text_status35 = text_concat(r34, r6, &r35, memory);
        if (text_status35) return text_status35;
        if (!*fuel) return 3;
        --*fuel;
        Value r36 = {.s=(const unsigned char*)"\040\076\040\111\116\124\066\064\137\115\101\130\051\040\173\012", .len=16};
        if (!*fuel) return 3;
        --*fuel;
        Value r37 = {0};
        int text_status37 = text_concat(r35, r36, &r37, memory);
        if (text_status37) return text_status37;
        if (!*fuel) return 3;
        --*fuel;
        Value r38 = {.s=(const unsigned char*)"\040\040\040\040\146\160\165\164\163\050\042\145\170\160\145\143\164\145\144\040\163\151\147\156\145\144\040\066\064\055\142\151\164\040\151\156\164\145\147\145\162\134\156\042\054\040\163\164\144\145\162\162\051\073\040\162\145\164\165\162\156\040\062\073\012", .len=65};
        if (!*fuel) return 3;
        --*fuel;
        Value r39 = {0};
        int text_status39 = text_concat(r37, r38, &r39, memory);
        if (text_status39) return text_status39;
        if (!*fuel) return 3;
        --*fuel;
        Value r40 = {.s=(const unsigned char*)"\040\040\175\012", .len=4};
        if (!*fuel) return 3;
        --*fuel;
        Value r41 = {0};
        int text_status41 = text_concat(r39, r40, &r41, memory);
        if (text_status41) return text_status41;
        if (!*fuel) return 3;
        --*fuel;
        Value r42 = {.s=(const unsigned char*)"\040\040", .len=2};
        if (!*fuel) return 3;
        --*fuel;
        Value r43 = {0};
        int text_status43 = text_concat(r41, r42, &r43, memory);
        if (text_status43) return text_status43;
        if (!*fuel) return 3;
        --*fuel;
        Value r44 = {0};
        int text_status44 = text_concat(r43, r8, &r44, memory);
        if (text_status44) return text_status44;
        if (!*fuel) return 3;
        --*fuel;
        Value r45 = {.s=(const unsigned char*)"\040\075\040\050\151\156\164\066\064\137\164\051\166\141\154\165\145", .len=17};
        if (!*fuel) return 3;
        --*fuel;
        Value r46 = {0};
        int text_status46 = text_concat(r44, r45, &r46, memory);
        if (text_status46) return text_status46;
        if (!*fuel) return 3;
        --*fuel;
        Value r47 = {0};
        int text_status47 = text_concat(r46, r6, &r47, memory);
        if (text_status47) return text_status47;
        if (!*fuel) return 3;
        --*fuel;
        Value r48 = {.s=(const unsigned char*)"\073", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r49 = {0};
        int text_status49 = text_concat(r47, r48, &r49, memory);
        if (text_status49) return text_status49;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r49;
        return 0;
      }
      case 23: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\157\165\164\160\165\164\133", .len=7};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_concat(r7, r6, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\135\056\156", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r8, r9, &r10, memory);
        if (text_status10) return text_status10;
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
        block = 25;
        continue;
      }
      case 24: {
        Value r0 = args[0];
        Value r1 = args[1];
        Value r2 = args[2];
        Value r3 = args[3];
        Value r4 = args[4];
        Value r5 = args[5];
        Value r6 = args[6];
        if (!*fuel) return 3;
        --*fuel;
        Value r7 = {.s=(const unsigned char*)"\157\165\164\160\165\164\133", .len=7};
        if (!*fuel) return 3;
        --*fuel;
        Value r8 = {0};
        int text_status8 = text_concat(r7, r6, &r8, memory);
        if (text_status8) return text_status8;
        if (!*fuel) return 3;
        --*fuel;
        Value r9 = {.s=(const unsigned char*)"\135", .len=1};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {0};
        int text_status10 = text_concat(r8, r9, &r10, memory);
        if (text_status10) return text_status10;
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
        block = 25;
        continue;
      }
      case 25: {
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
          next[7] = r7;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 26;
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
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 27;
          continue;
        }
      }
      case 26: {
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
        Value r8 = {.s=(const unsigned char*)"", .len=0};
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
        block = 28;
        continue;
      }
      case 27: {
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
        Value r8 = {.s=(const unsigned char*)"\040\040\146\160\165\164\143\050\047\054\047\054\040\163\164\144\157\165\164\051\073\012", .len=22};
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
        block = 28;
        continue;
      }
      case 28: {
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
        Value r9 = {.n=INT64_C(6)};
        if (!*fuel) return 3;
        --*fuel;
        Value r10 = {.n=r4.n >= r9.n};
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
          next[7] = r7;
          next[8] = r8;
          next[9] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 29;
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
          next[9] = r8;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 30;
          continue;
        }
      }
      case 29: {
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
        Value r10 = {.s=(const unsigned char*)"\040\040\154\151\163\164\137\157\165\164\160\165\164\050", .len=14};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r10, r7, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\054\040", .len=2};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r11, r12, &r13, memory);
        if (text_status13) return text_status13;
        if (!*fuel) return 3;
        --*fuel;
        Value r14 = {.n=INT64_C(6)};
        if (!*fuel) return 3;
        --*fuel;
        Value r15 = {0};
        if (__builtin_sub_overflow(r4.n, r14.n, &r15.n)) return 1;
        if (!*fuel) return 3;
        --*fuel;
        if (diagram_stack_exhausted()) return 4;
        Value ca16[ARG_WIDTH] = {0};
        ca16[0] = r15;
        Value cr16[1] = {0};
        int status16 = run_block(1, ca16, cr16, fuel, depth + 1, memory);
        if (status16) return status16;
        Value r16 = cr16[0];
        if (!*fuel) return 3;
        --*fuel;
        Value r17 = {0};
        int text_status17 = text_concat(r13, r16, &r17, memory);
        if (text_status17) return text_status17;
        if (!*fuel) return 3;
        --*fuel;
        Value r18 = {.s=(const unsigned char*)"\051\073", .len=2};
        if (!*fuel) return 3;
        --*fuel;
        Value r19 = {0};
        int text_status19 = text_concat(r17, r18, &r19, memory);
        if (text_status19) return text_status19;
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
        next[10] = r19;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 31;
        continue;
      }
      case 30: {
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
        Value r11 = {.n=r4.n == r10.n};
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
          next[9] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 32;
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
          block = 33;
          continue;
        }
      }
      case 31: {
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
        int text_status11 = text_concat(r9, r10, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        out[0] = r11;
        return 0;
      }
      case 32: {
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
        Value r10 = {.s=(const unsigned char*)"\040\040\146\160\165\164\163\050", .len=8};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r10, r7, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\040\077\040\042\164\162\165\145\042\040\072\040\042\146\141\154\163\145\042\054\040\163\164\144\157\165\164\051\073", .len=29};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r11, r12, &r13, memory);
        if (text_status13) return text_status13;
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
        next[10] = r13;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 34;
        continue;
      }
      case 33: {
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
        Value r11 = {.n=r4.n == r10.n};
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
          next[9] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 35;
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
          block = 36;
          continue;
        }
      }
      case 34: {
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
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 31;
        continue;
      }
      case 35: {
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
        Value r10 = {.s=(const unsigned char*)"\040\040\146\160\165\164\163\050\042\156\165\154\154\042\054\040\163\164\144\157\165\164\051\073", .len=24};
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
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 37;
        continue;
      }
      case 36: {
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
        Value r10 = {.n=INT64_C(3)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=r4.n == r10.n};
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
          next[9] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 38;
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
          block = 39;
          continue;
        }
      }
      case 37: {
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
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 34;
        continue;
      }
      case 38: {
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
        Value r10 = {.s=(const unsigned char*)"\040\040\152\163\157\156\137\164\145\170\164\050\157\165\164\160\165\164\133", .len=19};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r10, r6, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\135\051\073", .len=3};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r11, r12, &r13, memory);
        if (text_status13) return text_status13;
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
        next[10] = r13;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 40;
        continue;
      }
      case 39: {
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
        Value r10 = {.n=INT64_C(5)};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {.n=r4.n == r10.n};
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
          next[9] = r9;
          for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
          block = 41;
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
          block = 42;
          continue;
        }
      }
      case 40: {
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
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 37;
        continue;
      }
      case 41: {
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
        Value r10 = {.s=(const unsigned char*)"\040\040\160\162\151\156\164\146\050\042\045\042\040\120\122\111\165\066\064\054\040\050\165\151\156\164\066\064\137\164\051", .len=31};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r10, r7, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\051\073", .len=2};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r11, r12, &r13, memory);
        if (text_status13) return text_status13;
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
        next[10] = r13;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 43;
        continue;
      }
      case 42: {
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
        Value r10 = {.s=(const unsigned char*)"\040\040\160\162\151\156\164\146\050\042\045\042\040\120\122\111\144\066\064\054\040", .len=21};
        if (!*fuel) return 3;
        --*fuel;
        Value r11 = {0};
        int text_status11 = text_concat(r10, r7, &r11, memory);
        if (text_status11) return text_status11;
        if (!*fuel) return 3;
        --*fuel;
        Value r12 = {.s=(const unsigned char*)"\051\073", .len=2};
        if (!*fuel) return 3;
        --*fuel;
        Value r13 = {0};
        int text_status13 = text_concat(r11, r12, &r13, memory);
        if (text_status13) return text_status13;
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
        next[10] = r13;
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 43;
        continue;
      }
      case 43: {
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
        for (size_t i = 0; i < ARG_WIDTH; ++i) args[i] = next[i];
        block = 40;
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
  if (argc != 5) { fputs("wrong argument count\n", stderr); return 2; }
  Value input[ARG_WIDTH] = {0};
  char *end0; errno = 0;
  intmax_t value0 = strtoimax(argv[1], &end0, 10);
  if (errno == ERANGE || !argv[1][0] || *end0 || value0 < INT64_MIN || value0 > INT64_MAX) {
    fputs("expected signed 64-bit integer\n", stderr); return 2;
  }
  input[0].n = (int64_t)value0;
  char *end1; errno = 0;
  intmax_t value1 = strtoimax(argv[2], &end1, 10);
  if (errno == ERANGE || !argv[2][0] || *end1 || value1 < INT64_MIN || value1 > INT64_MAX) {
    fputs("expected signed 64-bit integer\n", stderr); return 2;
  }
  input[1].n = (int64_t)value1;
  char *end2; errno = 0;
  intmax_t value2 = strtoimax(argv[3], &end2, 10);
  if (errno == ERANGE || !argv[3][0] || *end2 || value2 < INT64_MIN || value2 > INT64_MAX) {
    fputs("expected signed 64-bit integer\n", stderr); return 2;
  }
  input[2].n = (int64_t)value2;
  char *end3; errno = 0;
  intmax_t value3 = strtoimax(argv[4], &end3, 10);
  if (errno == ERANGE || !argv[4][0] || *end3 || value3 < INT64_MIN || value3 > INT64_MAX) {
    fputs("expected signed 64-bit integer\n", stderr); return 2;
  }
  input[3].n = (int64_t)value3;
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
