#include "folvo_internal.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    UNDO_ADD = 1,
    UNDO_DELETE = 2,
    UNDO_SET_CONTENTS = 3,
};

static fv_annot_type from_mupdf_type(enum pdf_annot_type t) {
    switch (t) {
        case PDF_ANNOT_HIGHLIGHT:  return FV_ANNOT_HIGHLIGHT;
        case PDF_ANNOT_UNDERLINE:  return FV_ANNOT_UNDERLINE;
        case PDF_ANNOT_STRIKE_OUT: return FV_ANNOT_STRIKEOUT;
        case PDF_ANNOT_TEXT:       return FV_ANNOT_NOTE;
        case PDF_ANNOT_FREE_TEXT:  return FV_ANNOT_FREETEXT;
        case PDF_ANNOT_INK:        return FV_ANNOT_INK;
        case PDF_ANNOT_REDACT:     return FV_ANNOT_REDACT;
        default:                   return FV_ANNOT_OTHER;
    }
}

static enum pdf_annot_type to_mupdf_type(fv_annot_type t) {
    switch (t) {
        case FV_ANNOT_HIGHLIGHT: return PDF_ANNOT_HIGHLIGHT;
        case FV_ANNOT_UNDERLINE: return PDF_ANNOT_UNDERLINE;
        case FV_ANNOT_STRIKEOUT: return PDF_ANNOT_STRIKE_OUT;
        case FV_ANNOT_NOTE:      return PDF_ANNOT_TEXT;
        case FV_ANNOT_FREETEXT:  return PDF_ANNOT_FREE_TEXT;
        case FV_ANNOT_INK:       return PDF_ANNOT_INK;
        case FV_ANNOT_REDACT:    return PDF_ANNOT_REDACT;
        default:                 return PDF_ANNOT_TEXT;
    }
}

static void undo_node_free(fv_undo_node *n) {
    if (!n) return;
    free(n->quads);
    free(n->pts);
    free(n->contents);
    free(n->prev_contents);
    free(n->snapshot_json);
    free(n->pdf_bytes);
    memset(n, 0, sizeof(*n));
}

void fv_undo_init(fv_undo_stack *u) {
    memset(u, 0, sizeof(*u));
}

void fv_undo_clear(fv_undo_stack *u) {
    for (int i = 0; i < u->undo_count; i++) undo_node_free(&u->undo_items[i]);
    for (int i = 0; i < u->redo_count; i++) undo_node_free(&u->redo_items[i]);
    u->undo_count = 0;
    u->redo_count = 0;
}

void fv_undo_destroy(fv_undo_stack *u) {
    fv_undo_clear(u);
    free(u->undo_items);
    free(u->redo_items);
    memset(u, 0, sizeof(*u));
}

static void undo_push_to(fv_undo_node **arr, int *count, int *cap, fv_undo_node node) {
    if (*count == *cap) {
        int nc = *cap ? *cap * 2 : 32;
        fv_undo_node *na = (fv_undo_node *)realloc(*arr, (size_t)nc * sizeof(*na));
        if (!na) {
            undo_node_free(&node);
            return;
        }
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*count)++] = node;
}

static void push_undo(fv_doc *doc, fv_undo_node node) {
    pthread_mutex_lock(&doc->undo_mu);
    /* New mutation invalidates redo stack */
    for (int i = 0; i < doc->undo.redo_count; i++) undo_node_free(&doc->undo.redo_items[i]);
    doc->undo.redo_count = 0;
    undo_push_to(&doc->undo.undo_items, &doc->undo.undo_count, &doc->undo.undo_cap, node);
    pthread_mutex_unlock(&doc->undo_mu);
}

static pdf_annot *find_annot_by_index(fz_context *ctx, pdf_page *page, int idx) {
    int i = 0;
    for (pdf_annot *a = pdf_first_annot(ctx, page); a; a = pdf_next_annot(ctx, a), i++) {
        if (i == idx) return a;
    }
    return NULL;
}

