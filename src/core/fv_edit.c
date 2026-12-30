#include "folvo_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void clear_undo_after_structural_edit(fv_doc *doc) {
    pthread_mutex_lock(&doc->undo_mu);
    fv_undo_clear(&doc->undo);
    pthread_mutex_unlock(&doc->undo_mu);
}

fv_status fv_edit_rotate_page(fv_doc *doc, int page, int delta_deg) {
    if (!doc) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_try(doc->ctx) {
        pdf_obj *pobj = pdf_lookup_page_obj(doc->ctx, doc->pdf, page);
        int cur = pdf_to_int(doc->ctx, pdf_dict_get_inheritable(doc->ctx, pobj, PDF_NAME(Rotate)));
        int next = ((cur + delta_deg) % 360 + 360) % 360;
        pdf_dict_put_int(doc->ctx, pobj, PDF_NAME(Rotate), next);
        doc->is_dirty = true;
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        pthread_mutex_lock(&doc->geom_mu);
        if (page < doc->page_count) doc->geoms[page].known = false;
        pthread_mutex_unlock(&doc->geom_mu);
        fv_invalidate_page(doc, page);
    }
    return st;
}

fv_status fv_edit_delete_page(fv_doc *doc, int page) {
    if (!doc) return FV_ERR_IO;
    int n = fv_page_count(doc);
    if (n <= 1 || page < 0 || page >= n) return FV_ERR_RANGE;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_try(doc->ctx) {
        pdf_delete_page(doc->ctx, doc->pdf, page);
        doc->is_dirty = true;
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    int new_n = doc->pdf ? fz_count_pages(doc->ctx, doc->fzdoc) : n;
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        fv_resize_page_arrays(doc, new_n);
        clear_undo_after_structural_edit(doc);
        fv_invalidate_all(doc);
    }
    return st;
}

