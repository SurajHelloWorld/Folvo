#include "folvo.h"

#include <gtk/gtk.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_GAP 14.0
#define PAGE_PAD 24.0
#define MAX_HISTORY 64

typedef enum ui_tool {
    TOOL_SELECT = 0,
    TOOL_OCR_COPY,
    TOOL_HIGHLIGHT,
    TOOL_UNDERLINE,
    TOOL_NOTE,
    TOOL_FREETEXT,
    TOOL_INK,
    TOOL_REDACT,
} ui_tool;

typedef struct app_state {
    GtkApplication *app;
    GtkWidget *window;
    GtkWidget *paned;
    GtkWidget *sidebar;
    GtkWidget *outline_list;
    GtkWidget *annot_list;
    GtkWidget *layer_list;
    GtkWidget *scroll;
    GtkWidget *canvas;
    GtkWidget *vscrollbar;
    GtkWidget *hscrollbar;
    GtkAdjustment *vadj;
    GtkAdjustment *hadj;
    GtkWidget *find_bar;
    GtkWidget *find_entry;
    GtkWidget *find_label;
    GtkWidget *page_entry;
    GtkWidget *page_total_label;
    GtkWidget *zoom_label;
    GtkWidget *status_label;
    GtkWidget *perf_label;
    GtkWidget *dark_btn;
    GtkWidget *sidebar_btn;
    GtkWidget *tool_btns[8];

    fv_doc *doc;
    fv_config cfg;
    char current_path[1024];

    /* Layout (unzoomed + scaled page offsets) */
    double *page_y;
    double *page_h;
    double *page_w;
    double total_h;
    double max_w;
    int layout_count;

    /* View state */
    float zoom;
    int rotation;
    bool dark_mode;
    bool show_perf;
    int current_page;
    ui_tool tool;
    uint64_t view_gen;
    int tile_size;

    /* Coalesced redraw from worker threads */
    _Atomic bool redraw_pending;

    /* Retained sharp tiles across recent zoom levels with cached pre-swizzled Cairo surfaces */
    struct {
        fv_tile_buf *buf;
        cairo_surface_t *surf;
        uint8_t *bgrx;
        bool surf_dark;
        int page;
        int rotation;
        float scale;
        int tile_x;
        int tile_y;
        uint64_t last_used;
    } reproj[96];
    int reproj_count;
    uint64_t reproj_tick;

    /* Zoom settle debounce (avoids pegging CPU on intermediate wheel notches) */
    bool zoom_settling;
    guint zoom_timer_id;
    bool reproj_last_dark;

    /* Jump-back history */
    int hist_pages[MAX_HISTORY];
    double hist_scroll[MAX_HISTORY];
    int hist_pos;
    int hist_len;

    /* Pointer interaction state */
    bool dragging;
    int drag_page;
    fv_point drag_start;
    fv_point drag_cur;
    double mouse_x;
    double mouse_y;
    bool has_mouse;

    /* Active selection */
    int sel_page;
    fv_quad *sel_quads;
    int sel_quad_count;
    char *sel_text;

    /* Freehand ink stroke */
    fv_point *ink_pts;
    int ink_count;
    int ink_cap;

    /* Search state */
    fv_search_hit *search_hits;
    int search_count;
    int search_cap;
    int search_idx;
    bool search_done;
    bool search_active;

    /* CLI startup options */
    char startup_file[1024];
    bool startup_perf;
    int startup_cache_mb;
    char startup_pw[256];
} app_state;

static void rebuild_layout(app_state *st);
static void update_status(app_state *st, const char *msg);
static void refresh_outline(app_state *st);
static void refresh_annots(app_state *st);
static void refresh_layers(app_state *st);
static void jump_to_page(app_state *st, int page, bool record_history);
static void open_file_path(app_state *st, const char *path, const char *pw);
static void update_perf_hud(app_state *st);

/* ── Thread-safe coalesced redraw wakeup ───────────────────────── */
static gboolean idle_redraw_cb(gpointer data) {
    app_state *st = (app_state *)data;
    atomic_store(&st->redraw_pending, false);
    if (st->canvas && GTK_IS_WIDGET(st->canvas)) {
        gtk_widget_queue_draw(st->canvas);
    }
    if (st->show_perf) update_perf_hud(st);
    return G_SOURCE_REMOVE;
}

static void on_tile_ready_cb(fv_doc *doc, int page, void *ud) {
    (void)doc; (void)page;
    app_state *st = (app_state *)ud;
    bool expected = false;
    if (atomic_compare_exchange_strong(&st->redraw_pending, &expected, true)) {
        g_idle_add(idle_redraw_cb, st);
    }
}

/* ── Toast / Status / Perf HUD ─────────────────────────────────── */
static void update_status(app_state *st, const char *msg) {
    if (!st->status_label) return;
    if (msg && msg[0]) {
        gtk_label_set_text(GTK_LABEL(st->status_label), msg);
    } else if (st->doc) {
        fv_doc_info info;
        fv_get_info(st->doc, &info);
        char buf[256];
        snprintf(buf, sizeof(buf), "%s%s  |  p.%d/%d  |  %d%%",
                 info.is_dirty ? "* " : "",
                 info.is_copy_restricted ? "[copy-locked: extract+OCR active]" : "Ready",
                 st->current_page + 1, info.page_count,
                 (int)lroundf(st->zoom * 100.0f));
        gtk_label_set_text(GTK_LABEL(st->status_label), buf);
    } else {
        gtk_label_set_text(GTK_LABEL(st->status_label), "Open a PDF (Ctrl+O)");
    }
}

static void update_perf_hud(app_state *st) {
    if (!st->perf_label) return;
    if (!st->show_perf || !st->doc) {
        gtk_widget_set_visible(st->perf_label, FALSE);
        return;
    }
    fv_perf_stats ps;
    fv_get_perf_stats(st->doc, &ps);
    uint64_t total_req = ps.tile_cache_hits + ps.tile_cache_misses;
    double hit_pct = total_req > 0 ? (100.0 * (double)ps.tile_cache_hits / (double)total_req) : 0.0;
    char buf[256];
    snprintf(buf, sizeof(buf),
             "PERF  open=%.1fms | cache=%.1f/%.0fMB (%.0f%% hit) | dl=%d/%d | q=%d | w=%d | tile=%.1fms | RSS=%.0fMB",
             ps.open_ms,
             (double)ps.tile_cache_bytes / (1024.0 * 1024.0),
             (double)ps.tile_cache_budget / (1024.0 * 1024.0),
             hit_pct,
             ps.dlist_cache_count, ps.dlist_cache_cap,
             ps.queue_depth, ps.worker_count,
             ps.avg_tile_ms,
             (double)ps.rss_bytes / (1024.0 * 1024.0));
    gtk_label_set_text(GTK_LABEL(st->perf_label), buf);
    gtk_widget_set_visible(st->perf_label, TRUE);
}

static void update_page_indicators(app_state *st) {
    if (!st->doc) return;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", st->current_page + 1);
    gtk_editable_set_text(GTK_EDITABLE(st->page_entry), buf);
    snprintf(buf, sizeof(buf), "/ %d", fv_page_count(st->doc));
    gtk_label_set_text(GTK_LABEL(st->page_total_label), buf);
    snprintf(buf, sizeof(buf), "%d%%", (int)lroundf(st->zoom * 100.0f));
    gtk_label_set_text(GTK_LABEL(st->zoom_label), buf);
    update_status(st, NULL);
}

/* ── Page Layout & Coordinate Mapping (Virtual Viewport) ──────── */
static void update_scroll_adjustments(app_state *st) {
    if (!st->vadj || !st->hadj || !st->canvas) return;
    double vw = (double)gtk_widget_get_width(st->canvas);
    double vh = (double)gtk_widget_get_height(st->canvas);
    if (vw < 100) vw = 900;
    if (vh < 100) vh = 680;
    double th = st->total_h > vh ? st->total_h : vh;
    double tw = (st->max_w + PAGE_PAD * 2.0) > vw ? (st->max_w + PAGE_PAD * 2.0) : vw;

    double vval = gtk_adjustment_get_value(st->vadj);
    if (vval > th - vh) vval = th - vh;
    if (vval < 0) vval = 0;
    gtk_adjustment_configure(st->vadj, vval, 0.0, th, 48.0, vh * 0.85, vh);

    double hval = gtk_adjustment_get_value(st->hadj);
    if (hval > tw - vw) hval = tw - vw;
    if (hval < 0) hval = 0;
    gtk_adjustment_configure(st->hadj, hval, 0.0, tw, 48.0, vw * 0.85, vw);

    if (st->hscrollbar) {
        gtk_widget_set_visible(st->hscrollbar, tw > vw + 1.0);
    }
}

static void rebuild_layout(app_state *st) {
    free(st->page_y);
    free(st->page_h);
    free(st->page_w);
    st->page_y = st->page_h = st->page_w = NULL;
    st->layout_count = 0;
    st->total_h = PAGE_PAD * 2.0;
    st->max_w = 100.0;

    if (!st->doc) { update_scroll_adjustments(st); return; }
    int n = fv_page_count(st->doc);
    if (n <= 0) { update_scroll_adjustments(st); return; }

    st->page_y = (double *)calloc((size_t)n, sizeof(double));
    st->page_h = (double *)calloc((size_t)n, sizeof(double));
    st->page_w = (double *)calloc((size_t)n, sizeof(double));
    st->layout_count = n;

    double y = PAGE_PAD;
    for (int i = 0; i < n; i++) {
        fv_page_geom g;
        fv_page_geom_get(st->doc, i, &g);
        bool swap = (st->rotation == 90 || st->rotation == 270);
        double pw = (swap ? g.height : g.width) * st->zoom;
        double ph = (swap ? g.width : g.height) * st->zoom;
        st->page_y[i] = y;
        st->page_w[i] = pw;
        st->page_h[i] = ph;
        if (pw > st->max_w) st->max_w = pw;
        y += ph + PAGE_GAP;
    }
    st->total_h = y - PAGE_GAP + PAGE_PAD;
    update_scroll_adjustments(st);
}

static double page_x_origin(app_state *st, int page, double view_w) {
    double hoff = st->hadj ? gtk_adjustment_get_value(st->hadj) : 0.0;
    double pw = st->page_w[page];
    double content_w = st->max_w + PAGE_PAD * 2.0;
    double base = content_w > view_w ? content_w : view_w;
    return (base - pw) * 0.5 - hoff;
}

static int find_page_at_y(app_state *st, double doc_y) {
    if (st->layout_count <= 0) return -1;
    /* Binary search */
    int lo = 0, hi = st->layout_count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (doc_y < st->page_y[mid]) hi = mid - 1;
        else if (doc_y > st->page_y[mid] + st->page_h[mid] + PAGE_GAP) lo = mid + 1;
        else return mid;
    }
    if (lo >= st->layout_count) return st->layout_count - 1;
    return lo < 0 ? 0 : lo;
}

