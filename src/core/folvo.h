#ifndef FOLVO_H
#define FOLVO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fv_doc fv_doc;
typedef struct fv_tile_buf fv_tile_buf;

typedef enum fv_status {
    FV_OK = 0,
    FV_ERR_IO = -1,
    FV_ERR_PASSWORD = -2,
    FV_ERR_FORMAT = -3,
    FV_ERR_RANGE = -4,
    FV_ERR_UNSUPPORTED = -5,
    FV_ERR_OCR = -6,
    FV_ERR_MEMORY = -7,
    FV_ERR_CANCELLED = -8,
    FV_ERR_INTERNAL = -9,
} fv_status;

typedef enum fv_perm_flags {
    FV_PERM_PRINT    = 1 << 0,
    FV_PERM_MODIFY   = 1 << 1,
    FV_PERM_COPY     = 1 << 2,
    FV_PERM_ANNOTATE = 1 << 3,
    FV_PERM_FORM     = 1 << 4,
    FV_PERM_ASSEMBLE = 1 << 5,
} fv_perm_flags;

typedef struct fv_point {
    float x, y;
} fv_point;

typedef struct fv_rect {
    float x0, y0, x1, y1;
} fv_rect;

typedef struct fv_quad {
    float ulx, uly;
    float urx, ury;
    float llx, lly;
    float lrx, lry;
} fv_quad;

typedef struct fv_doc_info {
    char path[1024];
    int page_count;
    uint64_t file_size;
    int pdf_version;           /* e.g. 17 for PDF 1.7 */
    bool is_pdf;
    bool is_encrypted;
    bool needs_password;
    bool is_copy_restricted;   /* true if P flag disallows copy (still extractable!) */
    bool is_dirty;             /* true if unsaved edits/annotations exist */
    unsigned int permissions;  /* bitmask of fv_perm_flags */
    double open_ms;
    char title[512];
    char author[256];
    char subject[512];
    char keywords[512];
    char creator[256];
    char producer[256];
} fv_doc_info;

typedef struct fv_page_geom {
    float width;
    float height;
    int rotation;              /* degrees: 0, 90, 180, 270 */
    bool known;
} fv_page_geom;

typedef struct fv_outline_item {
    char *title;
    int page_index;            /* -1 if none */
    float dest_y;
    struct fv_outline_item *children;
    int child_count;
} fv_outline_item;

typedef struct fv_link {
    fv_rect rect;
    bool is_external;
    int dest_page;
    float dest_y;
    char *uri;
} fv_link;

typedef enum fv_annot_type {
    FV_ANNOT_HIGHLIGHT = 0,
    FV_ANNOT_UNDERLINE,
    FV_ANNOT_STRIKEOUT,
    FV_ANNOT_NOTE,
    FV_ANNOT_FREETEXT,
    FV_ANNOT_INK,
    FV_ANNOT_REDACT,
    FV_ANNOT_OTHER,
} fv_annot_type;

typedef struct fv_annot_info {
    int index;
    fv_annot_type type;
    fv_rect rect;
    float color[3];            /* RGB 0..1 */
    float opacity;
    float border_width;
    char *contents;
    char *author;
    char *subject;
} fv_annot_info;

typedef struct fv_search_hit {
    int page;
    fv_rect rect;              /* bounding box of match */
    fv_quad *quads;
    int quad_count;
} fv_search_hit;

typedef struct fv_search_results {
    fv_search_hit *hits;
    int count;
    int capacity;
    bool complete;
    bool used_index;
    double elapsed_ms;
} fv_search_results;

typedef struct fv_perf_stats {
    double open_ms;
    int pages_total;
    int geom_scanned;
    size_t tile_cache_bytes;
    size_t tile_cache_budget;
    uint64_t tile_cache_hits;
    uint64_t tile_cache_misses;
    int dlist_cache_count;
    int dlist_cache_cap;
    int stext_cache_count;
    int stext_cache_cap;
    int queue_depth;
    int worker_count;
    double last_tile_ms;
    double avg_tile_ms;
    uint64_t total_tiles_rendered;
    bool index_ready;
    int index_pages_done;
    uint64_t rss_bytes;
} fv_perf_stats;

typedef void (*fv_tile_ready_cb)(fv_doc *doc, int page, void *user_data);
typedef void (*fv_search_cb)(fv_doc *doc, const fv_search_hit *hit, bool done, int scanned_pages, void *user_data);

