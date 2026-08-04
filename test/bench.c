// A dependency free benchmark driver.
//
//   make bench                    # time the current tree
//   make bench-compare REF=main   # A/B this tree against another revision
//
// Each scenario is timed on its own, so a regression shows up in the workload
// it affects.
//
// test/bench.sh builds this file against older revisions too, so it may only
// use the public API: fzf_parse_pattern, fzf_get_score, fzf_get_positions, the
// slab and the free functions. Older revisions have a different fzf_string_t
// and no fzf_string_init or fzf_make_string. Pattern syntax reaches every
// algorithm (see `pat_exact`).
//
// Corpora come from a fixed seed, so both binaries see identical input.

#include "fzf.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------------ */
/* Timing                                                                    */
/* ------------------------------------------------------------------------ */

#if defined(CLOCK_MONOTONIC)
static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}
#else
static double now_ms(void) {
  return (double)clock() * 1000.0 / (double)CLOCKS_PER_SEC;
}
#endif

/* ------------------------------------------------------------------------ */
/* Corpora                                                                   */
/* ------------------------------------------------------------------------ */

typedef struct {
  char **line;
  size_t n;
  bool ascii;
} corpus_t;

typedef enum { CORPUS_PATHS = 0, CORPUS_LINES, CORPUS_UNICODE } corpus_id;
#define NCORPORA 3

// xorshift32 with a fixed seed, like the rng in test/harness.c.
static uint32_t rng_state = 0x12345678u;
static uint32_t rng(void) {
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 17;
  rng_state ^= rng_state << 5;
  return rng_state;
}

static void *xmalloc(size_t n) {
  void *p = malloc(n);
  if (!p) {
    fprintf(stderr, "bench: out of memory\n");
    exit(2);
  }
  return p;
}

static bool all_ascii(const char *s) {
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (*p >= 0x80) {
      return false;
    }
  }
  return true;
}

static const char *dirs[] = {"lua",    "src",   "test",     "build",  "doc",
                             "plugin", "after", "ftdetect", "colors", "spell"};
static const char *stems[] = {"fzf",     "telescope", "sorter",  "picker",
                              "preview", "finder",    "actions", "utils",
                              "config",  "harness",   "matcher", "algo"};
static const char *exts[] = {".lua", ".c", ".h", ".vim", ".md", ".txt"};

// Covers every UTF-8 sequence length from two to four bytes.
static const char *uwords[] = {"café",   "naïve", "Danço",  "über", "résumé",
                               "日本語", "ÄÖÜ",   "москва", "𝔘𝔫𝔦",  "straße"};

#define NDIRS 10
#define NSTEMS 12
#define NEXTS 6
#define NUWORDS 10

#define PATHS_N 20000
#define LINES_N 2000
#define UNICODE_N 20000

static void gen_paths(corpus_t *c) {
  char buf[128];
  c->n = PATHS_N;
  c->line = (char **)xmalloc(c->n * sizeof(char *));
  for (size_t i = 0; i < c->n; i++) {
    snprintf(buf, sizeof(buf), "%s/%s_%u/%s%s", dirs[rng() % NDIRS],
             stems[rng() % NSTEMS], rng() % 1000, stems[rng() % NSTEMS],
             exts[rng() % NEXTS]);
    c->line[i] = strdup(buf);
  }
  c->ascii = true;
}

// `path:line:col:text` lines, as live_grep produces them. fuzzy_match_v2 is
// O(len * plen), so long lines get their own scenario.
static void gen_lines(corpus_t *c) {
  char buf[512];
  static const char *frags[] = {"return ",        "local function ",
                                "if not ",        "end",
                                "vim.api.",       "nvim_buf_",
                                "opts = opts",    "require('telescope')",
                                "-- TODO: ",      "for i = 1, #x do",
                                "pcall(",         "table.insert(res, ",
                                "string.format(", "self._config",
                                "callback()",     "assert(ok)"};
  c->n = LINES_N;
  c->line = (char **)xmalloc(c->n * sizeof(char *));
  for (size_t i = 0; i < c->n; i++) {
    int off = snprintf(buf, sizeof(buf), "%s/%s%s:%u:%u:", dirs[rng() % NDIRS],
                       stems[rng() % NSTEMS], exts[rng() % NEXTS], rng() % 4000,
                       rng() % 80);
    while (off > 0 && off < 200) {
      off += snprintf(buf + off, sizeof(buf) - (size_t)off, "%s ",
                      frags[rng() % 16]);
    }
    c->line[i] = strdup(buf);
  }
  c->ascii = true;
}