fv_status fv_edit_move_page(fv_doc *doc, int from_page, int to_page) {
    if (!doc) return FV_ERR_IO;
    int n = fv_page_count(doc);
    if (from_page < 0 || from_page >= n || to_page < 0 || to_page >= n) return FV_ERR_RANGE;
    if (from_page == to_page) return FV_OK;

    int *order = (int *)malloc((size_t)n * sizeof(int));
    if (!order) return FV_ERR_MEMORY;
    int idx = 0;
    for (int i = 0; i < n; i++) {
        if (i == from_page) continue;
        if (idx == to_page) order[idx++] = from_page;
        order[idx++] = i;
    }
    if (idx < n) order[idx] = from_page;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { free(order); pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_try(doc->ctx) {
#ifdef FOLVO_MUPDF_REARRANGE_5ARGS
        pdf_rearrange_pages(doc->ctx, doc->pdf, n, order, (pdf_clean_options_structure)0);
#else
        pdf_rearrange_pages(doc->ctx, doc->pdf, n, order);
#endif
        doc->is_dirty = true;
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    free(order);

    if (st == FV_OK) {
        fv_resize_page_arrays(doc, n);
        clear_undo_after_structural_edit(doc);
        fv_invalidate_all(doc);
    }
    return st;
}

fv_status fv_edit_duplicate_page(fv_doc *doc, int page, int *out_new_page) {
    if (!doc) return FV_ERR_IO;
    int n = fv_page_count(doc);
    if (page < 0 || page >= n) return FV_ERR_RANGE;

    int *order = (int *)malloc((size_t)(n + 1) * sizeof(int));
    if (!order) return FV_ERR_MEMORY;
    int idx = 0;
    for (int i = 0; i < n; i++) {
        order[idx++] = i;
        if (i == page) order[idx++] = page;
    }

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { free(order); pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_try(doc->ctx) {
#ifdef FOLVO_MUPDF_REARRANGE_5ARGS
        pdf_rearrange_pages(doc->ctx, doc->pdf, n + 1, order, (pdf_clean_options_structure)0);
#else
        pdf_rearrange_pages(doc->ctx, doc->pdf, n + 1, order);
#endif
        doc->is_dirty = true;
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    free(order);

    if (st == FV_OK) {
        if (out_new_page) *out_new_page = page + 1;
        fv_resize_page_arrays(doc, n + 1);
        clear_undo_after_structural_edit(doc);
        fv_invalidate_all(doc);
    }
    return st;
}

fv_status fv_edit_insert_blank(fv_doc *doc, int at_page, float width, float height) {
    if (!doc) return FV_ERR_IO;
    int n = fv_page_count(doc);
    if (at_page < 0 || at_page > n) at_page = n;
    if (width <= 10.0f) width = 612.0f;
    if (height <= 10.0f) height = 792.0f;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_buffer *buf = NULL;
    pdf_obj *res = NULL;
    pdf_obj *pobj = NULL;
    fz_try(doc->ctx) {
        buf = fz_new_buffer(doc->ctx, 16);
        res = pdf_new_dict(doc->ctx, doc->pdf, 1);
        fz_rect mb = {0, 0, width, height};
        pobj = pdf_add_page(doc->ctx, doc->pdf, mb, 0, res, buf);
        pdf_insert_page(doc->ctx, doc->pdf, at_page, pobj);
        doc->is_dirty = true;
    }
    fz_always(doc->ctx) {
        pdf_drop_obj(doc->ctx, pobj);
        pdf_drop_obj(doc->ctx, res);
        fz_drop_buffer(doc->ctx, buf);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    int new_n = doc->pdf ? fz_count_pages(doc->ctx, doc->fzdoc) : n;
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        fv_resize_page_arrays(doc, new_n);
        clear_undo_after_structural_edit(doc);
        fv_invalidate_all(doc);
    }
    return st;
}

fv_status fv_edit_merge_file(fv_doc *doc, const char *other_path, const char *other_pw, int *out_added) {
    if (!doc || !other_path) return FV_ERR_IO;
    if (out_added) *out_added = 0;

    fv_status st = FV_OK;
    int added = 0;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_document *src = NULL;
    pdf_graft_map *map = NULL;
    fz_try(doc->ctx) {
        src = pdf_open_document(doc->ctx, other_path);
        if (pdf_needs_password(doc->ctx, src)) {
            if (!other_pw || !pdf_authenticate_password(doc->ctx, src, other_pw)) {
                fz_throw(doc->ctx, FZ_ERROR_GENERIC, "password required for merged PDF");
            }
        }
        map = pdf_new_graft_map(doc->ctx, doc->pdf);
        int sn = pdf_count_pages(doc->ctx, src);
        for (int i = 0; i < sn; i++) {
            pdf_graft_mapped_page(doc->ctx, map, -1, src, i);
            added++;
        }
        doc->is_dirty = true;
    }
    fz_always(doc->ctx) {
        if (map) pdf_drop_graft_map(doc->ctx, map);
        if (src) pdf_drop_document(doc->ctx, src);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    int new_n = fz_count_pages(doc->ctx, doc->fzdoc);
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        if (out_added) *out_added = added;
        fv_resize_page_arrays(doc, new_n);
        clear_undo_after_structural_edit(doc);
        fv_invalidate_all(doc);
    }
    return st;
}

fv_status fv_edit_extract_range(fv_doc *doc, int from_page, int to_page, const char *out_path) {
    if (!doc || !out_path) return FV_ERR_IO;
    int n = fv_page_count(doc);
    if (from_page < 0 || to_page < from_page || to_page >= n) return FV_ERR_RANGE;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_document *dst = NULL;
    pdf_graft_map *map = NULL;
    fz_try(doc->ctx) {
        dst = pdf_create_document(doc->ctx);
        map = pdf_new_graft_map(doc->ctx, dst);
        for (int i = from_page; i <= to_page; i++) {
            pdf_graft_mapped_page(doc->ctx, map, -1, doc->pdf, i);
        }
        pdf_write_options opts = pdf_default_write_options;
        opts.do_garbage = 2;
        opts.do_compress = 1;
        opts.do_encrypt = PDF_ENCRYPT_NONE;
        pdf_save_document(doc->ctx, dst, out_path, &opts);
    }
    fz_always(doc->ctx) {
        if (map) pdf_drop_graft_map(doc->ctx, map);
        if (dst) pdf_drop_document(doc->ctx, dst);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}

static void set_info_field(fz_context *ctx, pdf_document *pdf, pdf_obj *info, pdf_obj *key, const char *val) {
    if (!val) return;
    if (val[0]) pdf_dict_put_text_string(ctx, info, key, val);
    else pdf_dict_del(ctx, info, key);
    (void)pdf;
}

fv_status fv_edit_set_metadata(fv_doc *doc, const char *title, const char *author,
                               const char *subject, const char *keywords) {
    if (!doc) return FV_ERR_IO;
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_try(doc->ctx) {
        pdf_obj *trailer = pdf_trailer(doc->ctx, doc->pdf);
        pdf_obj *info = pdf_dict_get(doc->ctx, trailer, PDF_NAME(Info));
        if (!info) {
            info = pdf_add_object(doc->ctx, doc->pdf, pdf_new_dict(doc->ctx, doc->pdf, 4));
            pdf_dict_put_drop(doc->ctx, trailer, PDF_NAME(Info), info);
        }
        set_info_field(doc->ctx, doc->pdf, info, PDF_NAME(Title), title);
        set_info_field(doc->ctx, doc->pdf, info, PDF_NAME(Author), author);
        set_info_field(doc->ctx, doc->pdf, info, PDF_NAME(Subject), subject);
        set_info_field(doc->ctx, doc->pdf, info, PDF_NAME(Keywords), keywords);
        doc->is_dirty = true;
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}

fv_status fv_edit_redact_replace(fv_doc *doc, int page, fv_rect rect,
                                 const char *replacement_text, float font_size) {
    if (!doc) return FV_ERR_IO;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    fv_status st = FV_OK;
    fz_rect r = {rect.x0, rect.y0, rect.x1, rect.y1};
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    pdf_page *p = NULL;
    fz_try(doc->ctx) {
        p = pdf_load_page(doc->ctx, doc->pdf, page);
        pdf_annot *a = pdf_create_annot(doc->ctx, p, PDF_ANNOT_REDACT);
        pdf_set_annot_rect(doc->ctx, a, r);
        pdf_update_annot(doc->ctx, a);

        pdf_redact_options ropts;
        memset(&ropts, 0, sizeof(ropts));
        /* White-out when replacing text, black box when pure redaction */
        ropts.black_boxes = (replacement_text && replacement_text[0]) ? 0 : 1;
        ropts.image_method = PDF_REDACT_IMAGE_REMOVE;
        pdf_redact_page(doc->ctx, doc->pdf, p, &ropts);

        if (replacement_text && replacement_text[0]) {
            float fs = font_size >= 6.0f ? font_size : 11.0f;
            float fg[3] = {0.0f, 0.0f, 0.0f};
            float bg[3] = {1.0f, 1.0f, 1.0f};
            pdf_annot *ft = pdf_create_annot(doc->ctx, p, PDF_ANNOT_FREE_TEXT);
            pdf_set_annot_rect(doc->ctx, ft, r);
            pdf_set_annot_contents(doc->ctx, ft, replacement_text);
            pdf_set_annot_default_appearance(doc->ctx, ft, "Helv", fs, 3, fg);
            if (pdf_annot_has_interior_color(doc->ctx, ft)) pdf_set_annot_interior_color(doc->ctx, ft, 3, bg);
            if (pdf_annot_has_border(doc->ctx, ft)) pdf_set_annot_border_width(doc->ctx, ft, 0.0f);
            pdf_update_annot(doc->ctx, ft);
        }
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
        clear_undo_after_structural_edit(doc);
        fv_invalidate_page(doc, page);
    }
    return st;
}

fv_status fv_edit_flatten_annots(fv_doc *doc) {
    if (!doc) return FV_ERR_IO;
    fv_status st = FV_OK;
    int n = fv_page_count(doc);

    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_try(doc->ctx) {
        for (int i = 0; i < n; i++) {
            pdf_page *p = pdf_load_page(doc->ctx, doc->pdf, i);
            pdf_obj *pobj = pdf_lookup_page_obj(doc->ctx, doc->pdf, i);
            pdf_obj *annots = pdf_dict_get(doc->ctx, pobj, PDF_NAME(Annots));
            if (!pdf_is_array(doc->ctx, annots)) {
                fz_drop_page(doc->ctx, (fz_page *)p);
                continue;
            }
            pdf_obj *res = pdf_dict_get(doc->ctx, pobj, PDF_NAME(Resources));
            if (!res) {
                res = pdf_new_dict(doc->ctx, doc->pdf, 2);
                pdf_dict_put_drop(doc->ctx, pobj, PDF_NAME(Resources), res);
            }
            pdf_obj *xobjs = pdf_dict_get(doc->ctx, res, PDF_NAME(XObject));
            if (!xobjs) {
                xobjs = pdf_new_dict(doc->ctx, doc->pdf, 4);
                pdf_dict_put_drop(doc->ctx, res, PDF_NAME(XObject), xobjs);
            }

            fz_buffer *extra = fz_new_buffer(doc->ctx, 256);
            int idx = 0;
            for (pdf_annot *a = pdf_first_annot(doc->ctx, p); a; a = pdf_next_annot(doc->ctx, a), idx++) {
                if (pdf_annot_type(doc->ctx, a) == PDF_ANNOT_LINK) continue;
                pdf_update_annot(doc->ctx, a);
                pdf_obj *aobj = pdf_annot_obj(doc->ctx, a);
                pdf_obj *ap = pdf_dict_get(doc->ctx, aobj, PDF_NAME(AP));
                pdf_obj *ap_n = ap ? pdf_dict_get(doc->ctx, ap, PDF_NAME(N)) : NULL;
                if (!ap_n || !pdf_is_stream(doc->ctx, ap_n)) continue;

                fz_rect rect = pdf_to_rect(doc->ctx, pdf_dict_get(doc->ctx, aobj, PDF_NAME(Rect)));
                fz_rect bbox = pdf_to_rect(doc->ctx, pdf_dict_get(doc->ctx, ap_n, PDF_NAME(BBox)));
                if (fz_is_empty_rect(bbox)) continue;
                float sx = (rect.x1 - rect.x0) / (bbox.x1 - bbox.x0);
                float sy = (rect.y1 - rect.y0) / (bbox.y1 - bbox.y0);

                char name[32];
                snprintf(name, sizeof(name), "FPFlat%d_%d", i, idx);
                pdf_dict_puts(doc->ctx, xobjs, name, ap_n);
                fz_append_printf(doc->ctx, extra,
                                 "q %.4f 0 0 %.4f %.4f %.4f cm /%s Do Q\n",
                                 sx, sy, rect.x0 - bbox.x0 * sx, rect.y0 - bbox.y0 * sy, name);
            }

            if (fz_buffer_storage(doc->ctx, extra, NULL) > 0) {
                pdf_obj *new_stream = pdf_add_stream(doc->ctx, doc->pdf, extra, NULL, 0);
                pdf_obj *contents = pdf_dict_get(doc->ctx, pobj, PDF_NAME(Contents));
                pdf_obj *arr = pdf_new_array(doc->ctx, doc->pdf, 4);
                if (pdf_is_array(doc->ctx, contents)) {
                    int clen = pdf_array_len(doc->ctx, contents);
                    for (int k = 0; k < clen; k++) {
                        pdf_array_push(doc->ctx, arr, pdf_array_get(doc->ctx, contents, k));
                    }
                } else if (contents) {
                    pdf_array_push(doc->ctx, arr, contents);
                }
                pdf_array_push_drop(doc->ctx, arr, new_stream);
                pdf_dict_put_drop(doc->ctx, pobj, PDF_NAME(Contents), arr);

                /* Remove non-link annotations */
                for (pdf_annot *a = pdf_first_annot(doc->ctx, p); a; ) {
                    pdf_annot *next = pdf_next_annot(doc->ctx, a);
                    if (pdf_annot_type(doc->ctx, a) != PDF_ANNOT_LINK) {
                        pdf_delete_annot(doc->ctx, p, a);
                    }
                    a = next;
                }
                doc->is_dirty = true;
            }
            fz_drop_buffer(doc->ctx, extra);
            fz_drop_page(doc->ctx, (fz_page *)p);
        }
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (st == FV_OK) {
        clear_undo_after_structural_edit(doc);
        fv_invalidate_all(doc);
    }
    return st;
}

bool fv_can_save_incremental(fv_doc *doc) {
    if (!doc) return false;
    bool ok = false;
    pthread_mutex_lock(&doc->doc_mu);
    if (doc->pdf) {
        fz_try(doc->ctx) {
            ok = pdf_can_be_saved_incrementally(doc->ctx, doc->pdf) != 0;
        }
        fz_catch(doc->ctx) {
            ok = false;
        }
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return ok;
}

fv_status fv_save_incremental(fv_doc *doc, double *out_ms) {
    if (!doc) return FV_ERR_IO;
    double t0 = fv_now_ms();
    fv_status st = FV_OK;

    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_try(doc->ctx) {
        if (!pdf_can_be_saved_incrementally(doc->ctx, doc->pdf)) {
            fz_throw(doc->ctx, FZ_ERROR_GENERIC, "document cannot be saved incrementally; use Save As");
        }
        pdf_write_options opts = pdf_default_write_options;
        opts.do_incremental = 1;
        opts.do_compress = 1;
        pdf_save_document(doc->ctx, doc->pdf, doc->path, &opts);
        doc->is_dirty = false;
        struct stat sb;
        if (stat(doc->path, &sb) == 0) doc->file_size = (uint64_t)sb.st_size;
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_IO;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (out_ms) *out_ms = fv_now_ms() - t0;
    return st;
}

fv_status fv_save_as(fv_doc *doc, const char *out_path, bool optimize, bool strip_encryption, double *out_ms) {
    if (!doc || !out_path) return FV_ERR_IO;
    double t0 = fv_now_ms();
    fv_status st = FV_OK;

    /* Handle saving over the same file atomically via temp file + rename */
    char tmp_path[1100];
    bool same_file = (strcmp(doc->path, out_path) == 0);
    const char *target = out_path;
    if (same_file) {
        snprintf(tmp_path, sizeof(tmp_path), "%s.folvo.tmp", out_path);
        target = tmp_path;
    }

    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) { pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_UNSUPPORTED; }
    fz_try(doc->ctx) {
        pdf_write_options opts = pdf_default_write_options;
        if (optimize) {
            opts.do_garbage = 3;
            opts.do_compress = 1;
            opts.do_compress_images = 1;
            opts.do_compress_fonts = 1;
        } else {
            opts.do_garbage = 1;
            opts.do_compress = 1;
        }
        if (strip_encryption) {
            opts.do_encrypt = PDF_ENCRYPT_NONE;
        }
        pdf_save_document(doc->ctx, doc->pdf, target, &opts);
        if (same_file) {
            if (rename(tmp_path, out_path) != 0) {
                fz_throw(doc->ctx, FZ_ERROR_GENERIC, "atomic rename failed");
            }
        }
        doc->is_dirty = false;
        struct stat sb;
        if (stat(out_path, &sb) == 0) doc->file_size = (uint64_t)sb.st_size;
    }
    fz_catch(doc->ctx) {
        if (same_file) remove(tmp_path);
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_IO;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (out_ms) *out_ms = fv_now_ms() - t0;
    return st;
}
