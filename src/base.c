#include "cc98.h"

/* =========================================================================
 * Arena Bump Allocator (fast, leak-free single-process compiler lifetime)
 * ========================================================================= */
typedef struct ArenaChunk ArenaChunk;
struct ArenaChunk {
  ArenaChunk *next;
  size_t used;
  size_t cap;
  uint8_t *buf;
};

static ArenaChunk *g_arena_head = NULL;

void *arena_alloc(size_t sz) {
  size_t aligned = (sz + 7u) & ~(size_t)7u;
  if (aligned == 0) aligned = 8;
  if (!g_arena_head || g_arena_head->used + aligned > g_arena_head->cap) {
    size_t chunk_cap = aligned > (1u << 20) ? (aligned + 4096u) : (1u << 20);
    ArenaChunk *c = (ArenaChunk *)malloc(sizeof(ArenaChunk));
    if (!c) {
      fprintf(stderr, "cc98: out of memory\n");
      exit(1);
    }
    c->buf = (uint8_t *)calloc(1, chunk_cap);
    if (!c->buf) {
      fprintf(stderr, "cc98: out of memory\n");
      exit(1);
    }
    c->used = 0;
    c->cap = chunk_cap;
    c->next = g_arena_head;
    g_arena_head = c;
  }
  void *p = g_arena_head->buf + g_arena_head->used;
  g_arena_head->used += aligned;
  return p;
}

void *arena_realloc(void *old_ptr, size_t old_sz, size_t new_sz) {
  if (new_sz <= old_sz) return old_ptr;
  void *np = arena_alloc(new_sz);
  if (old_ptr && old_sz > 0) memcpy(np, old_ptr, old_sz);
  return np;
}

char *arena_strndup(const char *s, size_t n) {
  char *r = (char *)arena_alloc(n + 1);
  if (n > 0) memcpy(r, s, n);
  r[n] = '\0';
  return r;
}

char *arena_strdup(const char *s) {
  if (!s) return NULL;
  return arena_strndup(s, strlen(s));
}