typedef enum fv_hw_tier {
    FV_TIER_MINIMUM  = 0, /* 2 cores, 4 GiB RAM, 128 MiB budget / 32 MiB store, 1 worker */
    FV_TIER_EVERYDAY = 1, /* 4 cores, 8 GiB RAM, 256 MiB budget / 64 MiB store, 2 workers */
    FV_TIER_DESKTOP  = 2, /* 6+ cores, 16 GiB RAM, 512 MiB budget / 128 MiB store, auto workers */
} fv_hw_tier;

typedef struct fv_config {
    int tile_size;             /* default 512 */
    size_t tile_cache_bytes;   /* default 256 MiB */
    int dlist_cache_pages;     /* default 64 */
    int stext_cache_pages;     /* default 48 */
    size_t mupdf_store_bytes;  /* default 128 MiB */
    int worker_threads;        /* 0 = auto */
    bool enable_bg_index;      /* lazy full-text trigram index */
    bool skip_initial_probe;   /* true = zero eager page probing on open (instant jump to page 9,000!) */
    fv_tile_ready_cb on_tile_ready;
    void *on_tile_ready_ud;
} fv_config;

fv_config fv_default_config(void);
fv_config fv_config_for_tier(fv_hw_tier tier);

/* ── Lifecycle & Document Info ─────────────────────────────────── */
fv_status fv_open(const char *path, const char *password, const fv_config *cfg, fv_doc **out_doc);
void      fv_close(fv_doc *doc);
const char *fv_last_error(const fv_doc *doc);
const char *fv_status_str(fv_status st);

fv_status fv_get_info(fv_doc *doc, fv_doc_info *out);
int       fv_page_count(fv_doc *doc);
fv_status fv_page_geom_get(fv_doc *doc, int page, fv_page_geom *out);
void      fv_scan_all_geoms(fv_doc *doc);

fv_status fv_get_outline(fv_doc *doc, fv_outline_item **out_items, int *out_count);
void      fv_free_outline(fv_outline_item *items, int count);

fv_status fv_get_links(fv_doc *doc, int page, fv_link **out_links, int *out_count);
void      fv_free_links(fv_link *links, int count);

void      fv_get_perf_stats(fv_doc *doc, fv_perf_stats *out);
uint64_t  fv_process_rss_bytes(void);

/* ── Rendering & Tile Cache ────────────────────────────────────── */
/* Refcounted immutable RGBA8888 (unpremultiplied) tile buffer. */
int            fv_tile_width(const fv_tile_buf *t);
int            fv_tile_height(const fv_tile_buf *t);
int            fv_tile_stride(const fv_tile_buf *t);
const uint8_t *fv_tile_pixels(const fv_tile_buf *t);
uint64_t       fv_tile_created_ns(const fv_tile_buf *t);
void           fv_tile_unref(fv_tile_buf *t);

/* Bump view generation so stale queued tiles are skipped immediately. */
uint64_t fv_render_begin_frame(fv_doc *doc);
void     fv_render_set_nav_mode(fv_doc *doc, bool navigating);
void     fv_render_get_worker_caps(const fv_doc *doc, int *out_max, int *out_nav, int *out_cur);
typedef struct fv_render_perf_counters {
    uint64_t useful_cpu_us;        /* CLOCK_THREAD_CPUTIME_ID for committed active/adjacent jobs */
    uint64_t stale_cached_cpu_us;  /* CLOCK_THREAD_CPUTIME_ID for older-gen jobs kept in cache */
    uint64_t wasted_cpu_us;        /* CLOCK_THREAD_CPUTIME_ID for truly discarded jobs */
    uint64_t jobs_rendered;
    uint64_t jobs_stale_cached;
    uint64_t jobs_discarded;
    uint64_t jobs_skipped_stale;
    uint64_t jobs_dedup_pending;
    uint64_t jobs_dedup_inflight;
} fv_render_perf_counters;

void     fv_render_get_efficiency_stats(const fv_doc *doc, uint64_t *out_useful_us,
                                        uint64_t *out_wasted_us, uint64_t *out_skipped_stale);
void     fv_render_get_perf_counters(const fv_doc *doc, fv_render_perf_counters *out);

typedef struct fv_tile_audit_stats {
    uint64_t rendered_total_count;
    uint64_t rendered_total_cpu_us;
    uint64_t fetched_count;
    uint64_t fetched_cpu_us;
    uint64_t never_fetched_cached_count;
    uint64_t never_fetched_cached_cpu_us;
    uint64_t never_fetched_evicted_count;
    uint64_t never_fetched_evicted_cpu_us;
} fv_tile_audit_stats;