static bool widget_to_page_pt(app_state *st, double wx, double wy, int *out_page, fv_point *out_pt) {
    if (!st->doc || st->layout_count <= 0) return false;
    int cw = gtk_widget_get_width(st->canvas);
    double voff = st->vadj ? gtk_adjustment_get_value(st->vadj) : 0.0;
    double doc_y = wy + voff;
    int p = find_page_at_y(st, doc_y);
    if (p < 0 || p >= st->layout_count) return false;
    double px = page_x_origin(st, p, (double)cw);
    double py = st->page_y[p] - voff;
    double lx = wx - px;
    double ly = wy - py;
    if (lx < 0 || ly < 0 || lx > st->page_w[p] || ly > st->page_h[p]) return false;
    *out_page = p;
    out_pt->x = (float)(lx / st->zoom);
    out_pt->y = (float)(ly / st->zoom);
    return true;
}

/* ── Copy to System Clipboard ──────────────────────────────────── */
static void copy_text_to_clipboard(app_state *st, const char *text) {
    if (!text || !text[0]) return;
    GdkClipboard *cb = gtk_widget_get_clipboard(st->window);
    if (cb) gdk_clipboard_set_text(cb, text);
}

static cairo_surface_t *make_bgrx_surface(fv_tile_buf *tile, bool dark_mode, uint8_t **out_buf) {
    int tw = fv_tile_width(tile);
    int th = fv_tile_height(tile);
    int stride = fv_tile_stride(tile);
    const uint8_t *src = fv_tile_pixels(tile);
    if (tw <= 0 || th <= 0 || !src) return NULL;

    size_t nbytes = (size_t)stride * (size_t)th;
    uint8_t *buf = (uint8_t *)malloc(nbytes);
    if (!buf) return NULL;
    memcpy(buf, src, nbytes);
    if (dark_mode) fv_invert_rgba_buf(buf, tw, th, stride);
    /* Swizzle R/B once into Cairo RGB24 (little-endian BGRX) */
    for (int y = 0; y < th; y++) {
        uint8_t *p = buf + (size_t)y * (size_t)stride;
        for (int x = 0; x < tw; x++) {
            uint8_t r = p[0];
            p[0] = p[2];
            p[2] = r;
            p[3] = 255;
            p += 4;
        }
    }
    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        buf, CAIRO_FORMAT_RGB24, tw, th, stride);
    *out_buf = buf;
    return surf;
}

static void draw_cached_surface(cairo_t *cr, cairo_surface_t *surf, int tw, int th,
                                double dx, double dy, double draw_w, double draw_h, bool fast_filter) {
    if (!surf || tw <= 0 || th <= 0) return;
    cairo_save(cr);
    cairo_translate(cr, dx, dy);
    bool scaled = (fabs(draw_w - tw) > 0.5 || fabs(draw_h - th) > 0.5);
    if (scaled) {
        cairo_scale(cr, draw_w / (double)tw, draw_h / (double)th);
    }
    cairo_set_source_surface(cr, surf, 0, 0);
    if (scaled) {
        cairo_pattern_set_filter(cairo_get_source(cr), fast_filter ? CAIRO_FILTER_FAST : CAIRO_FILTER_BILINEAR);
    }
    cairo_paint(cr);
    cairo_restore(cr);
}

static void draw_tile_rgba(cairo_t *cr, fv_tile_buf *tile, double dx, double dy,
                           double draw_w, double draw_h, bool dark_mode) {
    uint8_t *buf = NULL;
    cairo_surface_t *surf = make_bgrx_surface(tile, dark_mode, &buf);
    if (!surf) return;
    draw_cached_surface(cr, surf, fv_tile_width(tile), fv_tile_height(tile),
                        dx, dy, draw_w, draw_h, false);
    cairo_surface_destroy(surf);
    free(buf);
}

static void reproj_free_slot(app_state *st, int slot) {
    if (st->reproj[slot].surf) { cairo_surface_destroy(st->reproj[slot].surf); st->reproj[slot].surf = NULL; }
    if (st->reproj[slot].bgrx) { free(st->reproj[slot].bgrx); st->reproj[slot].bgrx = NULL; }
    if (st->reproj[slot].buf)  { fv_tile_unref(st->reproj[slot].buf); st->reproj[slot].buf = NULL; }
}

static int reproj_find(app_state *st, int page, int rotation, int scale_q, int tx, int ty) {
    for (int i = 0; i < st->reproj_count; i++) {
        if (st->reproj[i].page == page &&
            st->reproj[i].rotation == rotation &&
            (int)lroundf(st->reproj[i].scale * 1000.0f) == scale_q &&
            st->reproj[i].tile_x == tx &&
            st->reproj[i].tile_y == ty) {
            return i;
        }
    }
    return -1;
}

static cairo_surface_t *reproj_ensure_surface(app_state *st, int slot) {
    if (st->reproj[slot].surf && st->reproj[slot].surf_dark == st->dark_mode) {
        return st->reproj[slot].surf;
    }
    if (st->reproj[slot].surf) { cairo_surface_destroy(st->reproj[slot].surf); st->reproj[slot].surf = NULL; }
    if (st->reproj[slot].bgrx) { free(st->reproj[slot].bgrx); st->reproj[slot].bgrx = NULL; }
    st->reproj[slot].surf = make_bgrx_surface(st->reproj[slot].buf, st->dark_mode, &st->reproj[slot].bgrx);
    st->reproj[slot].surf_dark = st->dark_mode;
    return st->reproj[slot].surf;
}

static int reproj_store(app_state *st, int page, int rotation, float scale,
                        int tile_x, int tile_y, fv_tile_buf *buf) {
    if (!buf) return -1;
    uint64_t tick = ++st->reproj_tick;
    int scale_q = (int)lroundf(scale * 1000.0f);
    int found = reproj_find(st, page, rotation, scale_q, tile_x, tile_y);
    if (found >= 0) {
        st->reproj[found].last_used = tick;
        fv_tile_unref(buf);
        return found;
    }
    int slot = -1;
    if (st->reproj_count < 96) {
        slot = st->reproj_count++;
    } else {
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < 96; i++) {
            if (st->reproj[i].last_used < oldest) {
                oldest = st->reproj[i].last_used;
                slot = i;
            }
        }
        reproj_free_slot(st, slot);
    }
    st->reproj[slot].buf = buf;
    st->reproj[slot].surf = NULL;
    st->reproj[slot].bgrx = NULL;
    st->reproj[slot].surf_dark = st->dark_mode;
    st->reproj[slot].page = page;
    st->reproj[slot].rotation = rotation;
    st->reproj[slot].scale = scale;
    st->reproj[slot].tile_x = tile_x;
    st->reproj[slot].tile_y = tile_y;
    st->reproj[slot].last_used = tick;
    return slot;
}

static void reproj_clear(app_state *st) {
    for (int i = 0; i < st->reproj_count; i++) reproj_free_slot(st, i);
    st->reproj_count = 0;
}

/* Draw ONLY the single closest retained scale (zero 8x overdraw!), using cached pre-swizzled surfaces! */
static void draw_reprojected_tiles(app_state *st, cairo_t *cr, int page,
                                   double px, double py, double view_w, double view_h) {
    int ts = st->tile_size;
    float target_s = st->zoom;
    float best_scale = -1.0f;
    float best_dist = 1e9f;

    for (int i = 0; i < st->reproj_count; i++) {
        if (st->reproj[i].page != page || st->reproj[i].rotation != st->rotation) continue;
        if (!st->reproj[i].buf) continue;
        if (fabsf(st->reproj[i].scale - target_s) < 0.001f) continue;
        float d = fabsf(logf(st->reproj[i].scale / target_s));
        /* Slightly prefer higher-res source when distances tie */
        if (st->reproj[i].scale > target_s) d *= 0.85f;
        if (d < best_dist) {
            best_dist = d;
            best_scale = st->reproj[i].scale;
        }
    }
    if (best_scale <= 0.0f) return;

    int best_q = (int)lroundf(best_scale * 1000.0f);
    float ratio = target_s / best_scale;
    for (int i = 0; i < st->reproj_count; i++) {
        if (st->reproj[i].page != page || st->reproj[i].rotation != st->rotation) continue;
        if ((int)lroundf(st->reproj[i].scale * 1000.0f) != best_q) continue;
        if (!st->reproj[i].buf) continue;
        double dx = px + (double)(st->reproj[i].tile_x * ts) * ratio;
        double dy = py + (double)(st->reproj[i].tile_y * ts) * ratio;
        double dw = (double)fv_tile_width(st->reproj[i].buf) * ratio;
        double dh = (double)fv_tile_height(st->reproj[i].buf) * ratio;
        if (dx + dw < 0.0 || dy + dh < 0.0 || dx > view_w || dy > view_h) continue;
        cairo_surface_t *surf = reproj_ensure_surface(st, i);
        draw_cached_surface(cr, surf, fv_tile_width(st->reproj[i].buf),
                            fv_tile_height(st->reproj[i].buf), dx, dy, dw, dh, st->zoom_settling);
    }
}

