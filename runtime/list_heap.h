/* Nonmoving collector for a standalone Flow executable. Slot zero is nil.
   Only the tail of a list cell is traced. Scalar heads are never pointers. */
typedef struct {
    int64_t head;
    uint32_t tail;
    unsigned char marked;
} ListCell;

typedef struct ListRoots {
    const int64_t *slots;
    size_t count;
    struct ListRoots *previous;
} ListRoots;

static ListCell *list_cells;
static ListRoots *list_roots;
static uint32_t list_limit, list_used, list_free;
static uint64_t list_collections, list_allocations, list_reclaimed;

static void list_cleanup(void) {
    if (getenv("DIAGRAM_HEAP_STATS")) {
        fprintf(stderr, "list heap: allocations=%" PRIu64 " collections=%" PRIu64
                " reclaimed=%" PRIu64 "\n",
                list_allocations, list_collections, list_reclaimed);
    }
    free(list_cells);
}

static int list_start(void) {
    const char *text = getenv("DIAGRAM_HEAP_CELLS");
    list_limit = 1048576;
    if (text) {
        if (!*text || strspn(text, "0123456789") != strlen(text)) return 1;
        errno = 0;
        uintmax_t n = strtoumax(text, NULL, 10);
        if (errno || n == 0 || n > 4194304) return 1;
        list_limit = (uint32_t)n;
    }
    if (atexit(list_cleanup)) return 1;
    list_cells = calloc((size_t)list_limit + 1, sizeof(ListCell));
    return list_cells == NULL;
}

static void list_push(ListRoots *frame, const int64_t *slots, size_t count) {
    frame->slots = slots;
    frame->count = count;
    frame->previous = list_roots;
    list_roots = frame;
}

static void list_pop(void) {
    list_roots = list_roots->previous;
}

static void list_collect(void) {
    ++list_collections;
    /* Bounded by the number of reachable cells, even with shared tails. */
    for (ListRoots *frame = list_roots; frame; frame = frame->previous) {
        for (size_t i = 0; i < frame->count; ++i) {
            uint32_t ref = (uint32_t)frame->slots[i];
            while (ref && !list_cells[ref].marked) {
                list_cells[ref].marked = 1;
                ref = list_cells[ref].tail;
            }
        }
    }
    /* Collection only runs once all available slots have been allocated. */
    for (uint32_t i = 1; i <= list_used; ++i) {
        if (list_cells[i].marked) {
            list_cells[i].marked = 0;
        } else {
            list_cells[i].tail = list_free;
            list_free = i;
            ++list_reclaimed;
        }
    }
}

static int list_cons(int64_t head, int64_t tail, int64_t *result) {
    if (!list_free && list_used == list_limit) list_collect();
    uint32_t slot;
    if (list_free) {
        slot = list_free;
        list_free = list_cells[slot].tail;
    } else if (list_used < list_limit) {
        slot = ++list_used;
    } else {
        fputs("list heap exhausted\n", stderr);
        return 6;
    }
    ++list_allocations;
    list_cells[slot] = (ListCell){head, (uint32_t)tail, 0};
    *result = slot;
    return 0;
}

static inline int list_compare(int64_t a, int64_t b, int word) {
    while (a != b) {
        if (!a || !b) return a ? 1 : -1;
        int64_t x = list_cells[a].head, y = list_cells[b].head;
        if (x != y) {
            int less = word ? (uint64_t)x < (uint64_t)y : x < y;
            return less ? -1 : 1;
        }
        a = list_cells[a].tail;
        b = list_cells[b].tail;
    }
    return 0;
}

static const char *list_space(const char *s) {
    return s + strspn(s, " \t\r\n");
}

/* Accept JSON arrays of the exact scalar kind, without lossy conversion.
   Codes 0,1,2,4,5 are shared with the Diagram CLI emitter. */
static inline int list_input(const char *s, unsigned kind, int64_t *result) {
    s = list_space(s);
    if (*s != '[') return 1;
    s = list_space(s + 1);
    int64_t last = 0;
    if (*s != ']') for (;;) {
        int64_t value = 0;
        if (kind == 1) {
            if (!strncmp(s, "true", 4)) { value = 1; s += 4; }
            else if (!strncmp(s, "false", 5)) s += 5;
            else return 1;
        } else if (kind == 2) {
            if (strncmp(s, "null", 4)) return 1;
            s += 4;
        } else {
            const char *digit = s + (*s == '-' && kind != 5);
            if (*digit < '0' || *digit > '9') return 1;
            if (*digit == '0' && digit[1] >= '0' && digit[1] <= '9') return 1;
            char *end;
            errno = 0;
            if (kind == 5) {
                uintmax_t n = strtoumax(s, &end, 10);
                if (errno || n > UINT64_MAX) return 1;
                value = (int64_t)(uint64_t)n;
            } else {
                intmax_t n = strtoimax(s, &end, 10);
                if (errno || n < INT64_MIN || n > INT64_MAX) return 1;
                value = (int64_t)n;
            }
            s = end;
        }
        int64_t ref;
        if (list_cons(value, 0, &ref)) return 1;
        /* Only the private input builder mutates a linked tail. */
        if (!last) *result = ref;
        else list_cells[last].tail = (uint32_t)ref;
        last = ref;
        s = list_space(s);
        if (*s == ']') break;
        if (*s != ',') return 1;
        s = list_space(s+1);
    }
    return *list_space(s+1) != '\0';
}

static inline void list_output(int64_t ref, unsigned kind) {
    fputc('[', stdout);
    while (ref) {
        int64_t x = list_cells[ref].head;
        if (kind == 1) fputs(x ? "true" : "false", stdout);
        else if (kind == 2) fputs("null", stdout);
        else if (kind == 5) printf("%" PRIu64, (uint64_t)x);
        else printf("%" PRId64, x);
        ref = list_cells[ref].tail;
        if (ref) fputc(',', stdout);
    }
    fputc(']', stdout);
}