void     fv_render_get_tile_audit_stats(const fv_doc *doc, fv_tile_audit_stats *out);

/* Queue background tile render. Returns cached tile immediately if hit (caller must unref). */
fv_tile_buf *fv_tile_get_or_queue(fv_doc *doc, int page, float scale, int rotation,
                                  int tile_x, int tile_y, int priority, uint64_t view_gen);

/* Low-res full-page preview (scale computed from target_width). */
fv_tile_buf *fv_preview_get_or_queue(fv_doc *doc, int page, int target_width, int rotation,
                                     uint64_t view_gen);

/* Synchronous full-page or cropped-region render (for CLI, OCR, printing, tests). */
fv_status fv_render_page_sync(fv_doc *doc, int page, float scale, int rotation, fv_tile_buf **out);
fv_status fv_render_region_sync(fv_doc *doc, int page, fv_rect clip, float scale, int rotation, fv_tile_buf **out);

/* Fast in-place dark-mode luminance-preserving inversion for RGBA8888 buffers. */
void fv_invert_rgba_buf(uint8_t *rgba, int width, int height, int stride);

/* Wait until all currently queued render jobs complete. */
void fv_render_wait_idle(fv_doc *doc);

/* Clear cached render artifacts for a single page (after annotation/edit). */
void fv_invalidate_page(fv_doc *doc, int page);
void fv_invalidate_all(fv_doc *doc);

/* ── Text Extraction, Selection & Search ───────────────────────── */
/* Extracts text regardless of advisory PDF copy-restriction flag. Caller frees with free(). */
fv_status fv_extract_page_text(fv_doc *doc, int page, char **out_utf8, size_t *out_len);

/* Selection between two page points (in unrotated page points). */
fv_status fv_select_text(fv_doc *doc, int page, fv_point a, fv_point b,
                         char **out_utf8, fv_quad **out_quads, int *out_quad_count);

/* Copy text inside a rectangle (all chars whose center falls in rect). */
fv_status fv_copy_rect_text(fv_doc *doc, int page, fv_rect r, char **out_utf8);

/* Highlight quads for all matches on one page. */
fv_status fv_search_page(fv_doc *doc, int page, const char *query, bool case_sensitive,
                         fv_search_hit **out_hits, int *out_count);

/* Synchronous search across whole document (uses trigram index if ready!). */
fv_status fv_search_all(fv_doc *doc, const char *query, bool case_sensitive,
                        int max_hits, fv_search_results *out);
void      fv_free_search_results(fv_search_results *res);
void      fv_free_search_hits(fv_search_hit *hits, int count);

/* Asynchronous cancellable streaming search. */
void fv_search_start_async(fv_doc *doc, const char *query, bool case_sensitive,
                           int start_page, int max_hits, fv_search_cb cb, void *ud);
void fv_search_cancel_async(fv_doc *doc);

/* Build full-text trigram index synchronously (CLI/bench) or lazily in background. */
fv_status fv_build_search_index(fv_doc *doc);
void      fv_start_bg_index(fv_doc *doc);

/* ── Lazy Offline OCR Fallback (Tesseract) ─────────────────────── */
bool      fv_ocr_available(void);
fv_status fv_ocr_page(fv_doc *doc, int page, int dpi, const char *lang,
                      char **out_utf8, size_t *out_len);
fv_status fv_ocr_region(fv_doc *doc, int page, fv_rect clip, int dpi, const char *lang,
                        char **out_utf8, size_t *out_len);

/* Smart copy: tries embedded text in rect; if empty/whitespace, runs OCR fallback. */
fv_status fv_smart_copy_rect(fv_doc *doc, int page, fv_rect clip, const char *lang,
                             char **out_utf8, bool *out_used_ocr);

/* ── Annotations (real PDF-spec, saved in file) + Undo/Redo ────── */
fv_status fv_get_annots(fv_doc *doc, int page, fv_annot_info **out, int *out_count);
void      fv_free_annots(fv_annot_info *list, int count);

fv_status fv_annot_add_markup(fv_doc *doc, int page, fv_annot_type type,
                              const fv_quad *quads, int quad_count,
                              const float color[3], const char *contents,
                              int *out_index);
fv_status fv_annot_add_note(fv_doc *doc, int page, fv_point pos,
                            const float color[3], const char *contents,
                            int *out_index);