static void on_canvas_draw(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer ud) {
    (void)area;
    app_state *st = (app_state *)ud;

    /* Background */
    if (st->dark_mode) cairo_set_source_rgb(cr, 0.08, 0.09, 0.11);
    else cairo_set_source_rgb(cr, 0.18, 0.20, 0.23);
    cairo_paint(cr);

    if (!st->doc || st->layout_count <= 0) return;

    double vy0 = st->vadj ? gtk_adjustment_get_value(st->vadj) : 0.0;
    double vh = (double)height;
    double vy1 = vy0 + vh;

    int first_p = find_page_at_y(st, vy0 - 40.0);
    int last_p = find_page_at_y(st, vy1 + 40.0);
    if (first_p < 0) first_p = 0;
    if (last_p >= st->layout_count) last_p = st->layout_count - 1;

    int center_p = find_page_at_y(st, vy0 + vh * 0.4);
    if (center_p >= 0 && center_p != st->current_page) {
        st->current_page = center_p;
        update_page_indicators(st);
        refresh_annots(st);
    }

    /* Only bump active generation when NOT mid-wheel-zoom burst */
    uint64_t gen = st->zoom_settling ? st->view_gen : fv_render_begin_frame(st->doc);
    st->view_gen = gen;
    int ts = st->tile_size;

    for (int p = first_p; p <= last_p; p++) {
        double px = page_x_origin(st, p, (double)width);
        double py_doc = st->page_y[p];
        double py = py_doc - vy0;
        double pw = st->page_w[p];
        double ph = st->page_h[p];

        cairo_set_source_rgba(cr, 0, 0, 0, 0.28);
        cairo_rectangle(cr, px + 3, py + 4, pw, ph);
        cairo_fill(cr);

        if (st->dark_mode) cairo_set_source_rgb(cr, 0.09, 0.10, 0.12);
        else cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
        cairo_rectangle(cr, px, py, pw, ph);
        cairo_fill(cr);

        int tx_n = (int)ceil(pw / (double)ts);
        int ty_n = (int)ceil(ph / (double)ts);
        int vty0 = (int)floor((vy0 - py_doc) / (double)ts);
        int vty1 = (int)floor((vy1 - py_doc) / (double)ts);
        int vtx0 = (int)floor((0.0 - px) / (double)ts);
        int vtx1 = (int)floor(((double)width - px) / (double)ts);
        if (vty0 < 0) vty0 = 0;
        if (vty1 >= ty_n) vty1 = ty_n - 1;
        if (vtx0 < 0) vtx0 = 0;
        if (vtx1 >= tx_n) vtx1 = tx_n - 1;

        int vis_cols = (vtx1 >= vtx0) ? (vtx1 - vtx0 + 1) : 0;
        int vis_rows = (vty1 >= vty0) ? (vty1 - vty0 + 1) : 0;
        bool any_missing = false;
        int center_tx = (vtx0 + vtx1) / 2;
        int center_ty = (vty0 + vty1) / 2;
        int sq = (int)lroundf(st->zoom * 1000.0f);

        /* Fast path during active wheel zooming: draw single best cached Cairo surface layer ONLY! */
        if (st->zoom_settling) {
            cairo_save(cr);
            cairo_rectangle(cr, px, py, pw, ph);
            cairo_clip(cr);
            draw_reprojected_tiles(st, cr, p, px, py, (double)width, (double)height);
            cairo_restore(cr);
            continue;
        }

        fv_tile_buf **cached = (vis_cols > 0 && vis_rows > 0)
            ? (fv_tile_buf **)calloc((size_t)(vis_cols * vis_rows), sizeof(*cached))
            : NULL;
        if (cached) {
            for (int ty = vty0; ty <= vty1; ty++) {
                for (int tx = vtx0; tx <= vtx1; tx++) {
                    int prio = 2 + abs(tx - center_tx) + abs(ty - center_ty);
                    fv_tile_buf *t = fv_tile_get_or_queue(st->doc, p, st->zoom, st->rotation,
                                                          tx, ty, prio, gen);
                    cached[(ty - vty0) * vis_cols + (tx - vtx0)] = t;
                    if (!t) any_missing = true;
                }
            }
        }

        if (any_missing) {
            /* Base safety net preview only if we have no retained tiles for this page */
            bool has_reproj = false;
            for (int ri = 0; ri < st->reproj_count; ri++) {
                if (st->reproj[ri].page == p && st->reproj[ri].rotation == st->rotation) {
                    has_reproj = true;
                    break;
                }
            }
            if (!has_reproj) {
                int prev_w = pw > 520.0 ? 1024 : 512;
                fv_tile_buf *prev = fv_preview_get_or_queue(st->doc, p, prev_w, st->rotation, gen);
                if (prev) {
                    draw_tile_rgba(cr, prev, px, py, pw, ph, st->dark_mode);
                    fv_tile_unref(prev);
                }
            } else {
                cairo_save(cr);
                cairo_rectangle(cr, px, py, pw, ph);
                cairo_clip(cr);
                draw_reprojected_tiles(st, cr, p, px, py, (double)width, (double)height);
                cairo_restore(cr);
            }
        }

        /* Paint exact 1:1 tiles using cached pre-swizzled Cairo surfaces (zero per-frame copy!) */
        if (cached) {
            for (int ty = vty0; ty <= vty1; ty++) {
                for (int tx = vtx0; tx <= vtx1; tx++) {
                    fv_tile_buf *t = cached[(ty - vty0) * vis_cols + (tx - vtx0)];
                    if (t) {
                        int slot = reproj_store(st, p, st->rotation, st->zoom, tx, ty, t);
                        if (slot >= 0) {
                            cairo_surface_t *surf = reproj_ensure_surface(st, slot);
                            draw_cached_surface(cr, surf, fv_tile_width(st->reproj[slot].buf),
                                                fv_tile_height(st->reproj[slot].buf),
                                                px + tx * ts, py + ty * ts,
                                                (double)fv_tile_width(st->reproj[slot].buf),
                                                (double)fv_tile_height(st->reproj[slot].buf), false);
                        }
                    }
                }
            }
            free(cached);
        }
        (void)sq;

        /* Search match highlights */
        for (int i = 0; i < st->search_count; i++) {
            if (st->search_hits[i].page != p) continue;
            fv_rect r = st->search_hits[i].rect;
            if (i == st->search_idx) cairo_set_source_rgba(cr, 1.0, 0.48, 0.08, 0.45);
            else cairo_set_source_rgba(cr, 1.0, 0.88, 0.15, 0.35);
            cairo_rectangle(cr, px + r.x0 * st->zoom, py + r.y0 * st->zoom,
                            (r.x1 - r.x0) * st->zoom, (r.y1 - r.y0) * st->zoom);
            cairo_fill(cr);
        }

        /* Active text selection overlay */
        if (st->sel_page == p && st->sel_quad_count > 0) {
            cairo_set_source_rgba(cr, 0.16, 0.52, 0.96, 0.30);
            for (int i = 0; i < st->sel_quad_count; i++) {
                fv_quad q = st->sel_quads[i];
                cairo_move_to(cr, px + q.ulx * st->zoom, py + q.uly * st->zoom);
                cairo_line_to(cr, px + q.urx * st->zoom, py + q.ury * st->zoom);
                cairo_line_to(cr, px + q.lrx * st->zoom, py + q.lry * st->zoom);
                cairo_line_to(cr, px + q.llx * st->zoom, py + q.lly * st->zoom);
                cairo_close_path(cr);
                cairo_fill(cr);
            }
        }

        /* Drag overlay (OCR box / FreeText / Redact / Ink preview) */
        if (st->dragging && st->drag_page == p) {
            if (st->tool == TOOL_INK && st->ink_count > 1) {
                cairo_set_source_rgba(cr, 0.88, 0.12, 0.18, 0.9);
                cairo_set_line_width(cr, 2.5);
                cairo_move_to(cr, px + st->ink_pts[0].x * st->zoom, py + st->ink_pts[0].y * st->zoom);
                for (int i = 1; i < st->ink_count; i++) {
                    cairo_line_to(cr, px + st->ink_pts[i].x * st->zoom, py + st->ink_pts[i].y * st->zoom);
                }
                cairo_stroke(cr);
            } else if (st->tool == TOOL_OCR_COPY || st->tool == TOOL_FREETEXT || st->tool == TOOL_REDACT) {
                double rx = fmin(st->drag_start.x, st->drag_cur.x) * st->zoom;
                double ry = fmin(st->drag_start.y, st->drag_cur.y) * st->zoom;
                double rw = fabs(st->drag_cur.x - st->drag_start.x) * st->zoom;
                double rh = fabs(st->drag_cur.y - st->drag_start.y) * st->zoom;
                if (st->tool == TOOL_REDACT) cairo_set_source_rgba(cr, 0.9, 0.1, 0.1, 0.25);
                else if (st->tool == TOOL_OCR_COPY) cairo_set_source_rgba(cr, 0.1, 0.78, 0.45, 0.20);
                else cairo_set_source_rgba(cr, 0.15, 0.55, 0.95, 0.18);
                cairo_rectangle(cr, px + rx, py + ry, rw, rh);
                cairo_fill_preserve(cr);
                cairo_set_line_width(cr, 1.5);
                cairo_set_source_rgba(cr, 0.1, 0.6, 0.9, 0.9);
                cairo_stroke(cr);
            }
        }
    }

    /* Prefetch adjacent page preview & top tiles (lower priority) */
    int pref_next = last_p + 1;
    if (pref_next < st->layout_count) {
        fv_tile_buf *t = fv_preview_get_or_queue(st->doc, pref_next, 320, st->rotation, gen);
        if (t) fv_tile_unref(t);
    }
    int pref_prev = first_p - 1;
    if (pref_prev >= 0) {
        fv_tile_buf *t = fv_preview_get_or_queue(st->doc, pref_prev, 320, st->rotation, gen);
        if (t) fv_tile_unref(t);
    }
}

/* ── Text Prompt Helper Dialog (Notes, FreeText, Redact, Password) ─ */
typedef struct prompt_ctx {
    app_state *st;
    int page;
    fv_rect rect;
    fv_point pos;
    int kind; /* 0=note, 1=freetext, 2=redact, 3=password */
    GtkWidget *dialog;
    GtkWidget *entry;
    char path[1024];
} prompt_ctx;

static void on_prompt_ok(GtkButton *btn, gpointer ud) {
    (void)btn;
    prompt_ctx *pc = (prompt_ctx *)ud;
    const char *txt = gtk_editable_get_text(GTK_EDITABLE(pc->entry));
    if (pc->kind == 0 && txt && txt[0]) {
        fv_annot_add_note(pc->st->doc, pc->page, pc->pos, NULL, txt, NULL);
        update_status(pc->st, "Added sticky note (Ctrl+S to save)");
        refresh_annots(pc->st);
    } else if (pc->kind == 1 && txt && txt[0]) {
        fv_annot_add_freetext(pc->st->doc, pc->page, pc->rect, txt, 12.0f, NULL, NULL);
        update_status(pc->st, "Added text box (Ctrl+S to save)");
        refresh_annots(pc->st);
    } else if (pc->kind == 2) {
        fv_edit_redact_replace(pc->st->doc, pc->page, pc->rect, txt, 11.0f);
        update_status(pc->st, (txt && txt[0]) ? "Replaced region text" : "Redacted region");
        refresh_annots(pc->st);
    } else if (pc->kind == 3) {
        open_file_path(pc->st, pc->path, txt);
    }
    gtk_window_destroy(GTK_WINDOW(pc->dialog));
    gtk_widget_queue_draw(pc->st->canvas);
    free(pc);
}

static void show_prompt(app_state *st, const char *title, const char *placeholder,
                        bool secret, int kind, int page, fv_rect rect, fv_point pos, const char *path) {
    prompt_ctx *pc = (prompt_ctx *)calloc(1, sizeof(*pc));
    pc->st = st; pc->kind = kind; pc->page = page; pc->rect = rect; pc->pos = pos;
    if (path) snprintf(pc->path, sizeof(pc->path), "%s", path);

    GtkWidget *win = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(win), title);
    gtk_window_set_transient_for(GTK_WINDOW(win), GTK_WINDOW(st->window));
    gtk_window_set_modal(GTK_WINDOW(win), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(win), 360, 110);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_start(box, 14); gtk_widget_set_margin_end(box, 14);
    gtk_widget_set_margin_top(box, 14); gtk_widget_set_margin_bottom(box, 14);

    GtkWidget *entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
    if (secret) gtk_entry_set_visibility(GTK_ENTRY(entry), FALSE);
    gtk_box_append(GTK_BOX(box), entry);

    GtkWidget *ok = gtk_button_new_with_label("OK");
    gtk_widget_add_css_class(ok, "suggested-action");
    gtk_box_append(GTK_BOX(box), ok);

    pc->dialog = win;
    pc->entry = entry;
    g_signal_connect(ok, "clicked", G_CALLBACK(on_prompt_ok), pc);
    g_signal_connect(entry, "activate", G_CALLBACK(on_prompt_ok), pc);

    gtk_window_set_child(GTK_WINDOW(win), box);
    gtk_window_present(GTK_WINDOW(win));
    gtk_widget_grab_focus(entry);
}