char *arena_fmt(const char *fmt, ...) {
  char small[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(small, sizeof(small), fmt, ap);
  va_end(ap);
  if (n < 0) return arena_strdup("");
  if ((size_t)n < sizeof(small)) return arena_strndup(small, (size_t)n);
  char *big = (char *)arena_alloc((size_t)n + 1);
  va_start(ap, fmt);
  vsnprintf(big, (size_t)n + 1, fmt, ap);
  va_end(ap);
  return big;
}

/* =========================================================================
 * String Interning & Deterministic FNV-1a Hash Map
 * ========================================================================= */
static uint64_t fnv1a_bytes(const char *s, size_t len) {
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; ++i) {
    h ^= (uint64_t)(unsigned char)s[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static uint64_t fnv1a_str(const char *s) {
  uint64_t h = 14695981039346656037ULL;
  while (*s) {
    h ^= (uint64_t)(unsigned char)(*s++);
    h *= 1099511628211ULL;
  }
  return h;
}

#define TOMBSTONE_KEY ((const char *)(uintptr_t)1)

void strmap_init(StrMap *m) {
  m->entries = NULL;
  m->cap = 0;
  m->count = 0;
  m->used = 0;
}

static void strmap_grow(StrMap *m) {
  int new_cap = m->cap == 0 ? 32 : m->cap * 2;
  StrMapEntry *ne = (StrMapEntry *)arena_alloc((size_t)new_cap * sizeof(StrMapEntry));
  uint64_t mask = (uint64_t)(new_cap - 1);
  for (int i = 0; i < m->cap; ++i) {
    const char *k = m->entries[i].key;
    if (!k || k == TOMBSTONE_KEY) continue;
    uint64_t h = m->entries[i].hash;
    uint64_t idx = h & mask;
    while (ne[idx].key != NULL) idx = (idx + 1) & mask;
    ne[idx].key = k;
    ne[idx].val = m->entries[i].val;
    ne[idx].hash = h;
  }
  m->entries = ne;
  m->cap = new_cap;
  m->used = m->count;
}

static bool strmap_key_eq(const StrMapEntry *e, uint64_t h, const char *key) {
  const char *k = e->key;
  if (k == key) return true;
  if (e->hash != h || k[0] != key[0]) return false;
  return k[0] == '\0' || strcmp(k + 1, key + 1) == 0;
}

void *strmap_get(const StrMap *m, const char *key) {
  if (!m || m->count == 0 || !key) return NULL;
  uint64_t mask = (uint64_t)(m->cap - 1);
  uint64_t h = fnv1a_str(key);
  uint64_t idx = h & mask;
  while (m->entries[idx].key != NULL) {
    const char *k = m->entries[idx].key;
    if (k != TOMBSTONE_KEY && strmap_key_eq(&m->entries[idx], h, key)) return m->entries[idx].val;
    idx = (idx + 1) & mask;
  }
  return NULL;
}

bool strmap_has(const StrMap *m, const char *key) {
  if (!m || m->count == 0 || !key) return false;
  uint64_t mask = (uint64_t)(m->cap - 1);
  uint64_t h = fnv1a_str(key);
  uint64_t idx = h & mask;
  while (m->entries[idx].key != NULL) {
    const char *k = m->entries[idx].key;
    if (k != TOMBSTONE_KEY && strmap_key_eq(&m->entries[idx], h, key)) return true;
    idx = (idx + 1) & mask;
  }
  return false;
}

void strmap_put(StrMap *m, const char *key, void *val) {
  if (m->used * 10 >= m->cap * 7) strmap_grow(m);
  uint64_t mask = (uint64_t)(m->cap - 1);
  uint64_t h = fnv1a_str(key);
  uint64_t idx = h & mask;
  int first_tomb = -1;
  while (m->entries[idx].key != NULL) {
    const char *k = m->entries[idx].key;
    if (k == TOMBSTONE_KEY) {
      if (first_tomb < 0) first_tomb = (int)idx;
    } else if (strmap_key_eq(&m->entries[idx], h, key)) {
      m->entries[idx].val = val;
      return;
    }
    idx = (idx + 1) & mask;
  }
  if (first_tomb >= 0) {
    m->entries[first_tomb].key = key;
    m->entries[first_tomb].val = val;
    m->entries[first_tomb].hash = h;
  } else {
    m->entries[idx].key = key;
    m->entries[idx].val = val;
    m->entries[idx].hash = h;
    m->used++;
  }
  m->count++;
}

void strmap_del(StrMap *m, const char *key) {
  if (!m || m->count == 0 || !key) return;
  uint64_t mask = (uint64_t)(m->cap - 1);
  uint64_t h = fnv1a_str(key);
  uint64_t idx = h & mask;
  while (m->entries[idx].key != NULL) {
    const char *k = m->entries[idx].key;
    if (k != TOMBSTONE_KEY && strmap_key_eq(&m->entries[idx], h, key)) {
      m->entries[idx].key = TOMBSTONE_KEY;
      m->entries[idx].val = NULL;
      m->count--;
      return;
    }
    idx = (idx + 1) & mask;
  }
}

/* Dedicated length-aware intern table */
static const char **g_intern_tab = NULL;
static int g_intern_cap = 0;
static int g_intern_cnt = 0;

const char *str_intern_len(const char *s, size_t len) {
  if (g_intern_cnt * 10 >= g_intern_cap * 7) {
    int nc = g_intern_cap == 0 ? 1024 : g_intern_cap * 2;
    const char **nt = (const char **)arena_alloc((size_t)nc * sizeof(const char *));
    for (int i = 0; i < g_intern_cap; ++i) {
      if (!g_intern_tab[i]) continue;
      uint64_t idx = fnv1a_str(g_intern_tab[i]) & (uint64_t)(nc - 1);
      while (nt[idx]) idx = (idx + 1) & (uint64_t)(nc - 1);
      nt[idx] = g_intern_tab[i];
    }
    g_intern_tab = nt;
    g_intern_cap = nc;
  }
  uint64_t mask = (uint64_t)(g_intern_cap - 1);
  uint64_t idx = fnv1a_bytes(s, len) & mask;
  while (g_intern_tab[idx]) {
    const char *e = g_intern_tab[idx];
    if (strncmp(e, s, len) == 0 && e[len] == '\0') return e;
    idx = (idx + 1) & mask;
  }
  char *copy = arena_strndup(s, len);
  g_intern_tab[idx] = copy;
  g_intern_cnt++;
  return copy;
}

const char *str_intern(const char *s) {
  if (!s) return NULL;
  return str_intern_len(s, strlen(s));
}

/* =========================================================================
 * Growable StrBuf, PtrVec, IntVec & File I/O
 * ========================================================================= */
void sb_init(StrBuf *sb) {
  sb->cap = 256;
  sb->len = 0;
  sb->data = (char *)malloc(sb->cap);
  sb->data[0] = '\0';
}

void sb_free(StrBuf *sb) {
  free(sb->data);
  sb->data = NULL;
  sb->len = 0;
  sb->cap = 0;
}

void sb_clear(StrBuf *sb) {
  sb->len = 0;
  if (sb->data) sb->data[0] = '\0';
}

static void sb_reserve(StrBuf *sb, size_t extra) {
  if (sb->len + extra + 1 <= sb->cap) return;
  size_t nc = sb->cap ? sb->cap * 2 : 256;
  while (nc < sb->len + extra + 1) nc *= 2;
  sb->data = (char *)realloc(sb->data, nc);
  sb->cap = nc;
}

void sb_putc(StrBuf *sb, char c) {
  sb_reserve(sb, 1);
  sb->data[sb->len++] = c;
  sb->data[sb->len] = '\0';
}

void sb_append(StrBuf *sb, const char *s, size_t n) {
  if (n == 0) return;
  sb_reserve(sb, n);
  memcpy(sb->data + sb->len, s, n);
  sb->len += n;
  sb->data[sb->len] = '\0';
}

void sb_puts(StrBuf *sb, const char *s) {
  if (!s) return;
  sb_append(sb, s, strlen(s));
}

void sb_printf(StrBuf *sb, const char *fmt, ...) {
  char small[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(small, sizeof(small), fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  if ((size_t)n < sizeof(small)) {
    sb_append(sb, small, (size_t)n);
    return;
  }
  sb_reserve(sb, (size_t)n);
  va_start(ap, fmt);
  vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap);
  va_end(ap);
  sb->len += (size_t)n;
}

char *sb_cstr(StrBuf *sb) { return sb->data; }

void pvec_push(PtrVec *v, void *item) {
  if (v->len >= v->cap) {
    int nc = v->cap == 0 ? 8 : v->cap * 2;
    v->items = (void **)arena_realloc(v->items, (size_t)v->cap * sizeof(void *),
                                      (size_t)nc * sizeof(void *));
    v->cap = nc;
  }
  v->items[v->len++] = item;
}

void ivec_push(IntVec *v, int64_t val) {
  if (v->len >= v->cap) {
    int nc = v->cap == 0 ? 8 : v->cap * 2;
    v->items = (int64_t *)arena_realloc(v->items, (size_t)v->cap * sizeof(int64_t),
                                        (size_t)nc * sizeof(int64_t));
    v->cap = nc;
  }
  v->items[v->len++] = val;
}

char *read_entire_file(const char *path, size_t *out_len) {
  FILE *fp = (strcmp(path, "-") == 0) ? stdin : fopen(path, "rb");
  if (!fp) return NULL;
  StrBuf sb;
  sb_init(&sb);
  char tmp[4096];
  for (;;) {
    size_t n = fread(tmp, 1, sizeof(tmp), fp);
    if (n > 0) sb_append(&sb, tmp, n);
    if (n < sizeof(tmp)) break;
  }
  if (fp != stdin) fclose(fp);
  char *res = arena_strndup(sb.data, sb.len);
  if (out_len) *out_len = sb.len;
  sb_free(&sb);
  return res;
}

void json_escape_append(StrBuf *sb, const char *s) {
  if (!s) return;
  for (size_t i = 0; s[i]; ++i) {
    unsigned char c = (unsigned char)s[i];
    switch (c) {
      case '"': sb_puts(sb, "\\\""); break;
      case '\\': sb_puts(sb, "\\\\"); break;
      case '\n': sb_puts(sb, "\\n"); break;
      case '\r': sb_puts(sb, "\\r"); break;
      case '\t': sb_puts(sb, "\\t"); break;
      default:
        if (c < 0x20) sb_printf(sb, "\\u%04x", (unsigned int)c);
        else sb_putc(sb, (char)c);
        break;
    }
  }
}

void diag_error_at(const char *file, int line, const char *fmt, ...) {
  fprintf(stderr, "%s:%d: error: ", file ? file : "<input>", line);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fprintf(stderr, "\n");
  exit(1);
}

void diag_error_tok(const Token *tok, const char *fmt, ...) {
  if (tok) fprintf(stderr, "%s:%d: error: ", tok->file ? tok->file : "<input>", tok->line);
  else fprintf(stderr, "error: ");
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fprintf(stderr, "\n");
  exit(1);
}

static int env_int_or(const char *name, int def_val) {
  const char *s = getenv(name);
  if (!s || !*s) return def_val;
  return (int)strtol(s, NULL, 10);
}

const TuneConfig *get_tune_config(void) {
  static TuneConfig cfg;
  static bool inited = false;
  if (!inited) {
    cfg.inline_o2 = env_int_or("CC98_TUNE_INLINE_O2", CC98_DEF_INLINE_O2);
    cfg.inline_o3 = env_int_or("CC98_TUNE_INLINE_O3", CC98_DEF_INLINE_O3);
    cfg.inline_budget = env_int_or("CC98_TUNE_INLINE_BUDGET", CC98_DEF_INLINE_BUDGET);
    cfg.ifconv_max = env_int_or("CC98_TUNE_IFCONV_MAX", CC98_DEF_IFCONV_MAX);
    cfg.loop_shift = env_int_or("CC98_TUNE_LOOP_SHIFT", CC98_DEF_LOOP_SHIFT);
    cfg.call_mult = env_int_or("CC98_TUNE_CALL_MULT", CC98_DEF_CALL_MULT);
    cfg.score_mode = env_int_or("CC98_TUNE_SCORE_MODE", CC98_DEF_SCORE_MODE);
    cfg.tre_o2 = env_int_or("CC98_TUNE_TRE_O2", CC98_DEF_TRE_O2);
    cfg.early_sccp = env_int_or("CC98_TUNE_EARLY_SCCP", CC98_DEF_EARLY_SCCP);
    cfg.post_gvn = env_int_or("CC98_TUNE_POST_GVN", CC98_DEF_POST_GVN);
    inited = true;
  }
  return &cfg;
}
