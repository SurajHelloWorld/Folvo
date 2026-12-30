#include "folvo_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static size_t detect_total_ram_mb(void) {
    long pages = sysconf(_SC_PHYS_PAGES);
    long psize = sysconf(_SC_PAGE_SIZE);
    if (pages <= 0 || psize <= 0) return 8192;
    return (size_t)((double)pages * (double)psize / (1024.0 * 1024.0));
}

fv_config fv_default_config(void) {
    fv_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.tile_size = 512;

    size_t ram_mb = detect_total_ram_mb();
    if (ram_mb <= 4608) {
        /* 4 GiB laptop / low-memory system */
        cfg.tile_cache_bytes = 96u << 20;
        cfg.mupdf_store_bytes = 48u << 20;
        cfg.dlist_cache_pages = 24;
        cfg.stext_cache_pages = 24;
    } else if (ram_mb <= 9216) {
        /* 8 GiB budget laptop / integrated GPU */
        cfg.tile_cache_bytes = 160u << 20;
        cfg.mupdf_store_bytes = 64u << 20;
        cfg.dlist_cache_pages = 40;
        cfg.stext_cache_pages = 32;
    } else {
        /* 12+ GiB desktop baseline (Build 5 parity) */
        cfg.tile_cache_bytes = 256u << 20;   /* 256 MiB */
        cfg.mupdf_store_bytes = 128u << 20;  /* 128 MiB */
        cfg.dlist_cache_pages = 64;
        cfg.stext_cache_pages = 48;
    }

    const char *env_cpu = getenv("FOLVO_CPU_BUDGET_MB");
    if (env_cpu && *env_cpu) {
        int mb = atoi(env_cpu);
        if (mb >= 16 && mb <= 2048) cfg.tile_cache_bytes = (size_t)mb << 20;
    }
    const char *env_store = getenv("FOLVO_STORE_BUDGET_MB");
    if (env_store && *env_store) {
        int mb = atoi(env_store);
        if (mb >= 16 && mb <= 1024) cfg.mupdf_store_bytes = (size_t)mb << 20;
    }

    cfg.worker_threads = 0;              /* auto */
    cfg.enable_bg_index = false;
    return cfg;
}

fv_config fv_config_for_tier(fv_hw_tier tier) {
    fv_config cfg = fv_default_config();
    switch (tier) {
        case FV_TIER_MINIMUM:
            cfg.tile_cache_bytes = 64u << 20;   /* 128 MiB total target */
            cfg.mupdf_store_bytes = 32u << 20;  /* 32 MiB MuPDF store */
            cfg.dlist_cache_pages = 16;
            cfg.stext_cache_pages = 16;
            cfg.worker_threads = 1;
            break;
        case FV_TIER_EVERYDAY:
            cfg.tile_cache_bytes = 160u << 20;  /* 256 MiB total target */
            cfg.mupdf_store_bytes = 64u << 20;  /* 64 MiB MuPDF store */
            cfg.dlist_cache_pages = 32;
            cfg.stext_cache_pages = 32;
            cfg.worker_threads = 2;
            break;
        case FV_TIER_DESKTOP:
        default:
            cfg.tile_cache_bytes = 320u << 20;  /* 512 MiB total target */
            cfg.mupdf_store_bytes = 128u << 20; /* 128 MiB MuPDF store */
            cfg.dlist_cache_pages = 64;
            cfg.stext_cache_pages = 48;
            cfg.worker_threads = 0;             /* auto */
            break;
    }
    return cfg;
}

static int detect_worker_count(int requested) {
    if (requested > 0) return requested > 16 ? 16 : requested;
    const char *env_w = getenv("FOLVO_WORKERS");
    if (env_w && *env_w) {
        int ew = atoi(env_w);
        if (ew >= 1 && ew <= 16) return ew;
    }
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n <= 1) return 1;
    /* Measured sweep on dense CAD PDFs (1,2,3,4,6 workers):
     * 2-3 workers minimize CPU/sys lock contention while saturating throughput;
     * 6 workers regressed base_ready +73%, settle +55%, and cpu_sys 2.8x. */
    long w = (n >= 6) ? 3 : ((n >= 2) ? 2 : 1);
    return (int)w;
}