static void gen_unicode(corpus_t *c) {
  char buf[192];
  c->n = UNICODE_N;
  c->line = (char **)xmalloc(c->n * sizeof(char *));
  for (size_t i = 0; i < c->n; i++) {
    // One candidate in three stays pure ASCII.
    if (rng() % 3 == 0) {
      snprintf(buf, sizeof(buf), "%s/%s_%u%s", dirs[rng() % NDIRS],
               stems[rng() % NSTEMS], rng() % 1000, exts[rng() % NEXTS]);
    } else {
      snprintf(buf, sizeof(buf), "%s/%s/%s_%u%s", dirs[rng() % NDIRS],
               uwords[rng() % NUWORDS], uwords[rng() % NUWORDS], rng() % 1000,
               exts[rng() % NEXTS]);
    }
    c->line[i] = strdup(buf);
  }
  c->ascii = false;
}

static corpus_t corpora[NCORPORA];
static bool corpus_ready[NCORPORA];
static const char *corpus_file = NULL;

// One candidate per line, for example `rg --files` output. Replaces every
// generated corpus.
static void load_corpus_file(corpus_t *c) {
  FILE *f = fopen(corpus_file, "r");
  if (!f) {
    fprintf(stderr, "bench: cannot open %s\n", corpus_file);
    exit(2);
  }
  size_t cap = 1024;
  c->line = (char **)xmalloc(cap * sizeof(char *));
  c->n = 0;
  c->ascii = true;
  char buf[4096];
  while (fgets(buf, sizeof(buf), f)) {
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
      buf[--len] = '\0';
    }
    if (len == 0) {
      continue;
    }
    if (c->n == cap) {
      cap *= 2;
      c->line = (char **)realloc(c->line, cap * sizeof(char *));
    }
    if (!all_ascii(buf)) {
      c->ascii = false;
    }
    c->line[c->n++] = strdup(buf);
  }
  fclose(f);
  if (c->n == 0) {
    fprintf(stderr, "bench: %s is empty\n", corpus_file);
    exit(2);
  }
}

static corpus_t *get_corpus(corpus_id id) {
  if (corpus_file) {
    id = CORPUS_PATHS; // one loaded corpus stands in for all three
  }
  if (!corpus_ready[id]) {
    if (corpus_file) {
      load_corpus_file(&corpora[id]);
    } else if (id == CORPUS_PATHS) {
      gen_paths(&corpora[id]);
    } else if (id == CORPUS_LINES) {
      gen_lines(&corpora[id]);
    } else {
      gen_unicode(&corpora[id]);
    }
    corpus_ready[id] = true;
  }
  return &corpora[id];
}

/* ------------------------------------------------------------------------ */
/* Scenarios                                                                 */
/* ------------------------------------------------------------------------ */

static const char *pat_fuzzy[] = {
    "f",   "fz",   "fzf",  "src",  "lua",  "tel",    "srcfzf",    "picker",
    "fnd", "algo", "prev", "conf", "test", "matchr", "telescope", NULL};

// Every term kind except fuzzy: 'exact, ^prefix, suffix$, !inverse and OR.
static const char *pat_exact[] = {
    "'telescope",  "^lua",     ".lua$",   "!test", "fzf !test",
    "'src | ^lua", "^src .c$", "'picker", "!.md$", "config | utils | algo",
    "^lua$",       "\\ ",      NULL};

// Nothing here matches, so the prefilter should reject each candidate before
// the DP runs.
static const char *pat_nomatch[] = {"zzqx",   "^zzz",  "qqq$", "'nothinghere",
                                    "zzz !x", "xyzzy", "qwxz", NULL};

static const char *pat_unicode[] = {"danco", "danço", "café", "naive", "ä",
                                    "日本",  "fzf",   "src",  "lua",   "ÄÖÜ",
                                    "ç",     "über",  NULL};

typedef enum { OP_SCORE = 0, OP_POSITIONS } op_id;