fv_status fv_annot_add_freetext(fv_doc *doc, int page, fv_rect rect,
                                const char *text, float font_size,
                                const float color[3], int *out_index);
fv_status fv_annot_add_ink(fv_doc *doc, int page,
                           const fv_point *pts, int pt_count,
                           const float color[3], float width,
                           int *out_index);
fv_status fv_annot_set_contents(fv_doc *doc, int page, int annot_index, const char *contents);
fv_status fv_annot_delete(fv_doc *doc, int page, int annot_index);
int       fv_annot_hit_test(fv_doc *doc, int page, fv_point pos);

bool      fv_can_undo(fv_doc *doc);
bool      fv_can_redo(fv_doc *doc);
fv_status fv_undo(fv_doc *doc, int *out_page);
fv_status fv_redo(fv_doc *doc, int *out_page);

/* ── Basic PDF Editing & Saving ────────────────────────────────── */
fv_status fv_edit_rotate_page(fv_doc *doc, int page, int delta_deg);
fv_status fv_edit_delete_page(fv_doc *doc, int page);
fv_status fv_edit_move_page(fv_doc *doc, int from_page, int to_page);
fv_status fv_edit_duplicate_page(fv_doc *doc, int page, int *out_new_page);
fv_status fv_edit_insert_blank(fv_doc *doc, int at_page, float width, float height);
fv_status fv_edit_merge_file(fv_doc *doc, const char *other_path, const char *other_pw, int *out_added);
fv_status fv_edit_extract_range(fv_doc *doc, int from_page, int to_page, const char *out_path);
fv_status fv_edit_set_metadata(fv_doc *doc, const char *title, const char *author,
                               const char *subject, const char *keywords);

/* Redact region and optionally stamp replacement text over it. */
fv_status fv_edit_redact_replace(fv_doc *doc, int page, fv_rect rect,
                                 const char *replacement_text, float font_size);
fv_status fv_edit_flatten_annots(fv_doc *doc);

/* Save incremental (fast O(delta)) or full optimized rewrite (GC + deflate). */
bool      fv_can_save_incremental(fv_doc *doc);
fv_status fv_save_incremental(fv_doc *doc, double *out_ms);
fv_status fv_save_as(fv_doc *doc, const char *out_path, bool optimize, bool strip_encryption, double *out_ms);

/* ── Optional Content Groups (PDF Layers) ──────────────────────── */
typedef struct fv_layer_info {
    int id;                    /* stable document-scoped index 0..count-1 */
    char *name;
    bool enabled;
} fv_layer_info;

typedef struct fv_layer_change {
    int layer_id;
    bool enabled;
} fv_layer_change;

typedef struct fv_layer_config_info {
    int index;
    char *name;
    char *creator;
} fv_layer_config_info;

typedef enum fv_layer_ui_type {
    FV_LAYER_UI_LABEL    = 0,
    FV_LAYER_UI_CHECKBOX = 1,
    FV_LAYER_UI_RADIOBOX = 2,
} fv_layer_ui_type;

typedef struct fv_layer_ui_info {
    int index;
    char *text;
    int depth;
    fv_layer_ui_type type;
    bool selected;
    bool locked;
} fv_layer_ui_info;

int       fv_layer_count(fv_doc *doc);
fv_status fv_get_layers(fv_doc *doc, fv_layer_info **out, int *out_count);
void      fv_free_layers(fv_layer_info *list, int count);
int       fv_layer_find_by_name(fv_doc *doc, const char *name);
fv_status fv_layer_set_enabled(fv_doc *doc, int layer_id, bool enabled, uint64_t *out_rev, uint64_t *out_cfg_hash);
fv_status fv_layer_apply_batch(fv_doc *doc, const fv_layer_change *changes, int count, uint64_t *out_rev, uint64_t *out_cfg_hash);
void      fv_layer_get_state(fv_doc *doc, uint64_t *out_rev, uint64_t *out_cfg_hash);
fv_status fv_get_layer_configs(fv_doc *doc, fv_layer_config_info **out, int *out_count);
void      fv_free_layer_configs(fv_layer_config_info *list, int count);
fv_status fv_layer_select_config(fv_doc *doc, int config_index, uint64_t *out_rev, uint64_t *out_cfg_hash);
fv_status fv_get_layer_ui(fv_doc *doc, fv_layer_ui_info **out, int *out_count);
void      fv_free_layer_ui(fv_layer_ui_info *list, int count);
fv_status fv_layer_toggle_ui(fv_doc *doc, int ui_index, uint64_t *out_rev, uint64_t *out_cfg_hash);
fv_status fv_layer_persist_default(fv_doc *doc);

