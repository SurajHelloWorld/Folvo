#ifndef FOLVO_INTERNAL_H
#define FOLVO_INTERNAL_H

#define _POSIX_C_SOURCE 200809L

#include "folvo.h"

#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
#include <pthread.h>
#include <stdatomic.h>

#define FV_TILE_HASH_BUCKETS 4096
#define FV_DLIST_HASH_BUCKETS 256
#define FV_STEXT_HASH_BUCKETS 128

/* ── Tile Buffer (immutable, refcounted) ───────────────────────── */
struct fv_tile_buf {
    _Atomic int refcount;
    int width;
    int height;
    int stride;
    uint8_t *rgba;
    size_t byte_size;
    uint64_t created_ns;
    uint64_t render_cpu_us;
};

fv_tile_buf *fv_tile_buf_alloc(int width, int height);
fv_tile_buf *fv_tile_buf_ref(fv_tile_buf *t);

/* ── Tile Cache Key & Entry ────────────────────────────────────── */
typedef struct fv_tile_key {
    int page;
    int scale_q;             /* round(scale * 1000) */
    int rotation;            /* 0, 90, 180, 270 */
    int tile_x;              /* tile index X (or -1 for full-page preview) */
    int tile_y;              /* tile index Y (or target_width for preview) */
    uint32_t page_rev;       /* bumped on page edit/annot */
    uint64_t layer_cfg_hash; /* effective OCG visibility hash (zero stale layers!) */
} fv_tile_key;

typedef struct fv_tile_entry {
    fv_tile_key key;
    uint64_t hash;
    fv_tile_buf *buf;
    uint64_t render_cpu_us;
    bool fetched_by_ui;
    struct fv_tile_entry *hash_next;
    struct fv_tile_entry *lru_prev;
    struct fv_tile_entry *lru_next;
} fv_tile_entry;

typedef struct fv_tile_cache {
    pthread_mutex_t mu;
    fv_tile_entry *buckets[FV_TILE_HASH_BUCKETS];
    fv_tile_entry *lru_head; /* most recently used */
    fv_tile_entry *lru_tail; /* least recently used */
    size_t used_bytes;
    size_t budget_bytes;
    uint64_t hits;
    uint64_t misses;
    uint64_t put_count;
    uint64_t put_cpu_us;
    uint64_t fetched_count;
    uint64_t fetched_cpu_us;
    uint64_t evicted_unfetched_count;
    uint64_t evicted_unfetched_cpu_us;
} fv_tile_cache;

/* ── Display List Cache (keyed by page + page_rev + layer_cfg_hash) ─ */
typedef struct fv_dlist_entry {
    int page;
    uint32_t page_rev;
    uint64_t layer_cfg_hash;
    fz_display_list *dl;
    fz_rect mediabox;
    struct fv_dlist_entry *hash_next;
    struct fv_dlist_entry *lru_prev;
    struct fv_dlist_entry *lru_next;
} fv_dlist_entry;

typedef struct fv_dlist_cache {
    pthread_mutex_t mu;
    fv_dlist_entry *buckets[FV_DLIST_HASH_BUCKETS];
    fv_dlist_entry *lru_head;
    fv_dlist_entry *lru_tail;
    int count;
    int capacity;
    uint64_t hits;
    uint64_t misses;
} fv_dlist_cache;

/* ── Structured Text Cache ─────────────────────────────────────── */
typedef struct fv_stext_entry {
    int page;
    uint32_t page_rev;
    fz_stext_page *st;
    struct fv_stext_entry *hash_next;
    struct fv_stext_entry *lru_prev;
    struct fv_stext_entry *lru_next;
} fv_stext_entry;

typedef struct fv_stext_cache {
    pthread_mutex_t mu;
    fv_stext_entry *buckets[FV_STEXT_HASH_BUCKETS];
    fv_stext_entry *lru_head;
    fv_stext_entry *lru_tail;
    int count;
    int capacity;
} fv_stext_cache;

/* ── Render Job Queue ──────────────────────────────────────────── */
typedef struct fv_render_job {
    fv_tile_key key;
    float scale;
    int is_preview;
    int preview_target_w;
    int priority;      /* lower value = higher priority */
    uint64_t view_gen;
    uint64_t seq;
} fv_render_job;