static int count_annots(fz_context *ctx, pdf_page *page) {
    int i = 0;
    for (pdf_annot *a = pdf_first_annot(ctx, page); a; a = pdf_next_annot(ctx, a)) i++;
    return i;
}

fv_status fv_get_annots(fv_doc *doc, int page, fv_annot_info **out, int *out_count) {
    if (!doc || !out || !out_count) return FV_ERR_IO;
    *out = NULL;
    *out_count = 0;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_OK;
    }

    pdf_page *p = NULL;
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        int n = count_annots(doc->ctx, p);
        if (n > 0) {
            fv_annot_info *arr = (fv_annot_info *)calloc((size_t)n, sizeof(*arr));
            int i = 0;
            for (pdf_annot *a = pdf_first_annot(doc->ctx, p); a; a = pdf_next_annot(doc->ctx, a), i++) {
                arr[i].index = i;
                arr[i].type = from_mupdf_type(pdf_annot_type(doc->ctx, a));
                fz_rect r = fz_empty_rect;
                fz_try(doc->ctx) {
                    r = pdf_annot_has_rect(doc->ctx, a) ? pdf_annot_rect(doc->ctx, a) : pdf_bound_annot(doc->ctx, a);
                } fz_catch(doc->ctx) { r = fz_empty_rect; }
                arr[i].rect = (fv_rect){r.x0, r.y0, r.x1, r.y1};
                int cn = 0;
                float col[4] = {1.0f, 0.92f, 0.23f, 1.0f};
                fz_try(doc->ctx) { pdf_annot_color(doc->ctx, a, &cn, col); } fz_catch(doc->ctx) { cn = 0; }
                if (cn >= 3) {
                    arr[i].color[0] = col[0];
                    arr[i].color[1] = col[1];
                    arr[i].color[2] = col[2];
                } else if (cn == 1) {
                    arr[i].color[0] = arr[i].color[1] = arr[i].color[2] = col[0];
                } else {
                    arr[i].color[0] = 1.0f; arr[i].color[1] = 0.9f; arr[i].color[2] = 0.2f;
                }
                fz_try(doc->ctx) { arr[i].opacity = pdf_annot_opacity(doc->ctx, a); } fz_catch(doc->ctx) { arr[i].opacity = 1.0f; }
                fz_try(doc->ctx) { arr[i].border_width = pdf_annot_has_border(doc->ctx, a) ? pdf_annot_border_width(doc->ctx, a) : 1.0f; } fz_catch(doc->ctx) { arr[i].border_width = 1.0f; }
                const char *c = NULL;
                fz_try(doc->ctx) { c = pdf_annot_contents(doc->ctx, a); } fz_catch(doc->ctx) { c = NULL; }
                arr[i].contents = strdup(c ? c : "");
                const char *au = NULL;
                fz_try(doc->ctx) { au = pdf_annot_has_author(doc->ctx, a) ? pdf_annot_author(doc->ctx, a) : NULL; } fz_catch(doc->ctx) { au = NULL; }
                arr[i].author = strdup(au ? au : "");
                arr[i].subject = strdup("");
            }
            *out = arr;
            *out_count = n;
        }
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return FV_OK;
}

void fv_free_annots(fv_annot_info *list, int count) {
    if (!list) return;
    for (int i = 0; i < count; i++) {
        free(list[i].contents);
        free(list[i].author);
        free(list[i].subject);
    }
    free(list);
}