void fv_resize_page_arrays(fv_doc *doc, int new_count) {
    pthread_mutex_lock(&doc->geom_mu);
    free(doc->geoms);
    free(doc->page_revs);
    doc->geoms = NULL;
    doc->page_revs = NULL;
    atomic_store(&doc->geom_scanned, 0);
    if (new_count > 0) {
        doc->geoms = (fv_page_geom *)calloc((size_t)new_count, sizeof(fv_page_geom));
        doc->page_revs = (_Atomic uint32_t *)calloc((size_t)new_count, sizeof(_Atomic uint32_t));
        for (int i = 0; i < new_count; i++) {
            doc->geoms[i].width = 612.0f;  /* US Letter fallback until probed */
            doc->geoms[i].height = 792.0f;
            doc->geoms[i].rotation = 0;
            doc->geoms[i].known = false;
            atomic_init(&doc->page_revs[i], 1);
        }
    }
    doc->page_count = new_count;
    pthread_mutex_unlock(&doc->geom_mu);
}

static void probe_initial_geoms(fv_doc *doc) {
    if (doc->cfg.skip_initial_probe) return;
    /* Fast path: probe all pages if <= 150, else first 16 for instant cold open. */
    int limit = doc->page_count <= 150 ? doc->page_count : 16;
    for (int i = 0; i < limit; i++) {
        fv_page_geom g;
        fv_page_geom_get(doc, i, &g);
    }
}