/* ── Pointer Gestures (Select, OCR, Annotate, Ink, Links) ──────── */
static void on_drag_begin(GtkGestureDrag *g, double sx, double sy, gpointer ud) {
    (void)g;
    app_state *st = (app_state *)ud;
    if (!st->doc) return;
    int page = -1;
    fv_point pt;
    if (!widget_to_page_pt(st, sx, sy, &page, &pt)) return;

    st->dragging = true;
    st->drag_page = page;
    st->drag_start = pt;
    st->drag_cur = pt;
    if (st->tool == TOOL_INK) {
        st->ink_count = 0;
        if (st->ink_cap < 64) {
            st->ink_cap = 64;
            st->ink_pts = (fv_point *)realloc(st->ink_pts, (size_t)st->ink_cap * sizeof(fv_point));
        }
        st->ink_pts[st->ink_count++] = pt;
    }
}

static void on_drag_update(GtkGestureDrag *g, double ox, double oy, gpointer ud) {
    app_state *st = (app_state *)ud;
    if (!st->dragging || !st->doc) return;
    double sx = 0, sy = 0;
    gtk_gesture_drag_get_start_point(g, &sx, &sy);
    int cw = gtk_widget_get_width(st->canvas);
    double voff = st->vadj ? gtk_adjustment_get_value(st->vadj) : 0.0;
    int p = st->drag_page;
    double px = page_x_origin(st, p, (double)cw);
    double py = st->page_y[p] - voff;
    st->drag_cur.x = (float)((sx + ox - px) / st->zoom);
    st->drag_cur.y = (float)((sy + oy - py) / st->zoom);

    if (st->tool == TOOL_SELECT || st->tool == TOOL_HIGHLIGHT || st->tool == TOOL_UNDERLINE) {
        free(st->sel_quads); st->sel_quads = NULL; st->sel_quad_count = 0;
        free(st->sel_text); st->sel_text = NULL;
        st->sel_page = p;
        fv_select_text(st->doc, p, st->drag_start, st->drag_cur,
                       &st->sel_text, &st->sel_quads, &st->sel_quad_count);
    } else if (st->tool == TOOL_INK) {
        if (st->ink_count == st->ink_cap) {
            st->ink_cap *= 2;
            st->ink_pts = (fv_point *)realloc(st->ink_pts, (size_t)st->ink_cap * sizeof(fv_point));
        }
        st->ink_pts[st->ink_count++] = st->drag_cur;
    }
    gtk_widget_queue_draw(st->canvas);
}

static void on_drag_end(GtkGestureDrag *g, double ox, double oy, gpointer ud) {
    (void)g;
    app_state *st = (app_state *)ud;
    if (!st->dragging || !st->doc) return;
    st->dragging = false;
    int p = st->drag_page;

    fv_rect r = {
        fminf(st->drag_start.x, st->drag_cur.x),
        fminf(st->drag_start.y, st->drag_cur.y),
        fmaxf(st->drag_start.x, st->drag_cur.x),
        fmaxf(st->drag_start.y, st->drag_cur.y),
    };
    bool small_click = (fabs(ox) < 5.0 && fabs(oy) < 5.0);

    if (small_click && st->tool == TOOL_SELECT) {
        /* Follow PDF link on single click */
        fv_link *links = NULL; int ln = 0;
        if (fv_get_links(st->doc, p, &links, &ln) == FV_OK) {
            for (int i = 0; i < ln; i++) {
                fv_rect lr = links[i].rect;
                if (st->drag_start.x >= lr.x0 && st->drag_start.x <= lr.x1 &&
                    st->drag_start.y >= lr.y0 && st->drag_start.y <= lr.y1) {
                    if (!links[i].is_external && links[i].dest_page >= 0) {
                        jump_to_page(st, links[i].dest_page, true);
                    } else if (links[i].is_external && links[i].uri) {
                        char msg[256];
                        snprintf(msg, sizeof(msg), "Link: %s", links[i].uri);
                        update_status(st, msg);
                    }
                    break;
                }
            }
            fv_free_links(links, ln);
        }
    } else if (st->tool == TOOL_OCR_COPY && (r.x1 - r.x0) > 6 && (r.y1 - r.y0) > 6) {
        char *txt = NULL; bool used_ocr = false;
        fv_status res = fv_smart_copy_rect(st->doc, p, r, "eng", &txt, &used_ocr);
        if (res == FV_OK && txt && txt[0]) {
            copy_text_to_clipboard(st, txt);
            char msg[160];
            snprintf(msg, sizeof(msg), "Copied %zu chars (%s)", strlen(txt), used_ocr ? "OCR fallback" : "embedded text");
            update_status(st, msg);
        } else {
            update_status(st, "OCR found no text in selected region");
        }
        free(txt);
    } else if ((st->tool == TOOL_HIGHLIGHT || st->tool == TOOL_UNDERLINE) && st->sel_quad_count > 0) {
        fv_annot_type at = st->tool == TOOL_HIGHLIGHT ? FV_ANNOT_HIGHLIGHT : FV_ANNOT_UNDERLINE;
        fv_annot_add_markup(st->doc, p, at, st->sel_quads, st->sel_quad_count, NULL, st->sel_text, NULL);
        free(st->sel_quads); st->sel_quads = NULL; st->sel_quad_count = 0;
        refresh_annots(st);
        update_status(st, st->tool == TOOL_HIGHLIGHT ? "Highlighted text (Ctrl+S to save)" : "Underlined text");
    } else if (st->tool == TOOL_NOTE) {
        show_prompt(st, "Add Sticky Note", "Enter note comment...", false, 0, p, r, st->drag_start, NULL);
    } else if (st->tool == TOOL_FREETEXT && (r.x1 - r.x0) > 12 && (r.y1 - r.y0) > 10) {
        show_prompt(st, "Add Text Box", "Enter text to place on page...", false, 1, p, r, st->drag_start, NULL);
    } else if (st->tool == TOOL_INK && st->ink_count >= 2) {
        fv_annot_add_ink(st->doc, p, st->ink_pts, st->ink_count, NULL, 2.0f, NULL);
        st->ink_count = 0;
        refresh_annots(st);
        update_status(st, "Added ink stroke (Ctrl+S to save)");
    } else if (st->tool == TOOL_REDACT && (r.x1 - r.x0) > 8 && (r.y1 - r.y0) > 6) {
        show_prompt(st, "Redact / Replace Text", "Replacement text (empty = black redact)", false, 2, p, r, st->drag_start, NULL);
    }
    gtk_widget_queue_draw(st->canvas);
}

/* ── Navigation, Zoom & History ────────────────────────────────── */
static void jump_to_page(app_state *st, int page, bool record_history) {
    if (!st->doc || st->layout_count <= 0) return;
    if (page < 0) page = 0;
    if (page >= st->layout_count) page = st->layout_count - 1;
    GtkAdjustment *vadj = st->vadj;
    if (record_history && vadj) {
        if (st->hist_len < MAX_HISTORY) {
            st->hist_pages[st->hist_len] = st->current_page;
            st->hist_scroll[st->hist_len] = gtk_adjustment_get_value(vadj);
            st->hist_len++;
            st->hist_pos = st->hist_len;
        }
    }
    st->current_page = page;
    if (vadj) gtk_adjustment_set_value(vadj, st->page_y[page] - PAGE_PAD * 0.5);
    update_page_indicators(st);
    refresh_annots(st);
    gtk_widget_queue_draw(st->canvas);
}

static void history_back(app_state *st) {
    if (st->hist_pos <= 0 || !st->doc) return;
    st->hist_pos--;
    GtkAdjustment *vadj = st->vadj;
    if (vadj) gtk_adjustment_set_value(vadj, st->hist_scroll[st->hist_pos]);
    st->current_page = st->hist_pages[st->hist_pos];
    update_page_indicators(st);
    gtk_widget_queue_draw(st->canvas);
}

static void set_zoom_at(app_state *st, float new_zoom, double anchor_x, double anchor_y) {
    if (new_zoom < 0.05f) new_zoom = 0.05f;
    if (new_zoom > 16.0f) new_zoom = 16.0f;
    if (!st->doc || st->layout_count <= 0) { st->zoom = new_zoom; return; }

    float old_zoom = st->zoom > 0.001f ? st->zoom : 1.0f;
    int vw = gtk_widget_get_width(st->canvas);
    int vh = gtk_widget_get_height(st->canvas);
    if (vw < 10) vw = 900;
    if (vh < 10) vh = 680;
    if (anchor_x < 0.0 || anchor_x > (double)vw) anchor_x = (double)vw * 0.5;
    if (anchor_y < 0.0 || anchor_y > (double)vh) anchor_y = (double)vh * 0.5;

    double old_voff = st->vadj ? gtk_adjustment_get_value(st->vadj) : 0.0;
    double old_doc_y = old_voff + anchor_y;
    int p = find_page_at_y(st, old_doc_y);
    if (p < 0) p = 0;
    if (p >= st->layout_count) p = st->layout_count - 1;

    double old_px = page_x_origin(st, p, (double)vw);
    double old_py_doc = st->page_y[p];
    /* Exact unscaled page-space point currently under (anchor_x, anchor_y) */
    double page_u = (anchor_x - old_px) / (double)old_zoom;
    double page_v = (old_doc_y - old_py_doc) / (double)old_zoom;

    st->zoom = new_zoom;
    rebuild_layout(st);

    if (st->vadj && p < st->layout_count) {
        double new_doc_y = st->page_y[p] + page_v * (double)new_zoom;
        double target_v = new_doc_y - anchor_y;
        double v_max = gtk_adjustment_get_upper(st->vadj) - gtk_adjustment_get_page_size(st->vadj);
        if (v_max < 0.0) v_max = 0.0;
        if (target_v < 0.0) target_v = 0.0;
        if (target_v > v_max) target_v = v_max;
        gtk_adjustment_set_value(st->vadj, target_v);
    }
    if (st->hadj && p < st->layout_count) {
        double content_w = st->max_w + PAGE_PAD * 2.0;
        double base = content_w > (double)vw ? content_w : (double)vw;
        double new_page_left = (base - st->page_w[p]) * 0.5;
        double new_doc_x = new_page_left + page_u * (double)new_zoom;
        double target_h = new_doc_x - anchor_x;
        double h_max = gtk_adjustment_get_upper(st->hadj) - gtk_adjustment_get_page_size(st->hadj);
        if (h_max < 0.0) h_max = 0.0;
        if (target_h < 0.0) target_h = 0.0;
        if (target_h > h_max) target_h = h_max;
        gtk_adjustment_set_value(st->hadj, target_h);
    }
    update_page_indicators(st);
    gtk_widget_queue_draw(st->canvas);
}

static void set_zoom(app_state *st, float new_zoom) {
    int vw = st->canvas ? gtk_widget_get_width(st->canvas) : 900;
    int vh = st->canvas ? gtk_widget_get_height(st->canvas) : 680;
    set_zoom_at(st, new_zoom, (double)vw * 0.5, (double)vh * 0.5);
}