static fv_status add_markup_internal(fv_doc *doc, int page, fv_annot_type type,
                                     const fv_quad *quads, int quad_count,
                                     const float color[3], const char *contents,
                                     int *out_index, bool record_undo) {
    if (!doc || !quads || quad_count <= 0) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    float def_col[3] = {1.0f, 0.92f, 0.23f};
    if (type == FV_ANNOT_UNDERLINE) { def_col[0] = 0.1f; def_col[1] = 0.55f; def_col[2] = 0.95f; }
    if (type == FV_ANNOT_STRIKEOUT) { def_col[0] = 0.9f; def_col[1] = 0.2f; def_col[2] = 0.2f; }
    const float *c = color ? color : def_col;

    fz_quad *fq = (fz_quad *)malloc((size_t)quad_count * sizeof(fz_quad));
    if (!fq) return FV_ERR_MEMORY;
    fz_rect bounds = fz_empty_rect;
    for (int i = 0; i < quad_count; i++) {
        fq[i].ul = fz_make_point(quads[i].ulx, quads[i].uly);
        fq[i].ur = fz_make_point(quads[i].urx, quads[i].ury);
        fq[i].ll = fz_make_point(quads[i].llx, quads[i].lly);
        fq[i].lr = fz_make_point(quads[i].lrx, quads[i].lry);
        fz_rect qr = fz_rect_from_quad(fq[i]);
        bounds = fz_union_rect(bounds, qr);
    }

    int idx = -1;
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        free(fq);
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_UNSUPPORTED;
    }
    pdf_page *p = NULL;
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = pdf_create_annot(doc->ctx, p, to_mupdf_type(type));
        (void)bounds;
        pdf_set_annot_quad_points(doc->ctx, a, quad_count, fq);
        pdf_set_annot_color(doc->ctx, a, 3, c);
        if (type == FV_ANNOT_HIGHLIGHT) pdf_set_annot_opacity(doc->ctx, a, 0.35f);
        if (contents && contents[0]) pdf_set_annot_contents(doc->ctx, a, contents);
        pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
        pdf_update_annot(doc->ctx, a);
        idx = count_annots(doc->ctx, p) - 1;
        doc->is_dirty = true;
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    free(fq);

    if (st == FV_OK) {
        if (out_index) *out_index = idx;
        if (record_undo) {
            fv_undo_node u = {0};
            u.kind = UNDO_ADD;
            u.page = page;
            u.annot_index = idx;
            u.annot_type = type;
            u.quads = (fv_quad *)malloc((size_t)quad_count * sizeof(fv_quad));
            if (u.quads) memcpy(u.quads, quads, (size_t)quad_count * sizeof(fv_quad));
            u.quad_count = quad_count;
            memcpy(u.color, c, sizeof(u.color));
            if (contents) u.contents = strdup(contents);
            push_undo(doc, u);
        }
        fv_invalidate_page(doc, page);
    }
    return st;
}

fv_status fv_annot_add_markup(fv_doc *doc, int page, fv_annot_type type,
                              const fv_quad *quads, int quad_count,
                              const float color[3], const char *contents,
                              int *out_index) {
    return add_markup_internal(doc, page, type, quads, quad_count, color, contents, out_index, true);
}

static fv_status add_note_internal(fv_doc *doc, int page, fv_point pos,
                                   const float color[3], const char *contents,
                                   int *out_index, bool record_undo) {
    if (!doc) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    float def_col[3] = {1.0f, 0.80f, 0.15f};
    const float *c = color ? color : def_col;
    fz_rect r = {pos.x, pos.y, pos.x + 24.0f, pos.y + 24.0f};
    int idx = -1;
    fv_status st = FV_OK;

    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = pdf_create_annot(doc->ctx, p, PDF_ANNOT_TEXT);
        pdf_set_annot_rect(doc->ctx, a, r);
        pdf_set_annot_color(doc->ctx, a, 3, c);
        if (contents) pdf_set_annot_contents(doc->ctx, a, contents);
        pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
        pdf_update_annot(doc->ctx, a);
        idx = count_annots(doc->ctx, p) - 1;
        doc->is_dirty = true;
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        if (out_index) *out_index = idx;
        if (record_undo) {
            fv_undo_node u = {0};
            u.kind = UNDO_ADD;
            u.page = page;
            u.annot_index = idx;
            u.annot_type = FV_ANNOT_NOTE;
            u.rect = (fv_rect){r.x0, r.y0, r.x1, r.y1};
            memcpy(u.color, c, sizeof(u.color));
            if (contents) u.contents = strdup(contents);
            push_undo(doc, u);
        }
        fv_invalidate_page(doc, page);
    }
    return st;
}