typedef struct fv_render_queue {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_cond_t idle_cv;
    fv_render_job *items;
    int count;
    int capacity;
    int active_workers;
    int worker_cap;
    int nav_worker_cap;
    fv_tile_key active_keys[16];
    bool active_valid[16];
    bool shutdown;
    uint64_t next_seq;
} fv_render_queue;

/* ── Inverted Trigram Search Index (fast search on huge PDFs) ──── */
typedef struct fv_page_text_idx {
    char *lower_text;
    size_t len;
    uint32_t page_rev;
} fv_page_text_idx;

typedef struct fv_trigram_bucket {
    uint32_t trigram;
    int *pages;
    int count;
    int cap;
    bool occupied;
} fv_trigram_bucket;

typedef struct fv_search_index {
    pthread_mutex_t mu;
    fv_page_text_idx *pages;
    int page_count;
    fv_trigram_bucket *table;
    size_t table_cap;  /* power of 2 */
    size_t table_used;
    _Atomic int pages_done;
    _Atomic bool ready;
    _Atomic bool stop_flag;
    pthread_t bg_thread;
    bool bg_running;
} fv_search_index;

/* ── Undo / Redo Snapshot Stack (for annotations) ──────────────── */
typedef struct fv_undo_node {
    int page;
    char *snapshot_json; /* serialized page annots before/after OR simple op log */
    /* We store exact MuPDF annotation undo via lightweight in-memory serialized copy */
    unsigned char *pdf_bytes;
    size_t pdf_len;
    bool is_full_annot;
    /* Lightweight per-page undo record */
    int kind;
    int annot_index;
    fv_annot_type annot_type;
    fv_rect rect;
    fv_quad *quads;
    int quad_count;
    fv_point *pts;
    int pt_count;
    float color[3];
    float font_size;
    float stroke_w;
    char *contents;
    char *prev_contents;
} fv_undo_node;

typedef struct fv_undo_stack {
    fv_undo_node *undo_items;
    int undo_count;
    int undo_cap;
    fv_undo_node *redo_items;
    int redo_count;
    int redo_cap;
} fv_undo_stack;

/* ── Main Document Engine Struct ───────────────────────────────── */
struct fv_doc {
    fv_config cfg;
    char path[1024];
    char last_err[512];
    char password[256];
    uint64_t file_size;
    double open_ms;

    /* MuPDF root context with pthread locking */
    pthread_mutex_t fz_locks[FZ_LOCK_MAX];
    fz_locks_context locks_ctx;
    fz_context *ctx;

    /* Document owner lock: strictly serializes fz_document / pdf_document / fz_page */
    pthread_mutex_t doc_mu;
    fz_document *fzdoc;
    pdf_document *pdf; /* NULL if non-PDF format */
    int page_count;
    bool is_encrypted;
    bool needs_password;
    bool is_copy_restricted;
    bool is_dirty;
    unsigned int permissions;

    /* Lazy page geometry + per-page revision counters */
    pthread_mutex_t geom_mu;
    fv_page_geom *geoms;
    _Atomic uint32_t *page_revs;
    _Atomic int geom_scanned;

    /* Optional content (OCG layer) monotonic revision + effective state hash */
    _Atomic uint64_t layer_rev;
    _Atomic uint64_t layer_cfg_hash;
    int layer_count_cached;

    /* Caches */
    fv_tile_cache tiles;
    fv_dlist_cache dlists;
    fv_stext_cache stexts;

    /* Render thread pool */
    fv_render_queue rq;
    pthread_t *workers;
    fz_context **worker_ctxs;
    int worker_count;
    _Atomic uint64_t active_gen;
    _Atomic uint64_t total_tiles_rendered;
    _Atomic uint64_t last_tile_us;
    _Atomic uint64_t total_tile_us;

    /* Async search thread */
    pthread_mutex_t search_mu;
    pthread_t search_thread;
    bool search_running;
    _Atomic uint64_t useful_render_us;
    _Atomic uint64_t stale_cached_cpu_us;
    _Atomic uint64_t wasted_render_us;
    _Atomic uint64_t jobs_rendered;
    _Atomic uint64_t jobs_stale_cached;
    _Atomic uint64_t jobs_discarded;
    _Atomic uint64_t skipped_stale_jobs;
    _Atomic uint64_t jobs_dedup_pending;
    _Atomic uint64_t jobs_dedup_inflight;
    _Atomic uint64_t search_gen;