static void fit_width(app_state *st) {
    if (!st->doc) return;
    int vw = gtk_widget_get_width(st->scroll);
    if (vw < 100) vw = 900;
    fv_page_geom g;
    fv_page_geom_get(st->doc, st->current_page, &g);
    float pw = (st->rotation == 90 || st->rotation == 270) ? g.height : g.width;
    if (pw > 1.0f) set_zoom(st, (float)(vw - PAGE_PAD * 2.5) / pw);
}

static void fit_page(app_state *st) {
    if (!st->doc) return;
    int vw = gtk_widget_get_width(st->scroll);
    int vh = gtk_widget_get_height(st->scroll);
    if (vw < 100) vw = 900;
    if (vh < 100) vh = 700;
    fv_page_geom g;
    fv_page_geom_get(st->doc, st->current_page, &g);
    bool sw = (st->rotation == 90 || st->rotation == 270);
    float pw = sw ? g.height : g.width;
    float ph = sw ? g.width : g.height;
    float zx = (float)(vw - PAGE_PAD * 2.5) / pw;
    float zy = (float)(vh - PAGE_PAD * 2.0) / ph;
    set_zoom(st, fminf(zx, zy));
}

/* ── Sidebar: Outline & Annotations ────────────────────────────── */
static void on_outline_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer ud) {
    (void)box;
    app_state *st = (app_state *)ud;
    if (!row) return;
    int page = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "fv-page"));
    if (page >= 0) jump_to_page(st, page, true);
}

static void populate_outline_items(app_state *st, const fv_outline_item *items, int count, int depth) {
    for (int i = 0; i < count; i++) {
        char buf[320];
        int pad = depth * 12;
        snprintf(buf, sizeof(buf), "%*s%s", pad, "", items[i].title ? items[i].title : "");
        GtkWidget *lbl = gtk_label_new(buf);
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
        gtk_widget_set_margin_top(lbl, 3); gtk_widget_set_margin_bottom(lbl, 3);
        gtk_widget_set_margin_start(lbl, 6); gtk_widget_set_margin_end(lbl, 6);
        GtkWidget *row = gtk_list_box_row_new();
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), lbl);
        g_object_set_data(G_OBJECT(row), "fv-page", GINT_TO_POINTER(items[i].page_index));
        gtk_list_box_append(GTK_LIST_BOX(st->outline_list), row);
        if (items[i].children && items[i].child_count > 0) {
            populate_outline_items(st, items[i].children, items[i].child_count, depth + 1);
        }
    }
}

static void clear_listbox(GtkWidget *list) {
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(list)) != NULL) {
        gtk_list_box_remove(GTK_LIST_BOX(list), child);
    }
}

static void refresh_outline(app_state *st) {
    clear_listbox(st->outline_list);
    if (!st->doc) return;
    fv_outline_item *ol = NULL; int n = 0;
    if (fv_get_outline(st->doc, &ol, &n) == FV_OK && n > 0) {
        populate_outline_items(st, ol, n, 0);
        fv_free_outline(ol, n);
    } else {
        GtkWidget *lbl = gtk_label_new("(No outline)");
        gtk_widget_set_margin_top(lbl, 12);
        gtk_list_box_append(GTK_LIST_BOX(st->outline_list), lbl);
    }
}

static void on_layer_toggled(GtkCheckButton *btn, gpointer ud) {
    app_state *st = (app_state *)ud;
    if (!st->doc) return;
    int lid = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "fv-lid"));
    bool active = gtk_check_button_get_active(btn);
    uint64_t rev = 0, hash = 0;
    if (fv_layer_set_enabled(st->doc, lid, active, &rev, &hash) == FV_OK) {
        reproj_clear(st);
        char msg[128];
        snprintf(msg, sizeof(msg), "Layer #%d %s (rev %llu)", lid, active ? "ON" : "OFF", (unsigned long long)rev);
        update_status(st, msg);
        gtk_widget_queue_draw(st->canvas);
    }
}

static void refresh_layers(app_state *st) {
    if (!st->layer_list) return;
    clear_listbox(st->layer_list);
    if (!st->doc) return;
    fv_layer_info *layers = NULL;
    int n = 0;
    if (fv_get_layers(st->doc, &layers, &n) == FV_OK && n > 0) {
        for (int i = 0; i < n; i++) {
            const char *nm = (layers[i].name && layers[i].name[0]) ? layers[i].name : "(unnamed layer)";
            GtkWidget *cb = gtk_check_button_new_with_label(nm);
            gtk_check_button_set_active(GTK_CHECK_BUTTON(cb), layers[i].enabled);
            g_object_set_data(G_OBJECT(cb), "fv-lid", GINT_TO_POINTER(layers[i].id));
            g_signal_connect(cb, "toggled", G_CALLBACK(on_layer_toggled), st);
            gtk_widget_set_margin_start(cb, 6);
            gtk_widget_set_margin_end(cb, 6);
            gtk_widget_set_margin_top(cb, 2);
            gtk_widget_set_margin_bottom(cb, 2);
            gtk_list_box_append(GTK_LIST_BOX(st->layer_list), cb);
        }
        fv_free_layers(layers, n);
    } else {
        GtkWidget *lbl = gtk_label_new("(No PDF layers)");
        gtk_widget_set_margin_top(lbl, 12);
        gtk_list_box_append(GTK_LIST_BOX(st->layer_list), lbl);
    }
}

static void on_del_annot_clicked(GtkButton *btn, gpointer ud) {
    app_state *st = (app_state *)ud;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "fv-aidx"));
    fv_annot_delete(st->doc, st->current_page, idx);
    refresh_annots(st);
    gtk_widget_queue_draw(st->canvas);
    update_status(st, "Deleted annotation (Ctrl+Z to undo)");
}

static const char *annot_type_label(fv_annot_type t) {
    switch (t) {
        case FV_ANNOT_HIGHLIGHT: return "Highlight";
        case FV_ANNOT_UNDERLINE: return "Underline";
        case FV_ANNOT_STRIKEOUT: return "Strikeout";
        case FV_ANNOT_NOTE:      return "Note";
        case FV_ANNOT_FREETEXT:  return "Text";
        case FV_ANNOT_INK:       return "Ink";
        case FV_ANNOT_REDACT:    return "Redact";
        default:                 return "Annot";
    }
}

static void refresh_annots(app_state *st) {
    clear_listbox(st->annot_list);
    if (!st->doc) return;
    fv_annot_info *list = NULL; int n = 0;
    if (fv_get_annots(st->doc, st->current_page, &list, &n) == FV_OK && n > 0) {
        for (int i = 0; i < n; i++) {
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            char buf[200];
            snprintf(buf, sizeof(buf), "%s: %.60s", annot_type_label(list[i].type),
                     (list[i].contents && list[i].contents[0]) ? list[i].contents : "(no text)");
            GtkWidget *lbl = gtk_label_new(buf);
            gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
            gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
            gtk_widget_set_hexpand(lbl, TRUE);
            GtkWidget *del = gtk_button_new_from_icon_name("edit-delete-symbolic");
            gtk_widget_add_css_class(del, "flat");
            g_object_set_data(G_OBJECT(del), "fv-aidx", GINT_TO_POINTER(list[i].index));
            g_signal_connect(del, "clicked", G_CALLBACK(on_del_annot_clicked), st);
            gtk_box_append(GTK_BOX(row), lbl);
            gtk_box_append(GTK_BOX(row), del);
            gtk_list_box_append(GTK_LIST_BOX(st->annot_list), row);
        }
        fv_free_annots(list, n);
    } else {
        GtkWidget *lbl = gtk_label_new("(No annotations on page)");
        gtk_widget_set_margin_top(lbl, 12);
        gtk_list_box_append(GTK_LIST_BOX(st->annot_list), lbl);
    }
}

/* ── Async Streaming Search ────────────────────────────────────── */
typedef struct ui_hit_msg {
    app_state *st;
    bool has_hit;
    fv_search_hit hit;
    bool done;
    int scanned;
} ui_hit_msg;

static gboolean idle_search_msg(gpointer data) {
    ui_hit_msg *m = (ui_hit_msg *)data;
    app_state *st = m->st;
    if (m->has_hit) {
        if (st->search_count == st->search_cap) {
            int nc = st->search_cap ? st->search_cap * 2 : 64;
            st->search_hits = (fv_search_hit *)realloc(st->search_hits, (size_t)nc * sizeof(fv_search_hit));
            st->search_cap = nc;
        }
        st->search_hits[st->search_count++] = m->hit;
        if (st->search_count == 1) {
            st->search_idx = 0;
            jump_to_page(st, m->hit.page, false);
        }
    }
    if (m->done) st->search_done = true;
    char buf[64];
    if (st->search_count > 0)
        snprintf(buf, sizeof(buf), "%d / %d%s", st->search_idx + 1, st->search_count, st->search_done ? "" : "…");
    else
        snprintf(buf, sizeof(buf), st->search_done ? "0 hits" : "searching…");
    gtk_label_set_text(GTK_LABEL(st->find_label), buf);
    gtk_widget_queue_draw(st->canvas);
    free(m);
    return G_SOURCE_REMOVE;
}

static void on_search_hit_cb(fv_doc *doc, const fv_search_hit *hit, bool done, int scanned, void *ud) {
    (void)doc;
    ui_hit_msg *m = (ui_hit_msg *)calloc(1, sizeof(*m));
    m->st = (app_state *)ud;
    m->done = done;
    m->scanned = scanned;
    if (hit) {
        m->has_hit = true;
        m->hit = *hit;
        m->hit.quads = NULL;
        m->hit.quad_count = 0;
    }
    g_idle_add(idle_search_msg, m);
}

static void clear_search(app_state *st) {
    if (st->doc) fv_search_cancel_async(st->doc);
    free(st->search_hits);
    st->search_hits = NULL;
    st->search_count = 0;
    st->search_cap = 0;
    st->search_idx = -1;
    st->search_done = true;
}

static void run_search(app_state *st, bool prev) {
    if (!st->doc) return;
    const char *q = gtk_editable_get_text(GTK_EDITABLE(st->find_entry));
    if (!q || !q[0]) { clear_search(st); gtk_label_set_text(GTK_LABEL(st->find_label), ""); gtk_widget_queue_draw(st->canvas); return; }

    /* If query unchanged and hits exist, cycle next/prev! */
    static char last_q[256] = "";
    if (strcmp(last_q, q) == 0 && st->search_count > 0) {
        if (prev) st->search_idx = (st->search_idx - 1 + st->search_count) % st->search_count;
        else st->search_idx = (st->search_idx + 1) % st->search_count;
        char buf[64];
        snprintf(buf, sizeof(buf), "%d / %d", st->search_idx + 1, st->search_count);
        gtk_label_set_text(GTK_LABEL(st->find_label), buf);
        jump_to_page(st, st->search_hits[st->search_idx].page, false);
        return;
    }

    snprintf(last_q, sizeof(last_q), "%s", q);
    clear_search(st);
    st->search_done = false;
    fv_search_start_async(st->doc, q, false, st->current_page, 1000, on_search_hit_cb, st);
}