fv_status fv_annot_add_note(fv_doc *doc, int page, fv_point pos,
                            const float color[3], const char *contents,
                            int *out_index) {
    return add_note_internal(doc, page, pos, color, contents, out_index, true);
}

static fv_status add_freetext_internal(fv_doc *doc, int page, fv_rect rect,
                                       const char *text, float font_size,
                                       const float color[3], int *out_index, bool record_undo) {
    if (!doc || !text) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;
    if (font_size < 6.0f) font_size = 12.0f;
    float def_col[3] = {0.05f, 0.05f, 0.1f};
    const float *c = color ? color : def_col;
    fz_rect r = {rect.x0, rect.y0, rect.x1, rect.y1};
    int idx = -1;
    fv_status st = FV_OK;

    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = pdf_create_annot(doc->ctx, p, PDF_ANNOT_FREE_TEXT);
        pdf_set_annot_rect(doc->ctx, a, r);
        pdf_set_annot_contents(doc->ctx, a, text);
        pdf_set_annot_default_appearance(doc->ctx, a, "Helv", font_size, 3, c);
        if (pdf_annot_has_border(doc->ctx, a)) pdf_set_annot_border_width(doc->ctx, a, 0.5f);
        float bg[3] = {1.0f, 1.0f, 0.94f};
        if (pdf_annot_has_interior_color(doc->ctx, a)) pdf_set_annot_interior_color(doc->ctx, a, 3, bg);
        pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
        pdf_update_annot(doc->ctx, a);
        idx = count_annots(doc->ctx, p) - 1;
        doc->is_dirty = true;
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        if (out_index) *out_index = idx;
        if (record_undo) {
            fv_undo_node u = {0};
            u.kind = UNDO_ADD;
            u.page = page;
            u.annot_index = idx;
            u.annot_type = FV_ANNOT_FREETEXT;
            u.rect = rect;
            u.font_size = font_size;
            memcpy(u.color, c, sizeof(u.color));
            u.contents = strdup(text);
            push_undo(doc, u);
        }
        fv_invalidate_page(doc, page);
    }
    return st;
}

fv_status fv_annot_add_freetext(fv_doc *doc, int page, fv_rect rect,
                                const char *text, float font_size,
                                const float color[3], int *out_index) {
    return add_freetext_internal(doc, page, rect, text, font_size, color, out_index, true);
}