fv_status fv_open(const char *path, const char *password, const fv_config *cfg, fv_doc **out_doc) {
    if (!path || !out_doc) return FV_ERR_IO;
    *out_doc = NULL;

    double t0 = fv_now_ms();
    struct stat st;
    if (stat(path, &st) != 0) {
        return FV_ERR_IO;
    }

    fv_doc *doc = (fv_doc *)calloc(1, sizeof(*doc));
    if (!doc) return FV_ERR_MEMORY;

    doc->cfg = cfg ? *cfg : fv_default_config();
    if (doc->cfg.tile_size < 128) doc->cfg.tile_size = 512;
    if (doc->cfg.tile_cache_bytes < (4u << 20)) doc->cfg.tile_cache_bytes = 256u << 20;
    if (doc->cfg.dlist_cache_pages < 4) doc->cfg.dlist_cache_pages = 64;
    if (doc->cfg.stext_cache_pages < 4) doc->cfg.stext_cache_pages = 48;
    if (doc->cfg.mupdf_store_bytes < (16u << 20)) doc->cfg.mupdf_store_bytes = 128u << 20;

    snprintf(doc->path, sizeof(doc->path), "%s", path);
    if (password) snprintf(doc->password, sizeof(doc->password), "%s", password);
    doc->file_size = (uint64_t)st.st_size;

    fv_locks_init(doc);
    pthread_mutex_init(&doc->doc_mu, NULL);
    pthread_mutex_init(&doc->geom_mu, NULL);
    pthread_mutex_init(&doc->search_mu, NULL);
    pthread_mutex_init(&doc->undo_mu, NULL);
    atomic_init(&doc->active_gen, 1);
    atomic_init(&doc->search_gen, 1);
    atomic_init(&doc->total_tiles_rendered, 0);
    atomic_init(&doc->last_tile_us, 0);
    atomic_init(&doc->total_tile_us, 0);
    atomic_init(&doc->geom_scanned, 0);

    fv_tile_cache_init(&doc->tiles, doc->cfg.tile_cache_bytes);
    fv_dlist_cache_init(&doc->dlists, doc->cfg.dlist_cache_pages);
    fv_stext_cache_init(&doc->stexts, doc->cfg.stext_cache_pages);
    fv_index_init(&doc->index);
    fv_undo_init(&doc->undo);

    doc->ctx = fz_new_context(NULL, &doc->locks_ctx, doc->cfg.mupdf_store_bytes);
    if (!doc->ctx) {
        fv_close(doc);
        return FV_ERR_MEMORY;
    }

    fv_status status = FV_OK;
    fz_try(doc->ctx) {
        fz_register_document_handlers(doc->ctx);
        doc->fzdoc = fz_open_document(doc->ctx, path);
        doc->pdf = pdf_specifics(doc->ctx, doc->fzdoc);

        if (fz_needs_password(doc->ctx, doc->fzdoc)) {
            doc->is_encrypted = true;
            if (!password || !fz_authenticate_password(doc->ctx, doc->fzdoc, password)) {
                doc->needs_password = true;
                status = FV_ERR_PASSWORD;
            }
        } else if (doc->pdf) {
            pdf_obj *enc = pdf_dict_get(doc->ctx, pdf_trailer(doc->ctx, doc->pdf), PDF_NAME(Encrypt));
            if (enc) doc->is_encrypted = true;
        }

        if (status == FV_OK) {
            doc->permissions = 0;
            if (fz_has_permission(doc->ctx, doc->fzdoc, FZ_PERMISSION_PRINT))    doc->permissions |= FV_PERM_PRINT;
            if (fz_has_permission(doc->ctx, doc->fzdoc, FZ_PERMISSION_EDIT))     doc->permissions |= FV_PERM_MODIFY;
            if (fz_has_permission(doc->ctx, doc->fzdoc, FZ_PERMISSION_COPY))     doc->permissions |= FV_PERM_COPY;
            if (fz_has_permission(doc->ctx, doc->fzdoc, FZ_PERMISSION_ANNOTATE)) doc->permissions |= FV_PERM_ANNOTATE;
            if (fz_has_permission(doc->ctx, doc->fzdoc, FZ_PERMISSION_FORM))     doc->permissions |= FV_PERM_FORM;
            if (fz_has_permission(doc->ctx, doc->fzdoc, FZ_PERMISSION_ASSEMBLE)) doc->permissions |= FV_PERM_ASSEMBLE;
            doc->is_copy_restricted = !(doc->permissions & FV_PERM_COPY);

            int n = fz_count_pages(doc->ctx, doc->fzdoc);
            fv_resize_page_arrays(doc, n);
            atomic_init(&doc->layer_rev, 1);
            uint64_t lhash = fv_layers_compute_hash_locked(doc);
            atomic_init(&doc->layer_cfg_hash, lhash);
        }
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        status = FV_ERR_FORMAT;
    }

    if (status != FV_OK) {
        fv_close(doc);
        return status;
    }

    probe_initial_geoms(doc);
    doc->worker_count = detect_worker_count(doc->cfg.worker_threads);
    fv_render_pool_start(doc);

    doc->open_ms = fv_now_ms() - t0;

    if (doc->cfg.enable_bg_index) {
        fv_start_bg_index(doc);
    }

    *out_doc = doc;
    return FV_OK;
}

void fv_close(fv_doc *doc) {
    if (!doc) return;

    fv_search_cancel_async(doc);
    fv_index_destroy(&doc->index);
    fv_render_pool_stop(doc);

    fv_tile_cache_destroy(&doc->tiles);
    if (doc->ctx) {
        fv_dlist_cache_destroy(&doc->dlists, doc->ctx);
        fv_stext_cache_destroy(&doc->stexts, doc->ctx);
        if (doc->fzdoc) {
            fz_drop_document(doc->ctx, doc->fzdoc);
            doc->fzdoc = NULL;
            doc->pdf = NULL;
        }
        fz_drop_context(doc->ctx);
        doc->ctx = NULL;
    }

    fv_undo_destroy(&doc->undo);
    free(doc->geoms);
    free(doc->page_revs);

    pthread_mutex_destroy(&doc->undo_mu);
    pthread_mutex_destroy(&doc->search_mu);
    pthread_mutex_destroy(&doc->geom_mu);
    pthread_mutex_destroy(&doc->doc_mu);
    fv_locks_destroy(doc);
    free(doc);
}