/* ── Open / Save / Actions ─────────────────────────────────────── */
static void open_file_path(app_state *st, const char *path, const char *pw) {
    if (!path || !path[0]) return;
    if (st->doc) {
        fv_state_save(st->current_path, st->current_page, st->zoom, st->rotation, st->dark_mode);
        clear_search(st);
        fv_close(st->doc);
        st->doc = NULL;
    }

    st->cfg = fv_default_config();
    if (st->startup_cache_mb > 4) st->cfg.tile_cache_bytes = (size_t)st->startup_cache_mb << 20;
    st->cfg.on_tile_ready = on_tile_ready_cb;
    st->cfg.on_tile_ready_ud = st;

    fv_doc *doc = NULL;
    fv_status res = fv_open(path, pw, &st->cfg, &doc);
    if (res == FV_ERR_PASSWORD) {
        show_prompt(st, "Password Required", "Enter PDF password", true, 3, 0,
                    (fv_rect){0}, (fv_point){0}, path);
        return;
    }
    if (res != FV_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Open failed: %s", fv_status_str(res));
        update_status(st, msg);
        return;
    }

    st->doc = doc;
    snprintf(st->current_path, sizeof(st->current_path), "%s", path);
    int saved_page = 0, saved_rot = 0; float saved_zoom = 1.25f; bool saved_dark = false;
    if (fv_state_load(path, &saved_page, &saved_zoom, &saved_rot, &saved_dark)) {
        st->zoom = (saved_zoom >= 0.25f && saved_zoom <= 5.0f) ? saved_zoom : 1.25f;
        st->rotation = saved_rot;
        st->dark_mode = saved_dark;
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->dark_btn), saved_dark);
    } else {
        st->zoom = 1.25f;
        st->rotation = 0;
    }

    const char *base = strrchr(path, '/');
    char title[300];
    snprintf(title, sizeof(title), "%s — Folvo", base ? base + 1 : path);
    gtk_window_set_title(GTK_WINDOW(st->window), title);

    rebuild_layout(st);
    refresh_outline(st);
    refresh_layers(st);
    jump_to_page(st, saved_page, false);
    if (st->show_perf) update_perf_hud(st);
}

static void on_open_response(GObject *src, GAsyncResult *res, gpointer ud) {
    app_state *st = (app_state *)ud;
    GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (!f) return;
    char *path = g_file_get_path(f);
    if (path) { open_file_path(st, path, NULL); g_free(path); }
    g_object_unref(f);
}

static void action_open(app_state *st) {
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_open(dlg, GTK_WINDOW(st->window), NULL, on_open_response, st);
    g_object_unref(dlg);
}

static void action_save(app_state *st) {
    if (!st->doc) return;
    double ms = 0;
    fv_status res = fv_can_save_incremental(st->doc)
        ? fv_save_incremental(st->doc, &ms)
        : fv_save_as(st->doc, st->current_path, false, false, &ms);
    char msg[128];
    if (res == FV_OK) snprintf(msg, sizeof(msg), "Saved in %.1f ms", ms);
    else snprintf(msg, sizeof(msg), "Save failed: %s", fv_last_error(st->doc));
    update_status(st, msg);
}

static void on_save_as_resp(GObject *src, GAsyncResult *res, gpointer ud) {
    app_state *st = (app_state *)ud;
    GFile *f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (!f) return;
    char *path = g_file_get_path(f);
    if (path) {
        double ms = 0;
        fv_status r = fv_save_as(st->doc, path, true, true, &ms);
        char msg[160];
        if (r == FV_OK) snprintf(msg, sizeof(msg), "Saved optimized unlocked copy in %.1f ms", ms);
        else snprintf(msg, sizeof(msg), "Save As failed: %s", fv_last_error(st->doc));
        update_status(st, msg);
        g_free(path);
    }
    g_object_unref(f);
}

static void action_save_unlocked(app_state *st) {
    if (!st->doc) return;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_save(dlg, GTK_WINDOW(st->window), NULL, on_save_as_resp, st);
    g_object_unref(dlg);
}

static void show_doc_info(app_state *st) {
    if (!st->doc) return;
    fv_doc_info info;
    fv_get_info(st->doc, &info);
    fv_perf_stats ps;
    fv_get_perf_stats(st->doc, &ps);
    char msg[1024];
    snprintf(msg, sizeof(msg),
             "File: %s\nPages: %d\nSize: %.2f MiB\nPDF Version: %.1f\n"
             "Cold Open: %.2f ms\nEncrypted: %s\nCopy Restricted: %s\n"
             "OCR Engine: %s\nRSS Memory: %.1f MiB\nTile Cache: %.1f / %.0f MiB",
             info.path, info.page_count, (double)info.file_size / (1024.0 * 1024.0),
             (double)info.pdf_version / 10.0, info.open_ms,
             info.is_encrypted ? "yes" : "no",
             info.is_copy_restricted ? "yes (bypassed + OCR ready)" : "no",
             fv_ocr_available() ? "Tesseract ready" : "not installed",
             (double)ps.rss_bytes / (1024.0 * 1024.0),
             (double)ps.tile_cache_bytes / (1024.0 * 1024.0),
             (double)ps.tile_cache_budget / (1024.0 * 1024.0));
    GtkAlertDialog *dlg = gtk_alert_dialog_new("Document Properties");
    gtk_alert_dialog_set_detail(dlg, msg);
    gtk_alert_dialog_show(dlg, GTK_WINDOW(st->window));
    g_object_unref(dlg);
}

/* ── Tool / Edit Callbacks ─────────────────────────────────────── */
static void on_tool_toggled(GtkToggleButton *btn, gpointer ud) {
    app_state *st = (app_state *)ud;
    if (!gtk_toggle_button_get_active(btn)) return;
    st->tool = (ui_tool)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "fv-tool"));
}

static void on_dark_toggled(GtkToggleButton *btn, gpointer ud) {
    app_state *st = (app_state *)ud;
    st->dark_mode = gtk_toggle_button_get_active(btn);
    gtk_widget_queue_draw(st->canvas);
}

static void on_sidebar_toggled(GtkToggleButton *btn, gpointer ud) {
    app_state *st = (app_state *)ud;
    gtk_widget_set_visible(st->sidebar, gtk_toggle_button_get_active(btn));
}

static void on_page_entry_activate(GtkEntry *e, gpointer ud) {
    app_state *st = (app_state *)ud;
    int p = atoi(gtk_editable_get_text(GTK_EDITABLE(e)));
    if (p >= 1) jump_to_page(st, p - 1, true);
}

static void on_ocr_page_btn(GSimpleAction *a, GVariant *v, gpointer ud) {
    (void)a; (void)v;
    app_state *st = (app_state *)ud;
    if (!st->doc) return;
    char *txt = NULL; size_t len = 0;
    if (fv_ocr_page(st->doc, st->current_page, 250, "eng", &txt, &len) == FV_OK && txt) {
        copy_text_to_clipboard(st, txt);
        char msg[128];
        snprintf(msg, sizeof(msg), "OCR copied full page %d (%zu chars)", st->current_page + 1, len);
        update_status(st, msg);
        free(txt);
    } else {
        update_status(st, "OCR failed on current page");
    }
}

static void on_edit_action(GSimpleAction *a, GVariant *v, gpointer ud) {
    (void)v;
    app_state *st = (app_state *)ud;
    if (!st->doc) return;
    const char *name = g_action_get_name(G_ACTION(a));
    if (strcmp(name, "rot-cw") == 0) fv_edit_rotate_page(st->doc, st->current_page, 90);
    else if (strcmp(name, "rot-ccw") == 0) fv_edit_rotate_page(st->doc, st->current_page, -90);
    else if (strcmp(name, "del-page") == 0) fv_edit_delete_page(st->doc, st->current_page);
    else if (strcmp(name, "dup-page") == 0) fv_edit_duplicate_page(st->doc, st->current_page, NULL);
    else if (strcmp(name, "blank-page") == 0) fv_edit_insert_blank(st->doc, st->current_page + 1, 612, 792);
    else if (strcmp(name, "flatten") == 0) fv_edit_flatten_annots(st->doc);
    else if (strcmp(name, "undo") == 0) fv_undo(st->doc, NULL);
    else if (strcmp(name, "redo") == 0) fv_redo(st->doc, NULL);
    else if (strcmp(name, "info") == 0) { show_doc_info(st); return; }
    else if (strcmp(name, "save-unlocked") == 0) { action_save_unlocked(st); return; }
    reproj_clear(st);
    rebuild_layout(st);
    refresh_annots(st);
    update_page_indicators(st);
    gtk_widget_queue_draw(st->canvas);
}