static fv_status add_ink_internal(fv_doc *doc, int page,
                                  const fv_point *pts, int pt_count,
                                  const float color[3], float width,
                                  int *out_index, bool record_undo) {
    if (!doc || !pts || pt_count < 2) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;
    if (width < 0.5f) width = 2.0f;
    float def_col[3] = {0.88f, 0.12f, 0.18f};
    const float *c = color ? color : def_col;

    fz_point *fp = (fz_point *)malloc((size_t)pt_count * sizeof(fz_point));
    if (!fp) return FV_ERR_MEMORY;
    fz_rect bounds = {pts[0].x, pts[0].y, pts[0].x, pts[0].y};
    for (int i = 0; i < pt_count; i++) {
        fp[i] = fz_make_point(pts[i].x, pts[i].y);
        if (pts[i].x < bounds.x0) bounds.x0 = pts[i].x;
        if (pts[i].y < bounds.y0) bounds.y0 = pts[i].y;
        if (pts[i].x > bounds.x1) bounds.x1 = pts[i].x;
        if (pts[i].y > bounds.y1) bounds.y1 = pts[i].y;
    }
    bounds.x0 -= width * 2; bounds.y0 -= width * 2;
    bounds.x1 += width * 2; bounds.y1 += width * 2;

    int idx = -1;
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { free(fp); pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = pdf_create_annot(doc->ctx, p, PDF_ANNOT_INK);
        if (pdf_annot_has_rect(doc->ctx, a)) pdf_set_annot_rect(doc->ctx, a, bounds);
        pdf_add_annot_ink_list(doc->ctx, a, pt_count, fp);
        pdf_set_annot_color(doc->ctx, a, 3, c);
        pdf_set_annot_border_width(doc->ctx, a, width);
        pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
        pdf_update_annot(doc->ctx, a);
        idx = count_annots(doc->ctx, p) - 1;
        doc->is_dirty = true;
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    free(fp);

    if (st == FV_OK) {
        if (out_index) *out_index = idx;
        if (record_undo) {
            fv_undo_node u = {0};
            u.kind = UNDO_ADD;
            u.page = page;
            u.annot_index = idx;
            u.annot_type = FV_ANNOT_INK;
            u.stroke_w = width;
            memcpy(u.color, c, sizeof(u.color));
            u.pts = (fv_point *)malloc((size_t)pt_count * sizeof(fv_point));
            if (u.pts) memcpy(u.pts, pts, (size_t)pt_count * sizeof(fv_point));
            u.pt_count = pt_count;
            push_undo(doc, u);
        }
        fv_invalidate_page(doc, page);
    }
    return st;
}

fv_status fv_annot_add_ink(fv_doc *doc, int page,
                           const fv_point *pts, int pt_count,
                           const float color[3], float width,
                           int *out_index) {
    return add_ink_internal(doc, page, pts, pt_count, color, width, out_index, true);
}

static fv_status set_contents_internal(fv_doc *doc, int page, int annot_index,
                                       const char *contents, bool record_undo) {
    if (!doc || !contents) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    char *prev = NULL;
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = find_annot_by_index(doc->ctx, p, annot_index);
        if (!a) {
            st = FV_ERR_RANGE;
        } else {
            const char *old = pdf_annot_contents(doc->ctx, a);
            prev = strdup(old ? old : "");
            pdf_set_annot_contents(doc->ctx, a, contents);
            pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
            pdf_update_annot(doc->ctx, a);
            doc->is_dirty = true;
        }
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        if (record_undo) {
            fv_undo_node u = {0};
            u.kind = UNDO_SET_CONTENTS;
            u.page = page;
            u.annot_index = annot_index;
            u.contents = strdup(contents);
            u.prev_contents = prev;
            push_undo(doc, u);
        } else {
            free(prev);
        }
        fv_invalidate_page(doc, page);
    } else {
        free(prev);
    }
    return st;
}

fv_status fv_annot_set_contents(fv_doc *doc, int page, int annot_index, const char *contents) {
    return set_contents_internal(doc, page, annot_index, contents, true);
}

static fv_status delete_annot_internal(fv_doc *doc, int page, int annot_index, bool record_undo) {
    if (!doc) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    fv_undo_node snap = {0};
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = find_annot_by_index(doc->ctx, p, annot_index);
        if (!a) {
            st = FV_ERR_RANGE;
        } else {
            if (record_undo) {
                snap.kind = UNDO_DELETE;
                snap.page = page;
                snap.annot_index = annot_index;
                snap.annot_type = from_mupdf_type(pdf_annot_type(doc->ctx, a));
                fz_rect r = pdf_annot_rect(doc->ctx, a);
                snap.rect = (fv_rect){r.x0, r.y0, r.x1, r.y1};
                int cn = 0; float col[4] = {1, 0.9f, 0.2f, 1};
                pdf_annot_color(doc->ctx, a, &cn, col);
                snap.color[0] = cn >= 1 ? col[0] : 1.0f;
                snap.color[1] = cn >= 3 ? col[1] : snap.color[0];
                snap.color[2] = cn >= 3 ? col[2] : snap.color[0];
                const char *c = pdf_annot_contents(doc->ctx, a);
                if (c) snap.contents = strdup(c);
                snap.font_size = 12.0f;
                snap.stroke_w = pdf_annot_border_width(doc->ctx, a);
            }
            pdf_delete_annot(doc->ctx, p, a);
            doc->is_dirty = true;
        }
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        if (record_undo) push_undo(doc, snap);
        fv_invalidate_page(doc, page);
    } else {
        undo_node_free(&snap);
    }
    return st;
}

fv_status fv_annot_delete(fv_doc *doc, int page, int annot_index) {
    return delete_annot_internal(doc, page, annot_index, true);
}