typedef struct {
  const char *name;
  corpus_id corpus;
  const char *const *patterns;
  op_id op;
  bool normalize;
  // False when revisions are expected to differ, so test/bench.sh does not
  // compare checksums.
  bool ascii_comparable;
  const char *what;
} scenario_t;

static const scenario_t scenarios[] = {
    {"paths", CORPUS_PATHS, pat_fuzzy, OP_SCORE, false, true,
     "fuzzy score over 20k ASCII file paths"},
    {"paths-pos", CORPUS_PATHS, pat_fuzzy, OP_POSITIONS, false, true,
     "same, but with positions"},
    {"lines", CORPUS_LINES, pat_fuzzy, OP_SCORE, false, true,
     "fuzzy score over 2k long grep style lines"},
    {"exact", CORPUS_PATHS, pat_exact, OP_SCORE, false, true,
     "exact/prefix/suffix/inverse/or patterns over ASCII paths"},
    {"nomatch", CORPUS_PATHS, pat_nomatch, OP_SCORE, false, true,
     "patterns that match nothing"},
    {"unicode", CORPUS_UNICODE, pat_unicode, OP_SCORE, false, false,
     "fuzzy score over accented and CJK paths"},
    {"unicode-norm", CORPUS_UNICODE, pat_unicode, OP_SCORE, true, false,
     "same with normalize=true"},
};
#define NSCENARIOS (sizeof(scenarios) / sizeof(scenarios[0]))

#define MAX_PATTERNS 32

/* ------------------------------------------------------------------------ */
/* Running                                                                   */
/* ------------------------------------------------------------------------ */

static uint64_t fnv(uint64_t h, uint64_t v) {
  for (int b = 0; b < 8; b++) {
    h ^= (v >> (b * 8)) & 0xff;
    h *= 0x100000001b3ULL;
  }
  return h;
}

static long long sink = 0;

// Separate from run_checksum so the timed loop does not include hashing.
static void run_timed(const scenario_t *s, fzf_pattern_t **pat, size_t np,
                      corpus_t *c, int reps, double *ms, uint64_t *ops) {
  fzf_slab_t *slab = fzf_make_default_slab();
  long long acc = 0;
  double t0 = now_ms();
  for (int r = 0; r < reps; r++) {
    for (size_t p = 0; p < np; p++) {
      for (size_t i = 0; i < c->n; i++) {
        if (s->op == OP_SCORE) {
          acc += fzf_get_score(c->line[i], pat[p], slab);
        } else {
          fzf_position_t *pos = fzf_get_positions(c->line[i], pat[p], slab);
          if (pos) {
            acc += (long long)pos->size;
            fzf_free_positions(pos);
          }
        }
      }
    }
  }
  *ms = now_ms() - t0;
  *ops = (uint64_t)reps * (uint64_t)np * (uint64_t)c->n;
  sink += acc;
  fzf_free_slab(slab);
}

static uint64_t run_checksum(const scenario_t *s, fzf_pattern_t **pat,
                             size_t np, corpus_t *c) {
  fzf_slab_t *slab = fzf_make_default_slab();
  uint64_t h = 0xcbf29ce484222325ULL;
  for (size_t p = 0; p < np; p++) {
    for (size_t i = 0; i < c->n; i++) {
      h = fnv(h, (uint64_t)(int64_t)fzf_get_score(c->line[i], pat[p], slab));
      if (s->op == OP_POSITIONS) {
        fzf_position_t *pos = fzf_get_positions(c->line[i], pat[p], slab);
        if (!pos) {
          h = fnv(h, 0xffffffffULL);
        } else {
          h = fnv(h, (uint64_t)pos->size);
          for (size_t k = 0; k < pos->size; k++) {
            h = fnv(h, (uint64_t)pos->data[k]);
          }
          fzf_free_positions(pos);
        }
      }
    }
  }
  fzf_free_slab(slab);
  return h;
}

// Builds the corpus and patterns, then exits. test/bench.sh subtracts this
// run's callgrind count, because callgrind cannot exclude setup like the timer.
static bool setup_only = false;