/* ── Keyboard Shortcuts ────────────────────────────────────────── */
static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval, guint keycode, GdkModifierType mods, gpointer ud) {
    (void)ctrl; (void)keycode;
    app_state *st = (app_state *)ud;
    bool ctrl_held = (mods & GDK_CONTROL_MASK) != 0;
    bool shift_held = (mods & GDK_SHIFT_MASK) != 0;

    /* Don't hijack typing inside text entries */
    GtkWidget *focus = gtk_window_get_focus(GTK_WINDOW(st->window));
    if (focus && GTK_IS_EDITABLE(focus) && !ctrl_held && keyval != GDK_KEY_Escape) {
        return FALSE;
    }

    if (ctrl_held) {
        if (keyval == GDK_KEY_o || keyval == GDK_KEY_O) { action_open(st); return TRUE; }
        if (keyval == GDK_KEY_s || keyval == GDK_KEY_S) {
            if (shift_held) action_save_unlocked(st); else action_save(st);
            return TRUE;
        }
        if (keyval == GDK_KEY_f || keyval == GDK_KEY_F) {
            gtk_widget_set_visible(st->find_bar, TRUE);
            gtk_widget_grab_focus(st->find_entry);
            return TRUE;
        }
        if (keyval == GDK_KEY_c && st->sel_text && st->sel_text[0]) {
            copy_text_to_clipboard(st, st->sel_text);
            update_status(st, "Copied selected text");
            return TRUE;
        }
        if (keyval == GDK_KEY_g || keyval == GDK_KEY_G) {
            gtk_widget_grab_focus(st->page_entry);
            return TRUE;
        }
        if (keyval == GDK_KEY_z && st->doc) {
            if (shift_held) fv_redo(st->doc, NULL); else fv_undo(st->doc, NULL);
            refresh_annots(st); gtk_widget_queue_draw(st->canvas); return TRUE;
        }
        if (keyval == GDK_KEY_y && st->doc) {
            fv_redo(st->doc, NULL); refresh_annots(st); gtk_widget_queue_draw(st->canvas); return TRUE;
        }
        if (keyval == GDK_KEY_plus || keyval == GDK_KEY_equal) { set_zoom(st, st->zoom * 1.15f); return TRUE; }
        if (keyval == GDK_KEY_minus) { set_zoom(st, st->zoom / 1.15f); return TRUE; }
        if (keyval == GDK_KEY_0) { set_zoom(st, 1.0f); return TRUE; }
        return FALSE;
    }

    GtkAdjustment *vadj = st->vadj;
    double step = 80.0;
    switch (keyval) {
        case GDK_KEY_j: if (vadj) gtk_adjustment_set_value(vadj, gtk_adjustment_get_value(vadj) + step); return TRUE;
        case GDK_KEY_k: if (vadj) gtk_adjustment_set_value(vadj, gtk_adjustment_get_value(vadj) - step); return TRUE;
        case GDK_KEY_space: if (vadj) gtk_adjustment_set_value(vadj, gtk_adjustment_get_value(vadj) + gtk_adjustment_get_page_size(vadj) * 0.85); return TRUE;
        case GDK_KEY_b: if (vadj) gtk_adjustment_set_value(vadj, gtk_adjustment_get_value(vadj) - gtk_adjustment_get_page_size(vadj) * 0.85); return TRUE;
        case GDK_KEY_g: jump_to_page(st, 0, true); return TRUE;
        case GDK_KEY_G: if (st->doc) jump_to_page(st, fv_page_count(st->doc) - 1, true); return TRUE;
        case GDK_KEY_plus: case GDK_KEY_equal: set_zoom(st, st->zoom * 1.15f); return TRUE;
        case GDK_KEY_minus: set_zoom(st, st->zoom / 1.15f); return TRUE;
        case GDK_KEY_w: fit_width(st); return TRUE;
        case GDK_KEY_p: fit_page(st); return TRUE;
        case GDK_KEY_i:
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->dark_btn), !st->dark_mode);
            return TRUE;
        case GDK_KEY_r: st->rotation = (st->rotation + 90) % 360; rebuild_layout(st); gtk_widget_queue_draw(st->canvas); return TRUE;
        case GDK_KEY_R: st->rotation = (st->rotation + 270) % 360; rebuild_layout(st); gtk_widget_queue_draw(st->canvas); return TRUE;
        case GDK_KEY_bracketleft: history_back(st); return TRUE;
        case GDK_KEY_Tab:
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(st->sidebar_btn),
                                         !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(st->sidebar_btn)));
            return TRUE;
        case GDK_KEY_F12:
            st->show_perf = !st->show_perf;
            update_perf_hud(st);
            return TRUE;
        case GDK_KEY_Escape:
            gtk_widget_set_visible(st->find_bar, FALSE);
            clear_search(st);
            gtk_widget_queue_draw(st->canvas);
            return TRUE;
        default: return FALSE;
    }
}

static void on_open_clicked(GtkButton *b, gpointer ud) { (void)b; action_open((app_state *)ud); }
static void on_save_clicked(GtkButton *b, gpointer ud) { (void)b; action_save((app_state *)ud); }
static void on_prev_clicked(GtkButton *b, gpointer ud) { (void)b; app_state *st = ud; jump_to_page(st, st->current_page - 1, false); }
static void on_next_clicked(GtkButton *b, gpointer ud) { (void)b; app_state *st = ud; jump_to_page(st, st->current_page + 1, false); }
static void on_zin_clicked(GtkButton *b, gpointer ud)  { (void)b; app_state *st = ud; set_zoom(st, st->zoom * 1.15f); }
static void on_zout_clicked(GtkButton *b, gpointer ud) { (void)b; app_state *st = ud; set_zoom(st, st->zoom / 1.15f); }
static void on_fitw_clicked(GtkButton *b, gpointer ud) { (void)b; fit_width((app_state *)ud); }
static void on_fitp_clicked(GtkButton *b, gpointer ud) { (void)b; fit_page((app_state *)ud); }
static void on_find_toggle(GtkButton *b, gpointer ud) {
    (void)b;
    app_state *st = ud;
    bool vis = !gtk_widget_get_visible(st->find_bar);
    gtk_widget_set_visible(st->find_bar, vis);
    if (vis) gtk_widget_grab_focus(st->find_entry);
}
static void on_find_next(GtkWidget *w, gpointer ud) { (void)w; run_search((app_state *)ud, false); }
static void on_find_prev(GtkButton *b, gpointer ud) { (void)b; run_search((app_state *)ud, true); }
static void on_scroll_changed(GtkAdjustment *adj, gpointer ud) {
    (void)adj;
    app_state *st = (app_state *)ud;
    if (st->canvas) gtk_widget_queue_draw(st->canvas);
}

static void on_canvas_resize(GtkDrawingArea *area, int width, int height, gpointer ud) {
    (void)area; (void)width; (void)height;
    app_state *st = (app_state *)ud;
    update_scroll_adjustments(st);
}

static void on_pointer_motion(GtkEventControllerMotion *ctrl, double x, double y, gpointer ud) {
    (void)ctrl;
    app_state *st = (app_state *)ud;
    st->mouse_x = x;
    st->mouse_y = y;
    st->has_mouse = true;
}

static gboolean on_zoom_settled(gpointer ud) {
    app_state *st = (app_state *)ud;
    st->zoom_timer_id = 0;
    st->zoom_settling = false;
    if (st->canvas && GTK_IS_WIDGET(st->canvas)) {
        gtk_widget_queue_draw(st->canvas);
    }
    return G_SOURCE_REMOVE;
}

static gboolean on_wheel_scroll(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer ud) {
    app_state *st = (app_state *)ud;
    GdkModifierType state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(ctrl));
    if (state & GDK_CONTROL_MASK) {
        double vw = (double)gtk_widget_get_width(st->canvas);
        double vh = (double)gtk_widget_get_height(st->canvas);
        double ax = st->has_mouse ? st->mouse_x : vw * 0.5;
        double ay = st->has_mouse ? st->mouse_y : vh * 0.5;
        float factor = (float)pow(1.12, -dy);
        if (factor < 0.7f) factor = 0.7f;
        if (factor > 1.4f) factor = 1.4f;
        /* Smooth zero-CPU-spike zoom: only reproject cached surfaces while scrolling,
         * then queue crisp 1:1 tiles ONCE 110ms after the wheel stops! */
        st->zoom_settling = true;
        if (st->zoom_timer_id) g_source_remove(st->zoom_timer_id);
        st->zoom_timer_id = g_timeout_add(110, on_zoom_settled, st);
        set_zoom_at(st, st->zoom * factor, ax, ay);
        return TRUE;
    }
    if (st->vadj && fabs(dy) > 0.001) {
        gtk_adjustment_set_value(st->vadj, gtk_adjustment_get_value(st->vadj) + dy * 64.0);
    }
    if (st->hadj && fabs(dx) > 0.001) {
        gtk_adjustment_set_value(st->hadj, gtk_adjustment_get_value(st->hadj) + dx * 64.0);
    }
    return TRUE;
}

static gboolean on_window_close(GtkWindow *w, gpointer ud) {
    (void)w;
    app_state *st = (app_state *)ud;
    if (st->zoom_timer_id) {
        g_source_remove(st->zoom_timer_id);
        st->zoom_timer_id = 0;
    }
    st->zoom_settling = false;
    reproj_clear(st);
    if (st->doc) {
        fv_state_save(st->current_path, st->current_page, st->zoom, st->rotation, st->dark_mode);
        clear_search(st);
        fv_render_begin_frame(st->doc); /* immediately mark queued jobs stale so shutdown is fast */
        fv_close(st->doc);
        st->doc = NULL;
    }
    return FALSE; /* CRITICAL: FALSE allows GTK4 to destroy the window and exit cleanly! */
}

static void register_actions(app_state *st) {
    const char *names[] = {"rot-cw", "rot-ccw", "del-page", "dup-page", "blank-page",
                           "flatten", "undo", "redo", "info", "save-unlocked", NULL};
    for (int i = 0; names[i]; i++) {
        GSimpleAction *act = g_simple_action_new(names[i], NULL);
        g_signal_connect(act, "activate", G_CALLBACK(on_edit_action), st);
        g_action_map_add_action(G_ACTION_MAP(st->window), G_ACTION(act));
    }
    GSimpleAction *ocr_act = g_simple_action_new("ocr-page", NULL);
    g_signal_connect(ocr_act, "activate", G_CALLBACK(on_ocr_page_btn), st);
    g_action_map_add_action(G_ACTION_MAP(st->window), G_ACTION(ocr_act));
}