int fv_annot_hit_test(fv_doc *doc, int page, fv_point pos) {
    fv_annot_info *list = NULL;
    int n = 0;
    if (fv_get_annots(doc, page, &list, &n) != FV_OK || n == 0) return -1;
    int hit = -1;
    for (int i = n - 1; i >= 0; i--) {
        fv_rect r = list[i].rect;
        if (pos.x >= r.x0 - 4 && pos.x <= r.x1 + 4 && pos.y >= r.y0 - 4 && pos.y <= r.y1 + 4) {
            hit = i;
            break;
        }
    }
    fv_free_annots(list, n);
    return hit;
}

bool fv_can_undo(fv_doc *doc) {
    if (!doc) return false;
    pthread_mutex_lock(&doc->undo_mu);
    bool ok = doc->undo.undo_count > 0;
    pthread_mutex_unlock(&doc->undo_mu);
    return ok;
}

bool fv_can_redo(fv_doc *doc) {
    if (!doc) return false;
    pthread_mutex_lock(&doc->undo_mu);
    bool ok = doc->undo.redo_count > 0;
    pthread_mutex_unlock(&doc->undo_mu);
    return ok;
}

static fv_status replay_node(fv_doc *doc, fv_undo_node *u, bool is_undo) {
    fv_status st = FV_OK;
    bool perform_add = (is_undo && u->kind == UNDO_DELETE) || (!is_undo && u->kind == UNDO_ADD);
    bool perform_del = (is_undo && u->kind == UNDO_ADD) || (!is_undo && u->kind == UNDO_DELETE);

    if (perform_del) {
        st = delete_annot_internal(doc, u->page, u->annot_index, false);
    } else if (perform_add) {
        int new_idx = -1;
        switch (u->annot_type) {
            case FV_ANNOT_HIGHLIGHT:
            case FV_ANNOT_UNDERLINE:
            case FV_ANNOT_STRIKEOUT:
                st = add_markup_internal(doc, u->page, u->annot_type, u->quads, u->quad_count,
                                         u->color, u->contents, &new_idx, false);
                break;
            case FV_ANNOT_NOTE:
                st = add_note_internal(doc, u->page, (fv_point){u->rect.x0, u->rect.y0},
                                       u->color, u->contents, &new_idx, false);
                break;
            case FV_ANNOT_FREETEXT:
                st = add_freetext_internal(doc, u->page, u->rect, u->contents ? u->contents : "",
                                           u->font_size, u->color, &new_idx, false);
                break;
            case FV_ANNOT_INK:
                st = add_ink_internal(doc, u->page, u->pts, u->pt_count, u->color,
                                      u->stroke_w, &new_idx, false);
                break;
            default:
                st = FV_ERR_UNSUPPORTED;
                break;
        }
        if (st == FV_OK && new_idx >= 0) u->annot_index = new_idx;
    } else if (u->kind == UNDO_SET_CONTENTS) {
        const char *txt = is_undo ? u->prev_contents : u->contents;
        st = set_contents_internal(doc, u->page, u->annot_index, txt ? txt : "", false);
    }
    return st;
}

fv_status fv_undo(fv_doc *doc, int *out_page) {
    if (!doc) return FV_ERR_IO;
    pthread_mutex_lock(&doc->undo_mu);
    if (doc->undo.undo_count == 0) {
        pthread_mutex_unlock(&doc->undo_mu);
        return FV_ERR_RANGE;
    }
    fv_undo_node u = doc->undo.undo_items[--doc->undo.undo_count];
    pthread_mutex_unlock(&doc->undo_mu);

    fv_status st = replay_node(doc, &u, true);
    if (out_page) *out_page = u.page;

    pthread_mutex_lock(&doc->undo_mu);
    undo_push_to(&doc->undo.redo_items, &doc->undo.redo_count, &doc->undo.redo_cap, u);
    pthread_mutex_unlock(&doc->undo_mu);
    return st;
}