static void run(const scenario_t *s, int reps, bool checksum, bool csv) {
  corpus_t *c = get_corpus(s->corpus);

  char buf[128];
  fzf_pattern_t *pat[MAX_PATTERNS];
  size_t np = 0;
  for (; s->patterns[np]; np++) {
    snprintf(buf, sizeof(buf), "%s", s->patterns[np]);
    pat[np] = fzf_parse_pattern(CaseSmart, s->normalize, buf, true);
  }

  if (setup_only) {
    for (size_t p = 0; p < np; p++) {
      fzf_free_pattern(pat[p]);
    }
    return;
  }

  if (checksum) {
    uint64_t h = run_checksum(s, pat, np, c);
    // The last field tells test/bench.sh whether to compare checksums. It
    // checks the corpus too, because --corpus may load non-ASCII input.
    printf("%s,%llu,%016llx,%d\n", s->name, (unsigned long long)(np * c->n),
           (unsigned long long)h, s->ascii_comparable && c->ascii ? 1 : 0);
  } else {
    double ms;
    uint64_t ops;
    run_timed(s, pat, np, c, reps, &ms, &ops);
    if (csv) {
      printf("%s,%llu,%.3f\n", s->name, (unsigned long long)ops, ms);
    } else {
      printf("%-14s %10llu ops %10.2f ms %9.1f ns/op\n", s->name,
             (unsigned long long)ops, ms, ops ? ms * 1e6 / (double)ops : 0.0);
    }
  }
  fflush(stdout);

  for (size_t p = 0; p < np; p++) {
    fzf_free_pattern(pat[p]);
  }
}

static void usage(void) {
  printf("usage: bench [options]\n"
         "  --list             describe the scenarios and exit\n"
         "  --scenario NAME    run only this one (repeatable)\n"
         "  --reps N           passes over the corpus per scenario "
         "(default 1)\n"
         "  --checksum         hash results instead of timing them\n"
         "  --setup-only       build the corpus and patterns, match nothing\n"
         "  --csv              machine readable output\n"
         "  --corpus FILE      one candidate per line, replaces the "
         "generated corpora\n");
}

int main(int argc, char **argv) {
  int reps = 1;
  bool checksum = false, csv = false;
  const char *only[NSCENARIOS];
  size_t nonly = 0;

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--checksum") == 0) {
      checksum = true;
    } else if (strcmp(a, "--csv") == 0) {
      csv = true;
    } else if (strcmp(a, "--setup-only") == 0) {
      setup_only = true;
    } else if (strcmp(a, "--list") == 0) {
      for (size_t s = 0; s < NSCENARIOS; s++) {
        printf("%-14s %-10s %s\n", scenarios[s].name,
               scenarios[s].ascii_comparable ? "comparable" : "differs",
               scenarios[s].what);
      }
      return 0;
    } else if (strcmp(a, "--reps") == 0 && i + 1 < argc) {
      reps = atoi(argv[++i]);
    } else if (strcmp(a, "--corpus") == 0 && i + 1 < argc) {
      corpus_file = argv[++i];
    } else if (strcmp(a, "--scenario") == 0 && i + 1 < argc) {
      if (nonly == NSCENARIOS) {
        fprintf(stderr, "bench: too many --scenario\n");
        return 2;
      }
      only[nonly++] = argv[++i];
    } else {
      usage();
      return 2;
    }
  }

  if (reps < 1) {
    fprintf(stderr, "bench: --reps must be positive\n");
    return 2;
  }

  for (size_t k = 0; k < nonly; k++) {
    bool known = false;
    for (size_t s = 0; s < NSCENARIOS; s++) {
      if (strcmp(only[k], scenarios[s].name) == 0) {
        known = true;
      }
    }
    if (!known) {
      fprintf(stderr, "bench: no such scenario: %s (try --list)\n", only[k]);
      return 2;
    }
  }

  for (size_t s = 0; s < NSCENARIOS; s++) {
    if (nonly > 0) {
      bool want = false;
      for (size_t k = 0; k < nonly; k++) {
        if (strcmp(only[k], scenarios[s].name) == 0) {
          want = true;
        }
      }
      if (!want) {
        continue;
      }
    }
    run(&scenarios[s], reps, checksum, csv);
  }

  // Uses `sink` so the compiler cannot drop the timed calls.
  if (sink == 0x7fffffffffffffffLL) {
    fprintf(stderr, "unreachable %lld\n", sink);
  }
  return 0;
}