int fv_page_count(fv_doc *doc) {
    if (!doc) return 0;
    pthread_mutex_lock(&doc->geom_mu);
    int n = doc->page_count;
    pthread_mutex_unlock(&doc->geom_mu);
    return n;
}

static void read_meta(fv_doc *doc, const char *key, char *out, size_t out_sz) {
    out[0] = '\0';
    fz_try(doc->ctx) {
        fz_lookup_metadata(doc->ctx, doc->fzdoc, key, out, (int)out_sz);
    }
    fz_catch(doc->ctx) {
        out[0] = '\0';
    }
}

fv_status fv_get_info(fv_doc *doc, fv_doc_info *out) {
    if (!doc || !out) return FV_ERR_IO;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&doc->doc_mu);
    snprintf(out->path, sizeof(out->path), "%s", doc->path);
    out->page_count = doc->page_count;
    out->file_size = doc->file_size;
    out->is_pdf = (doc->pdf != NULL);
    out->is_encrypted = doc->is_encrypted;
    out->needs_password = doc->needs_password;
    out->is_copy_restricted = doc->is_copy_restricted;
    out->is_dirty = doc->is_dirty;
    out->permissions = doc->permissions;
    out->open_ms = doc->open_ms;
    if (doc->pdf) {
        fz_try(doc->ctx) {
            out->pdf_version = pdf_version(doc->ctx, doc->pdf);
        }
        fz_catch(doc->ctx) {
            out->pdf_version = 0;
        }
    }
    read_meta(doc, FZ_META_INFO_TITLE, out->title, sizeof(out->title));
    read_meta(doc, FZ_META_INFO_AUTHOR, out->author, sizeof(out->author));
    read_meta(doc, FZ_META_INFO_SUBJECT, out->subject, sizeof(out->subject));
    read_meta(doc, FZ_META_INFO_KEYWORDS, out->keywords, sizeof(out->keywords));
    read_meta(doc, FZ_META_INFO_CREATOR, out->creator, sizeof(out->creator));
    read_meta(doc, FZ_META_INFO_PRODUCER, out->producer, sizeof(out->producer));
    pthread_mutex_unlock(&doc->doc_mu);
    return FV_OK;
}

fv_status fv_page_geom_get(fv_doc *doc, int page, fv_page_geom *out) {
    if (!doc || !out) return FV_ERR_IO;
    pthread_mutex_lock(&doc->geom_mu);
    if (page < 0 || page >= doc->page_count) {
        pthread_mutex_unlock(&doc->geom_mu);
        return FV_ERR_RANGE;
    }
    if (doc->geoms[page].known) {
        *out = doc->geoms[page];
        pthread_mutex_unlock(&doc->geom_mu);
        return FV_OK;
    }
    pthread_mutex_unlock(&doc->geom_mu);

    fv_page_geom g = {612.0f, 792.0f, 0, false};
    pthread_mutex_lock(&doc->doc_mu);
    fz_try(doc->ctx) {
        if (doc->pdf) {
            pdf_obj *pobj = pdf_lookup_page_obj(doc->ctx, doc->pdf, page);
            fz_rect box = pdf_to_rect(doc->ctx, pdf_dict_get_inheritable(doc->ctx, pobj, PDF_NAME(MediaBox)));
            pdf_obj *crop = pdf_dict_get_inheritable(doc->ctx, pobj, PDF_NAME(CropBox));
            if (crop) {
                fz_rect cbox = pdf_to_rect(doc->ctx, crop);
                if (!fz_is_empty_rect(cbox)) box = fz_intersect_rect(box, cbox);
            }
            int rot = pdf_to_int(doc->ctx, pdf_dict_get_inheritable(doc->ctx, pobj, PDF_NAME(Rotate)));
            rot = ((rot % 360) + 360) % 360;
            float w = box.x1 - box.x0;
            float h = box.y1 - box.y0;
            if (w <= 0 || h <= 0) {
                fz_page *p = fz_load_page(doc->ctx, doc->fzdoc, page);
                fz_rect b = fz_bound_page(doc->ctx, p);
                fz_drop_page(doc->ctx, p);
                w = b.x1 - b.x0;
                h = b.y1 - b.y0;
                rot = 0;
            } else if (rot == 90 || rot == 270) {
                float tmp = w; w = h; h = tmp;
            }
            g.width = w > 1.0f ? w : 612.0f;
            g.height = h > 1.0f ? h : 792.0f;
            g.rotation = rot;
            g.known = true;
        } else {
            fz_page *p = fz_load_page(doc->ctx, doc->fzdoc, page);
            fz_rect b = fz_bound_page(doc->ctx, p);
            fz_drop_page(doc->ctx, p);
            g.width = (b.x1 - b.x0) > 1.0f ? (b.x1 - b.x0) : 612.0f;
            g.height = (b.y1 - b.y0) > 1.0f ? (b.y1 - b.y0) : 792.0f;
            g.rotation = 0;
            g.known = true;
        }
    }
    fz_catch(doc->ctx) {
        g.width = 612.0f;
        g.height = 792.0f;
        g.rotation = 0;
        g.known = true;
    }
    pthread_mutex_unlock(&doc->doc_mu);

    pthread_mutex_lock(&doc->geom_mu);
    if (page >= 0 && page < doc->page_count) {
        if (!doc->geoms[page].known) atomic_fetch_add(&doc->geom_scanned, 1);
        doc->geoms[page] = g;
    }
    pthread_mutex_unlock(&doc->geom_mu);

    *out = g;
    return FV_OK;
}