fv_status fv_redo(fv_doc *doc, int *out_page) {
    if (!doc) return FV_ERR_IO;
    pthread_mutex_lock(&doc->undo_mu);
    if (doc->undo.redo_count == 0) {
        pthread_mutex_unlock(&doc->undo_mu);
        return FV_ERR_RANGE;
    }
    fv_undo_node u = doc->undo.redo_items[--doc->undo.redo_count];
    pthread_mutex_unlock(&doc->undo_mu);

    fv_status st = replay_node(doc, &u, false);
    if (out_page) *out_page = u.page;

    pthread_mutex_lock(&doc->undo_mu);
    undo_push_to(&doc->undo.undo_items, &doc->undo.undo_count, &doc->undo.undo_cap, u);
    pthread_mutex_unlock(&doc->undo_mu);
    return st;
}

fv_status fv_annot_set_color(fv_doc *doc, int page, int annot_index, const float color[3]) {
    if (!doc || !color) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_var(p);
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = find_annot_by_index(doc->ctx, p, annot_index);
        if (!a) st = FV_ERR_RANGE;
        else {
            pdf_set_annot_color(doc->ctx, a, 3, color);
            pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
            pdf_update_annot(doc->ctx, a);
            doc->is_dirty = true;
        }
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    if (st == FV_OK) fv_invalidate_page(doc, page);
    return st;
}

fv_status fv_annot_set_opacity(fv_doc *doc, int page, int annot_index, float opacity) {
    if (!doc) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;
    if (opacity < 0.0f) opacity = 0.0f;
    if (opacity > 1.0f) opacity = 1.0f;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_var(p);
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = find_annot_by_index(doc->ctx, p, annot_index);
        if (!a) st = FV_ERR_RANGE;
        else {
            pdf_set_annot_opacity(doc->ctx, a, opacity);
            pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
            pdf_update_annot(doc->ctx, a);
            doc->is_dirty = true;
        }
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    if (st == FV_OK) fv_invalidate_page(doc, page);
    return st;
}

fv_status fv_annot_move_quads(fv_doc *doc, int page, int annot_index, const fv_quad *quads, int quad_count) {
    if (!doc || !quads || quad_count <= 0) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    fz_quad *fq = (fz_quad *)malloc((size_t)quad_count * sizeof(fz_quad));
    if (!fq) return FV_ERR_MEMORY;
    for (int i = 0; i < quad_count; i++) {
        fq[i].ul = fz_make_point(quads[i].ulx, quads[i].uly);
        fq[i].ur = fz_make_point(quads[i].urx, quads[i].ury);
        fq[i].ll = fz_make_point(quads[i].llx, quads[i].lly);
        fq[i].lr = fz_make_point(quads[i].lrx, quads[i].lry);
    }

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { free(fq); pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_var(p);
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = find_annot_by_index(doc->ctx, p, annot_index);
        if (!a) st = FV_ERR_RANGE;
        else if (!pdf_annot_has_quad_points(doc->ctx, a)) st = FV_ERR_UNSUPPORTED;
        else {
            pdf_set_annot_quad_points(doc->ctx, a, quad_count, fq);
            pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
            pdf_update_annot(doc->ctx, a);
            doc->is_dirty = true;
        }
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    free(fq);
    if (st == FV_OK) fv_invalidate_page(doc, page);
    return st;
}

fv_status fv_annot_move_rect(fv_doc *doc, int page, int annot_index, fv_rect new_rect) {
    if (!doc) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    fv_status st = FV_OK;
    fz_rect r = {new_rect.x0, new_rect.y0, new_rect.x1, new_rect.y1};
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_var(p);
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = find_annot_by_index(doc->ctx, p, annot_index);
        if (!a) st = FV_ERR_RANGE;
        else if (!pdf_annot_has_rect(doc->ctx, a)) st = FV_ERR_UNSUPPORTED;
        else {
            pdf_set_annot_rect(doc->ctx, a, r);
            pdf_set_annot_modification_date(doc->ctx, a, (int64_t)time(NULL));
            pdf_update_annot(doc->ctx, a);
            doc->is_dirty = true;
        }
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, (fz_page *)p);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    if (st == FV_OK) fv_invalidate_page(doc, page);
    return st;
}