/* ── Extended Annotation Edit API (Section 7) ──────────────────── */
fv_status fv_annot_set_color(fv_doc *doc, int page, int annot_index, const float color[3]);
fv_status fv_annot_set_opacity(fv_doc *doc, int page, int annot_index, float opacity);
fv_status fv_annot_move_quads(fv_doc *doc, int page, int annot_index, const fv_quad *quads, int quad_count);
fv_status fv_annot_move_rect(fv_doc *doc, int page, int annot_index, fv_rect new_rect);
fv_status fv_render_page_clipped_exact(fv_doc *doc, int page, float scale, int rotation,
                                       int x0, int y0, int x1, int y1,
                                       bool use_display_list, fv_tile_buf **out);

/* ── Headless Async Viewport Session & Scheduler (Sections 4–5) ── */
typedef struct fv_session fv_session;

typedef enum fv_sched_policy {
    FV_SCHED_FIFO      = 0, /* One raster job per queued strip/request */
    FV_SCHED_MERGE_DUE = 1, /* Merge adjacent/overlapping missing strips already due */
} fv_sched_policy;

typedef enum fv_snap_status {
    FV_SNAP_NONE      = 0,
    FV_SNAP_PREVIEW   = 1,
    FV_SNAP_FINAL     = 2,
    FV_SNAP_CANCELLED = 3,
    FV_SNAP_FAILED    = 4,
} fv_snap_status;

typedef struct fv_view_req {
    uint64_t generation;
    int page;
    float scale;
    int rotation;
    int view_x0, view_y0, view_x1, view_y1; /* device-space crop rect */
    int focus_x, focus_y;
    bool allow_preview;
} fv_view_req;

typedef struct fv_snap_tile {
    fv_tile_buf *buf;          /* immutable refcounted lease */
    int dst_x, dst_y;          /* device-space origin */
    int w, h;
    bool is_preview;
} fv_snap_tile;

typedef struct fv_snapshot {
    fv_snap_status status;
    uint64_t generation;
    uint64_t seq;
    int page;
    uint32_t page_rev;
    uint64_t layer_rev;
    uint64_t layer_cfg_hash;
    float scale;
    int view_x0, view_y0, view_x1, view_y1;
    double publish_ms;
    double job_wall_ms;
    double job_cpu_ms;
    int tile_count;
    fv_snap_tile *tiles;
    bool exact_complete;
} fv_snapshot;

typedef struct fv_session_stats {
    uint64_t submits;
    uint64_t jobs_dispatched;
    uint64_t jobs_merged;
    uint64_t jobs_dropped_stale;
    uint64_t snapshots_published;
    uint64_t snapshots_acquired;
    uint64_t snapshots_released;
    uint64_t layer_requests;
    uint64_t layer_applied;
    uint64_t dlist_rebuilds;
    uint64_t dlist_cache_hits;
    double max_submit_ms;
    double max_acquire_ms;
    double last_job_wall_ms;
    double total_job_cpu_ms;
    double wasted_stale_cpu_ms;
} fv_session_stats;

fv_session *fv_session_create(fv_doc *doc, fv_sched_policy policy);
void        fv_session_destroy(fv_session *s);
fv_status   fv_session_submit_view(fv_session *s, const fv_view_req *req);
bool        fv_session_acquire_snapshot(fv_session *s, fv_snapshot *out);
void        fv_session_release_snapshot(fv_session *s, fv_snapshot *snap);
fv_status   fv_session_request_layer(fv_session *s, int layer_id, bool enabled, uint64_t *out_req_seq);
fv_status   fv_session_request_layer_batch(fv_session *s, const fv_layer_change *changes, int count, uint64_t *out_req_seq);
void        fv_session_cancel(fv_session *s);
void        fv_session_wait_idle(fv_session *s);
void        fv_session_get_stats(fv_session *s, fv_session_stats *out);
void        fv_session_reset_stats(fv_session *s);

/* ── Persistent Reading Position (XDG state) ───────────────────── */
bool fv_state_load(const char *pdf_path, int *out_page, float *out_zoom, int *out_rotation, bool *out_dark);
void fv_state_save(const char *pdf_path, int page, float zoom, int rotation, bool dark);

/* Utility: current monotonic time in milliseconds. */
double fv_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* FOLVO_H */