void fv_scan_all_geoms(fv_doc *doc) {
    if (!doc) return;
    int n = fv_page_count(doc);
    for (int i = 0; i < n; i++) {
        fv_page_geom g;
        fv_page_geom_get(doc, i, &g);
    }
}

static fv_outline_item *convert_outline(fz_context *ctx, fz_document *fzdoc, fz_outline *ol, int *out_count) {
    int count = 0;
    for (fz_outline *it = ol; it; it = it->next) count++;
    *out_count = count;
    if (count == 0) return NULL;

    fv_outline_item *arr = (fv_outline_item *)calloc((size_t)count, sizeof(*arr));
    int i = 0;
    for (fz_outline *it = ol; it; it = it->next, i++) {
        arr[i].title = strdup(it->title ? it->title : "");
        arr[i].page_index = -1;
        arr[i].dest_y = 0.0f;
        if (it->uri) {
            fz_try(ctx) {
                fz_location loc = fz_resolve_link(ctx, fzdoc, it->uri, NULL, &arr[i].dest_y);
                arr[i].page_index = fz_page_number_from_location(ctx, fzdoc, loc);
            }
            fz_catch(ctx) {
                arr[i].page_index = -1;
            }
        }
        if (it->down) {
            arr[i].children = convert_outline(ctx, fzdoc, it->down, &arr[i].child_count);
        }
    }
    return arr;
}