static void on_activate(GtkApplication *app, gpointer ud) {
    app_state *st = (app_state *)ud;
    st->app = app;
    st->zoom = 1.25f;
    st->tile_size = 512;
    st->show_perf = st->startup_perf;

    GtkWidget *win = gtk_application_window_new(app);
    st->window = win;
    gtk_window_set_title(GTK_WINDOW(win), "Folvo");
    gtk_window_set_default_size(GTK_WINDOW(win), 1180, 820);
    g_signal_connect(win, "close-request", G_CALLBACK(on_window_close), st);
    register_actions(st);

    /* Minimal, crisp headerbar */
    GtkWidget *hb = gtk_header_bar_new();
    gtk_window_set_titlebar(GTK_WINDOW(win), hb);

    st->sidebar_btn = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(st->sidebar_btn), "sidebar-show-symbolic");
    gtk_widget_set_tooltip_text(st->sidebar_btn, "Sidebar (Tab)");
    g_signal_connect(st->sidebar_btn, "toggled", G_CALLBACK(on_sidebar_toggled), st);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), st->sidebar_btn);

    GtkWidget *open_btn = gtk_button_new_from_icon_name("document-open-symbolic");
    gtk_widget_set_tooltip_text(open_btn, "Open (Ctrl+O)");
    g_signal_connect(open_btn, "clicked", G_CALLBACK(on_open_clicked), st);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), open_btn);

    GtkWidget *save_btn = gtk_button_new_from_icon_name("document-save-symbolic");
    gtk_widget_set_tooltip_text(save_btn, "Incremental Save (Ctrl+S)");
    g_signal_connect(save_btn, "clicked", G_CALLBACK(on_save_clicked), st);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), save_btn);

    /* Page controls */
    GtkWidget *prev_btn = gtk_button_new_from_icon_name("go-up-symbolic");
    g_signal_connect(prev_btn, "clicked", G_CALLBACK(on_prev_clicked), st);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), prev_btn);

    st->page_entry = gtk_entry_new();
    gtk_entry_set_max_length(GTK_ENTRY(st->page_entry), 8);
    gtk_editable_set_width_chars(GTK_EDITABLE(st->page_entry), 4);
    gtk_editable_set_text(GTK_EDITABLE(st->page_entry), "0");
    g_signal_connect(st->page_entry, "activate", G_CALLBACK(on_page_entry_activate), st);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), st->page_entry);

    st->page_total_label = gtk_label_new("/ 0");
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), st->page_total_label);

    GtkWidget *next_btn = gtk_button_new_from_icon_name("go-down-symbolic");
    g_signal_connect(next_btn, "clicked", G_CALLBACK(on_next_clicked), st);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hb), next_btn);

    /* Right side: zoom, dark, find, menu */
    GMenu *menu = g_menu_new();
    GMenu *page_sec = g_menu_new();
    g_menu_append(page_sec, "Rotate Page CW", "win.rot-cw");
    g_menu_append(page_sec, "Rotate Page CCW", "win.rot-ccw");
    g_menu_append(page_sec, "Duplicate Page", "win.dup-page");
    g_menu_append(page_sec, "Insert Blank Page", "win.blank-page");
    g_menu_append(page_sec, "Delete Page", "win.del-page");
    g_menu_append_section(menu, "Pages", G_MENU_MODEL(page_sec));
    GMenu *doc_sec = g_menu_new();
    g_menu_append(doc_sec, "OCR Full Current Page → Clipboard", "win.ocr-page");
    g_menu_append(doc_sec, "Undo Annotation (Ctrl+Z)", "win.undo");
    g_menu_append(doc_sec, "Redo Annotation (Ctrl+Y)", "win.redo");
    g_menu_append(doc_sec, "Flatten Annotations", "win.flatten");
    g_menu_append(doc_sec, "Save Unlocked / Optimized Copy…", "win.save-unlocked");
    g_menu_append(doc_sec, "Document Properties…", "win.info");
    g_menu_append_section(menu, "Tools & File", G_MENU_MODEL(doc_sec));

    GtkWidget *menu_btn = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu_btn), "open-menu-symbolic");
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(menu_btn), G_MENU_MODEL(menu));
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), menu_btn);
    g_object_unref(page_sec); g_object_unref(doc_sec); g_object_unref(menu);

    GtkWidget *find_btn = gtk_button_new_from_icon_name("system-search-symbolic");
    gtk_widget_set_tooltip_text(find_btn, "Find (Ctrl+F)");
    g_signal_connect(find_btn, "clicked", G_CALLBACK(on_find_toggle), st);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), find_btn);

    st->dark_btn = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(st->dark_btn), "weather-clear-night-symbolic");
    gtk_widget_set_tooltip_text(st->dark_btn, "Dark Reading Mode (i)");
    g_signal_connect(st->dark_btn, "toggled", G_CALLBACK(on_dark_toggled), st);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), st->dark_btn);

    GtkWidget *fitp = gtk_button_new_with_label("Fit P");
    g_signal_connect(fitp, "clicked", G_CALLBACK(on_fitp_clicked), st);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), fitp);

    GtkWidget *fitw = gtk_button_new_with_label("Fit W");
    g_signal_connect(fitw, "clicked", G_CALLBACK(on_fitw_clicked), st);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), fitw);

    GtkWidget *zin = gtk_button_new_from_icon_name("zoom-in-symbolic");
    g_signal_connect(zin, "clicked", G_CALLBACK(on_zin_clicked), st);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), zin);

    st->zoom_label = gtk_label_new("125%");
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), st->zoom_label);

    GtkWidget *zout = gtk_button_new_from_icon_name("zoom-out-symbolic");
    g_signal_connect(zout, "clicked", G_CALLBACK(on_zout_clicked), st);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), zout);

    /* Main vertical stack: tool strip, find bar, paned view, status/perf */
    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    GtkWidget *tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_margin_start(tools, 8); gtk_widget_set_margin_end(tools, 8);
    gtk_widget_set_margin_top(tools, 3); gtk_widget_set_margin_bottom(tools, 3);
    const char *tlabels[8] = {"Select", "OCR Copy", "Highlight", "Underline", "Note", "Text", "Ink", "Redact"};
    GtkWidget *group_root = NULL;
    for (int i = 0; i < 8; i++) {
        GtkWidget *tb = gtk_toggle_button_new_with_label(tlabels[i]);
        gtk_widget_add_css_class(tb, "flat");
        if (group_root) gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(tb), GTK_TOGGLE_BUTTON(group_root));
        else { group_root = tb; gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(tb), TRUE); }
        g_object_set_data(G_OBJECT(tb), "fv-tool", GINT_TO_POINTER(i));
        g_signal_connect(tb, "toggled", G_CALLBACK(on_tool_toggled), st);
        st->tool_btns[i] = tb;
        gtk_box_append(GTK_BOX(tools), tb);
    }
    gtk_box_append(GTK_BOX(vbox), tools);

    /* Collapsible find bar */
    st->find_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(st->find_bar, 8); gtk_widget_set_margin_end(st->find_bar, 8);
    gtk_widget_set_margin_top(st->find_bar, 3); gtk_widget_set_margin_bottom(st->find_bar, 3);
    st->find_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(st->find_entry), "Find in document…");
    gtk_widget_set_hexpand(st->find_entry, TRUE);
    g_signal_connect(st->find_entry, "activate", G_CALLBACK(on_find_next), st);
    GtkWidget *fprev = gtk_button_new_from_icon_name("go-previous-symbolic");
    g_signal_connect(fprev, "clicked", G_CALLBACK(on_find_prev), st);
    GtkWidget *fnext = gtk_button_new_from_icon_name("go-next-symbolic");
    g_signal_connect(fnext, "clicked", G_CALLBACK(on_find_next), st);
    st->find_label = gtk_label_new("");
    gtk_box_append(GTK_BOX(st->find_bar), st->find_entry);
    gtk_box_append(GTK_BOX(st->find_bar), fprev);
    gtk_box_append(GTK_BOX(st->find_bar), fnext);
    gtk_box_append(GTK_BOX(st->find_bar), st->find_label);
    gtk_widget_set_visible(st->find_bar, FALSE);
    gtk_box_append(GTK_BOX(vbox), st->find_bar);

    /* Paned: sidebar + scroll canvas */
    st->paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_vexpand(st->paned, TRUE);
    gtk_paned_set_position(GTK_PANED(st->paned), 240);

    st->sidebar = gtk_notebook_new();
    gtk_widget_set_size_request(st->sidebar, 210, -1);
    st->outline_list = gtk_list_box_new();
    g_signal_connect(st->outline_list, "row-activated", G_CALLBACK(on_outline_row_activated), st);
    GtkWidget *ol_sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(ol_sc), st->outline_list);
    gtk_notebook_append_page(GTK_NOTEBOOK(st->sidebar), ol_sc, gtk_label_new("Outline"));

    st->annot_list = gtk_list_box_new();
    GtkWidget *an_sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(an_sc), st->annot_list);
    gtk_notebook_append_page(GTK_NOTEBOOK(st->sidebar), an_sc, gtk_label_new("Notes"));

    st->layer_list = gtk_list_box_new();
    GtkWidget *ly_sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(ly_sc), st->layer_list);
    gtk_notebook_append_page(GTK_NOTEBOOK(st->sidebar), ly_sc, gtk_label_new("Layers"));

    gtk_widget_set_visible(st->sidebar, FALSE);
    gtk_paned_set_start_child(GTK_PANED(st->paned), st->sidebar);

    st->scroll = gtk_grid_new();
    gtk_widget_set_hexpand(st->scroll, TRUE);
    gtk_widget_set_vexpand(st->scroll, TRUE);

    st->vadj = gtk_adjustment_new(0.0, 0.0, 1000.0, 48.0, 500.0, 600.0);
    st->hadj = gtk_adjustment_new(0.0, 0.0, 1000.0, 48.0, 500.0, 900.0);
    g_signal_connect(st->vadj, "value-changed", G_CALLBACK(on_scroll_changed), st);
    g_signal_connect(st->hadj, "value-changed", G_CALLBACK(on_scroll_changed), st);

    st->canvas = gtk_drawing_area_new();
    gtk_widget_set_hexpand(st->canvas, TRUE);
    gtk_widget_set_vexpand(st->canvas, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(st->canvas), on_canvas_draw, st, NULL);
    g_signal_connect(st->canvas, "resize", G_CALLBACK(on_canvas_resize), st);

    st->vscrollbar = gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL, st->vadj);
    st->hscrollbar = gtk_scrollbar_new(GTK_ORIENTATION_HORIZONTAL, st->hadj);
    gtk_widget_set_visible(st->hscrollbar, FALSE);

    gtk_grid_attach(GTK_GRID(st->scroll), st->canvas, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(st->scroll), st->vscrollbar, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(st->scroll), st->hscrollbar, 0, 1, 1, 1);

    GtkEventController *wheel = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    g_signal_connect(wheel, "scroll", G_CALLBACK(on_wheel_scroll), st);
    gtk_widget_add_controller(st->canvas, wheel);

    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(on_pointer_motion), st);
    gtk_widget_add_controller(st->canvas, motion);

    gtk_paned_set_end_child(GTK_PANED(st->paned), st->scroll);
    gtk_box_append(GTK_BOX(vbox), st->paned);

    /* Thin status bar + optional F12 perf HUD */
    GtkWidget *sbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_start(sbar, 10); gtk_widget_set_margin_end(sbar, 10);
    gtk_widget_set_margin_top(sbar, 2); gtk_widget_set_margin_bottom(sbar, 2);
    st->status_label = gtk_label_new("Open a PDF (Ctrl+O)");
    gtk_label_set_xalign(GTK_LABEL(st->status_label), 0.0f);
    gtk_widget_set_hexpand(st->status_label, TRUE);
    st->perf_label = gtk_label_new("");
    gtk_widget_set_visible(st->perf_label, FALSE);
    gtk_box_append(GTK_BOX(sbar), st->status_label);
    gtk_box_append(GTK_BOX(sbar), st->perf_label);
    gtk_box_append(GTK_BOX(vbox), sbar);

    /* Gestures & keys */
    GtkGesture *drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), st);
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), st);
    g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), st);
    gtk_widget_add_controller(st->canvas, GTK_EVENT_CONTROLLER(drag));

    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), st);
    gtk_widget_add_controller(win, keys);

    gtk_window_set_child(GTK_WINDOW(win), vbox);
    gtk_window_present(GTK_WINDOW(win));

    if (st->startup_file[0]) {
        open_file_path(st, st->startup_file, st->startup_pw[0] ? st->startup_pw : NULL);
    }
}

int main(int argc, char **argv) {
    app_state *st = (app_state *)calloc(1, sizeof(*st));
    atomic_init(&st->redraw_pending, false);
    st->sel_page = -1;
    st->search_idx = -1;
    st->search_done = true;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--perf") == 0) st->startup_perf = true;
        else if (strcmp(argv[i], "--cache-mb") == 0 && i + 1 < argc) st->startup_cache_mb = atoi(argv[++i]);
        else if (strcmp(argv[i], "--pw") == 0 && i + 1 < argc) snprintf(st->startup_pw, sizeof(st->startup_pw), "%s", argv[++i]);
        else if (argv[i][0] != '-' && !st->startup_file[0]) snprintf(st->startup_file, sizeof(st->startup_file), "%s", argv[i]);
    }

    GtkApplication *app = gtk_application_new("dev.folvo.app", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), st);
    int rc = g_application_run(G_APPLICATION(app), 0, NULL);
    g_object_unref(app);
    free(st->page_y); free(st->page_h); free(st->page_w);
    free(st->sel_quads); free(st->sel_text); free(st->ink_pts); free(st->search_hits);
    free(st);
    return rc;
}