    /* Background trigram index */
    fv_search_index index;

    /* Annotation undo/redo */
    pthread_mutex_t undo_mu;
    fv_undo_stack undo;
};

/* ── Internal helpers ──────────────────────────────────────────── */
void fv_set_error(fv_doc *doc, const char *fmt, ...);
void fv_locks_init(fv_doc *doc);
void fv_locks_destroy(fv_doc *doc);

uint64_t fv_tile_key_hash(const fv_tile_key *k);
bool     fv_tile_key_eq(const fv_tile_key *a, const fv_tile_key *b);

void fv_tile_cache_init(fv_tile_cache *c, size_t budget_bytes);
void fv_tile_cache_destroy(fv_tile_cache *c);
fv_tile_buf *fv_tile_cache_get(fv_tile_cache *c, const fv_tile_key *k);
void fv_tile_cache_mark_fetched(fv_tile_cache *c, const fv_tile_key *k);
void fv_tile_cache_put(fv_tile_cache *c, const fv_tile_key *k, fv_tile_buf *buf);
void fv_tile_cache_invalidate_page(fv_tile_cache *c, int page);
void fv_tile_cache_clear(fv_tile_cache *c);

void fv_dlist_cache_init(fv_dlist_cache *c, int capacity);
void fv_dlist_cache_destroy(fv_dlist_cache *c, fz_context *ctx);
fz_display_list *fv_dlist_cache_get(fv_dlist_cache *c, fz_context *ctx, int page, uint32_t page_rev, uint64_t layer_cfg_hash, fz_rect *out_box);
void fv_dlist_cache_put(fv_dlist_cache *c, fz_context *ctx, int page, uint32_t page_rev, uint64_t layer_cfg_hash, fz_display_list *dl, fz_rect box);
void fv_dlist_cache_invalidate_page(fv_dlist_cache *c, fz_context *ctx, int page);
void fv_dlist_cache_clear(fv_dlist_cache *c, fz_context *ctx);

void fv_stext_cache_init(fv_stext_cache *c, int capacity);
void fv_stext_cache_destroy(fv_stext_cache *c, fz_context *ctx);
fz_stext_page *fv_stext_cache_get(fv_stext_cache *c, fz_context *ctx, int page, uint32_t page_rev);
void fv_stext_cache_put(fv_stext_cache *c, fz_context *ctx, int page, uint32_t page_rev, fz_stext_page *st);
void fv_stext_cache_invalidate_page(fv_stext_cache *c, fz_context *ctx, int page);
void fv_stext_cache_clear(fv_stext_cache *c, fz_context *ctx);

/* Compute effective OCG hash while holding doc->doc_mu. */
uint64_t fv_layers_compute_hash_locked(fv_doc *doc);

/* Obtain a kept display list for a page + layer configuration (cache hit or build under doc_mu). */
fz_display_list *fv_acquire_dlist(fv_doc *doc, fz_context *tctx, int page, uint32_t rev,
                                  uint64_t layer_cfg_hash, fz_rect *out_box, bool *out_rebuilt);

/* Obtain a kept stext page for a page (caller must call fz_drop_stext_page under doc->ctx). */
fz_stext_page *fv_acquire_stext(fv_doc *doc, int page);

void fv_render_pool_start(fv_doc *doc);
void fv_render_pool_stop(fv_doc *doc);

void fv_index_init(fv_search_index *idx);
void fv_index_destroy(fv_search_index *idx);
void fv_index_invalidate_page(fv_search_index *idx, int page);
void fv_index_reset(fv_search_index *idx);
bool fv_index_lookup_candidates(fv_search_index *idx, const char *lower_query, int **out_pages, int *out_count);

void fv_undo_init(fv_undo_stack *u);
void fv_undo_destroy(fv_undo_stack *u);
void fv_undo_clear(fv_undo_stack *u);

void fv_resize_page_arrays(fv_doc *doc, int new_count);

#endif /* FOLVO_INTERNAL_H */
