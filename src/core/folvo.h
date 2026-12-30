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

typedef struct fv_config {
    int tile_size;             /* default 512 */
    size_t tile_cache_bytes;   /* default 256 MiB */
    int dlist_cache_pages;     /* default 64 */
    int stext_cache_pages;     /* default 48 */
    size_t mupdf_store_bytes;  /* default 128 MiB */
    int worker_threads;        /* 0 = auto */
    bool enable_bg_index;      /* lazy full-text trigram index */
    fv_tile_ready_cb on_tile_ready;
    void *on_tile_ready_ud;
} fv_config;

fv_config fv_default_config(void);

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
void           fv_tile_unref(fv_tile_buf *t);

/* Bump view generation so stale queued tiles are skipped immediately. */
uint64_t fv_render_begin_frame(fv_doc *doc);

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

/* ── Persistent Reading Position (XDG state) ───────────────────── */
bool fv_state_load(const char *pdf_path, int *out_page, float *out_zoom, int *out_rotation, bool *out_dark);
void fv_state_save(const char *pdf_path, int page, float zoom, int rotation, bool dark);

/* Utility: current monotonic time in milliseconds. */
double fv_now_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* FOLVO_H */