fv_status fv_get_outline(fv_doc *doc, fv_outline_item **out_items, int *out_count) {
    if (!doc || !out_items || !out_count) return FV_ERR_IO;
    *out_items = NULL;
    *out_count = 0;

    pthread_mutex_lock(&doc->doc_mu);
    fz_outline *ol = NULL;
    fz_try(doc->ctx) {
        ol = fz_load_outline(doc->ctx, doc->fzdoc);
        if (ol) {
            *out_items = convert_outline(doc->ctx, doc->fzdoc, ol, out_count);
        }
    }
    fz_always(doc->ctx) {
        if (ol) fz_drop_outline(doc->ctx, ol);
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_FORMAT;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return FV_OK;
}

void fv_free_outline(fv_outline_item *items, int count) {
    if (!items) return;
    for (int i = 0; i < count; i++) {
        free(items[i].title);
        fv_free_outline(items[i].children, items[i].child_count);
    }
    free(items);
}

fv_status fv_get_links(fv_doc *doc, int page, fv_link **out_links, int *out_count) {
    if (!doc || !out_links || !out_count) return FV_ERR_IO;
    *out_links = NULL;
    *out_count = 0;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    pthread_mutex_lock(&doc->doc_mu);
    fz_page *p = NULL;
    fz_link *links = NULL;
    fz_try(doc->ctx) {
        p = fz_load_page(doc->ctx, doc->fzdoc, page);
        links = fz_load_links(doc->ctx, p);
        int count = 0;
        for (fz_link *l = links; l; l = l->next) count++;
        if (count > 0) {
            fv_link *arr = (fv_link *)calloc((size_t)count, sizeof(*arr));
            int i = 0;
            for (fz_link *l = links; l; l = l->next, i++) {
                arr[i].rect.x0 = l->rect.x0;
                arr[i].rect.y0 = l->rect.y0;
                arr[i].rect.x1 = l->rect.x1;
                arr[i].rect.y1 = l->rect.y1;
                arr[i].dest_page = -1;
                arr[i].dest_y = 0.0f;
                if (l->uri) {
                    arr[i].uri = strdup(l->uri);
                    if (fz_is_external_link(doc->ctx, l->uri)) {
                        arr[i].is_external = true;
                    } else {
                        arr[i].is_external = false;
                        fz_location loc = fz_resolve_link(doc->ctx, doc->fzdoc, l->uri, NULL, &arr[i].dest_y);
                        arr[i].dest_page = fz_page_number_from_location(doc->ctx, doc->fzdoc, loc);
                    }
                }
            }
            *out_links = arr;
            *out_count = count;
        }
    }
    fz_always(doc->ctx) {
        if (links) fz_drop_link(doc->ctx, links);
        if (p) fz_drop_page(doc->ctx, p);
    }
    fz_catch(doc->ctx) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return FV_OK;
}

void fv_free_links(fv_link *links, int count) {
    if (!links) return;
    for (int i = 0; i < count; i++) free(links[i].uri);
    free(links);
}

void fv_get_perf_stats(fv_doc *doc, fv_perf_stats *out) {
    if (!doc || !out) return;
    memset(out, 0, sizeof(*out));
    out->open_ms = doc->open_ms;
    out->pages_total = fv_page_count(doc);
    out->geom_scanned = atomic_load(&doc->geom_scanned);

    pthread_mutex_lock(&doc->tiles.mu);
    out->tile_cache_bytes = doc->tiles.used_bytes;
    out->tile_cache_budget = doc->tiles.budget_bytes;
    out->tile_cache_hits = doc->tiles.hits;
    out->tile_cache_misses = doc->tiles.misses;
    pthread_mutex_unlock(&doc->tiles.mu);

    pthread_mutex_lock(&doc->dlists.mu);
    out->dlist_cache_count = doc->dlists.count;
    out->dlist_cache_cap = doc->dlists.capacity;
    pthread_mutex_unlock(&doc->dlists.mu);

    pthread_mutex_lock(&doc->stexts.mu);
    out->stext_cache_count = doc->stexts.count;
    out->stext_cache_cap = doc->stexts.capacity;
    pthread_mutex_unlock(&doc->stexts.mu);

    pthread_mutex_lock(&doc->rq.mu);
    out->queue_depth = doc->rq.count;
    pthread_mutex_unlock(&doc->rq.mu);

    out->worker_count = doc->worker_count;
    uint64_t total = atomic_load(&doc->total_tiles_rendered);
    uint64_t last_us = atomic_load(&doc->last_tile_us);
    uint64_t total_us = atomic_load(&doc->total_tile_us);
    out->total_tiles_rendered = total;
    out->last_tile_ms = (double)last_us / 1000.0;
    out->avg_tile_ms = total > 0 ? ((double)total_us / (double)total) / 1000.0 : 0.0;
    out->index_ready = atomic_load(&doc->index.ready);
    out->index_pages_done = atomic_load(&doc->index.pages_done);
    out->rss_bytes = fv_process_rss_bytes();
}
