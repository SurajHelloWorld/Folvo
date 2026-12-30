#include "folvo_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static int norm_rot(int deg) {
    int r = ((deg % 360) + 360) % 360;
    if (r >= 315 || r < 45) return 0;
    if (r < 135) return 90;
    if (r < 225) return 180;
    return 270;
}

static fz_matrix compute_page_ctm(fz_rect bounds, float scale, int rotation, int *out_w, int *out_h) {
    fz_matrix ctm = fz_pre_rotate(fz_scale(scale, scale), (float)rotation);
    fz_rect rb = fz_transform_rect(bounds, ctm);
    ctm = fz_concat(ctm, fz_translate(-rb.x0, -rb.y0));
    int w = (int)ceilf(rb.x1 - rb.x0);
    int h = (int)ceilf(rb.y1 - rb.y0);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return ctm;
}

fz_display_list *fv_acquire_dlist(fv_doc *doc, fz_context *tctx, int page, uint32_t rev,
                                  uint64_t layer_cfg_hash, fz_rect *out_box, bool *out_rebuilt) {
    if (out_rebuilt) *out_rebuilt = false;
    fz_display_list *dl = fv_dlist_cache_get(&doc->dlists, tctx, page, rev, layer_cfg_hash, out_box);
    if (dl) return dl;

    /* Miss: parse page under doc_mu (MuPDF forbids concurrent page loads on same doc). */
    fz_rect box = fz_empty_rect;
    pthread_mutex_lock(&doc->doc_mu);
    /* Double-check cache in case another worker just built it. */
    dl = fv_dlist_cache_get(&doc->dlists, tctx, page, rev, layer_cfg_hash, out_box);
    if (dl) {
        pthread_mutex_unlock(&doc->doc_mu);
        return dl;
    }

    /* Verify requested layer_cfg_hash matches currently applied document state before recording! */
    uint64_t cur_lhash = atomic_load(&doc->layer_cfg_hash);
    if (layer_cfg_hash != cur_lhash) {
        pthread_mutex_unlock(&doc->doc_mu);
        return NULL;
    }

    fz_page *p = NULL;
    fz_display_list *built = NULL;
    fz_var(p);
    fz_var(built);
    fz_try(doc->ctx) {
        p = fz_load_page(doc->ctx, doc->fzdoc, page);
        box = fz_bound_page(doc->ctx, p);
        built = fz_new_display_list_from_page(doc->ctx, p);
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, p);
    }
    fz_catch(doc->ctx) {
        built = NULL;
    }

    if (built) {
        if (out_rebuilt) *out_rebuilt = true;
        /* Update page geometry opportunistically if unknown */
        pthread_mutex_lock(&doc->geom_mu);
        if (page >= 0 && page < doc->page_count && !doc->geoms[page].known) {
            doc->geoms[page].width = (box.x1 - box.x0) > 1.0f ? (box.x1 - box.x0) : 612.0f;
            doc->geoms[page].height = (box.y1 - box.y0) > 1.0f ? (box.y1 - box.y0) : 792.0f;
            doc->geoms[page].rotation = 0;
            doc->geoms[page].known = true;
            atomic_fetch_add(&doc->geom_scanned, 1);
        }
        pthread_mutex_unlock(&doc->geom_mu);

        fv_dlist_cache_put(&doc->dlists, doc->ctx, page, rev, layer_cfg_hash, built, box);
        /* Return a kept handle safe for tctx (display lists share store via root lock). */
        dl = built;
        if (out_box) *out_box = box;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return dl;
}

static fv_tile_buf *rasterize_bbox(fz_context *tctx, fz_display_list *dl, fz_matrix ctm, fz_irect bbox) {
    int w = bbox.x1 - bbox.x0;
    int h = bbox.y1 - bbox.y0;
    if (w <= 0 || h <= 0) return NULL;

    fz_pixmap *pix = NULL;
    fz_device *dev = NULL;
    fv_tile_buf *out = NULL;
    fz_var(pix);
    fz_var(dev);
    fz_var(out);

    fz_try(tctx) {
        pix = fz_new_pixmap_with_bbox(tctx, fz_device_rgb(tctx), bbox, NULL, 1);
        fz_clear_pixmap_with_value(tctx, pix, 255);
        dev = fz_new_draw_device(tctx, ctm, pix);
        fz_matrix inv_ctm;
        fz_rect scissor = fz_infinite_rect;
        if (!fz_try_invert_matrix(&inv_ctm, ctm)) {
            scissor = fz_expand_rect(fz_transform_rect(fz_rect_from_irect(bbox), inv_ctm), 4.0f);
        }
        fz_run_display_list(tctx, dl, dev, fz_identity, scissor, NULL);
        fz_close_device(tctx, dev);
        fz_drop_device(tctx, dev);
        dev = NULL;

        out = fv_tile_buf_alloc(pix->w, pix->h);
        if (out) {
            if (out->stride == pix->stride) {
                memcpy(out->rgba, pix->samples, (size_t)pix->h * (size_t)pix->stride);
            } else {
                for (int y = 0; y < pix->h; y++) {
                    memcpy(out->rgba + (size_t)y * (size_t)out->stride,
                           pix->samples + (size_t)y * (size_t)pix->stride,
                           (size_t)pix->w * 4u);
                }
            }
        }
    }
    fz_always(tctx) {
        if (dev) fz_drop_device(tctx, dev);
        if (pix) fz_drop_pixmap(tctx, pix);
    }
    fz_catch(tctx) {
        if (out) {
            fv_tile_unref(out);
            out = NULL;
        }
    }
    return out;
}

static uint64_t thread_cpu_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static void execute_render_job(fv_doc *doc, fz_context *tctx, const fv_render_job *job) {
    int pcount = fv_page_count(doc);
    if (job->key.page < 0 || job->key.page >= pcount) return;

    /* Skip obsolete page or layer revision */
    uint32_t cur_rev = atomic_load(&doc->page_revs[job->key.page]);
    uint64_t cur_lhash = atomic_load(&doc->layer_cfg_hash);
    if (job->key.page_rev != cur_rev || job->key.layer_cfg_hash != cur_lhash) {
        atomic_fetch_add(&doc->skipped_stale_jobs, 1);
        return;
    }

    /* Skip if already cached (e.g. another worker finished it) */
    fv_tile_buf *existing = fv_tile_cache_get(&doc->tiles, &job->key);
    if (existing) {
        fv_tile_unref(existing);
        return;
    }

    double t0 = fv_now_ms();
    uint64_t cpu0 = thread_cpu_us();
    fz_rect box;
    fz_display_list *dl = fv_acquire_dlist(doc, tctx, job->key.page, job->key.page_rev,
                                           job->key.layer_cfg_hash, &box, NULL);
    if (!dl) return;

    int full_w = 0, full_h = 0;
    float scale = job->scale;
    if (job->is_preview) {
        float bw = box.x1 - box.x0;
        float bh = box.y1 - box.y0;
        int rot = norm_rot(job->key.rotation);
        float eff_w = (rot == 90 || rot == 270) ? bh : bw;
        if (eff_w < 1.0f) eff_w = 612.0f;
        scale = (float)job->preview_target_w / eff_w;
        if (scale < 0.05f) scale = 0.05f;
        if (scale > 1.0f) scale = 1.0f;
    }

    fz_matrix ctm = compute_page_ctm(box, scale, job->key.rotation, &full_w, &full_h);
    fz_irect bbox;
    if (job->is_preview) {
        bbox.x0 = 0;
        bbox.y0 = 0;
        bbox.x1 = full_w;
        bbox.y1 = full_h;
    } else {
        int ts = doc->cfg.tile_size;
        bbox.x0 = job->key.tile_x * ts;
        bbox.y0 = job->key.tile_y * ts;
        bbox.x1 = bbox.x0 + ts;
        bbox.y1 = bbox.y0 + ts;
        if (bbox.x1 > full_w) bbox.x1 = full_w;
        if (bbox.y1 > full_h) bbox.y1 = full_h;
    }

    fv_tile_buf *tile = NULL;
    if (bbox.x1 > bbox.x0 && bbox.y1 > bbox.y0) {
        tile = rasterize_bbox(tctx, dl, ctm, bbox);
    }
    fz_drop_display_list(tctx, dl);

    if (!tile) return;

    uint64_t elapsed_us = (uint64_t)((fv_now_ms() - t0) * 1000.0);
    uint64_t cpu_us = thread_cpu_us() - cpu0;

    /* Discard ONLY if page or layer config changed mid-render (truly wasted work) */
    if (atomic_load(&doc->page_revs[job->key.page]) != job->key.page_rev ||
        atomic_load(&doc->layer_cfg_hash) != job->key.layer_cfg_hash) {
        atomic_fetch_add(&doc->wasted_render_us, cpu_us);
        atomic_fetch_add(&doc->jobs_discarded, 1);
        fv_tile_unref(tile);
        return;
    }

    atomic_store(&doc->last_tile_us, elapsed_us);
    atomic_fetch_add(&doc->total_tile_us, elapsed_us);
    atomic_fetch_add(&doc->total_tiles_rendered, 1);
    if (job->is_preview || job->priority == 0 || job->view_gen + 2 >= atomic_load(&doc->active_gen)) {
        atomic_fetch_add(&doc->useful_render_us, cpu_us);
        atomic_fetch_add(&doc->jobs_rendered, 1);
    } else {
        /* Completed for an older camera gen, still cached and reusable as pyramid fallback */
        atomic_fetch_add(&doc->stale_cached_cpu_us, cpu_us);
        atomic_fetch_add(&doc->jobs_stale_cached, 1);
    }

    {
        struct timespec cts;
        clock_gettime(CLOCK_MONOTONIC, &cts);
        tile->created_ns = (uint64_t)cts.tv_sec * 1000000000ULL + (uint64_t)cts.tv_nsec;
        tile->render_cpu_us = cpu_us;
    }

    fv_tile_cache_put(&doc->tiles, &job->key, tile);
    fv_tile_unref(tile);

    if (doc->cfg.on_tile_ready) {
        doc->cfg.on_tile_ready(doc, job->key.page, doc->cfg.on_tile_ready_ud);
    }
}

/* ── Priority Render Worker Pool ───────────────────────────────── */
static bool job_higher_prio(const fv_render_job *a, const fv_render_job *b) {
    /* Newer generation wins first for active tiles; lower priority number wins within same gen. */
    if (a->priority != b->priority) return a->priority < b->priority;
    if (a->view_gen != b->view_gen) return a->view_gen > b->view_gen;
    return a->seq < b->seq;
}

static bool rq_pop(fv_doc *doc, fv_render_job *out) {
    fv_render_queue *q = &doc->rq;
    if (q->count == 0) return false;
    int best = 0;
    for (int i = 1; i < q->count; i++) {
        if (job_higher_prio(&q->items[i], &q->items[best])) best = i;
    }
    *out = q->items[best];
    q->items[best] = q->items[--q->count];
    return true;
}

static void rq_push(fv_doc *doc, const fv_render_job *job) {
    fv_render_queue *q = &doc->rq;
    pthread_mutex_lock(&q->mu);
    /* Deduplicate against IN-FLIGHT jobs so two workers never render the same tile */
    for (int i = 0; i < 16; i++) {
        if (q->active_valid[i] && fv_tile_key_eq(&q->active_keys[i], &job->key)) {
            atomic_fetch_add(&doc->jobs_dedup_inflight, 1);
            pthread_mutex_unlock(&q->mu);
            return;
        }
    }
    /* Deduplicate identical pending jobs */
    for (int i = 0; i < q->count; i++) {
        if (fv_tile_key_eq(&q->items[i].key, &job->key)) {
            if (job->priority < q->items[i].priority) q->items[i].priority = job->priority;
            if (job->view_gen > q->items[i].view_gen) q->items[i].view_gen = job->view_gen;
            atomic_fetch_add(&doc->jobs_dedup_pending, 1);
            pthread_mutex_unlock(&q->mu);
            return;
        }
    }
    /* Cap queue depth at 64 so rapid scrolling stays bounded and responsive */
    if (q->count >= 64) {
        int worst = 0;
        for (int i = 1; i < q->count; i++) {
            if (job_higher_prio(&q->items[worst], &q->items[i])) worst = i;
        }
        q->items[worst] = *job;
        q->items[worst].seq = ++q->next_seq;
        if (q->active_workers < q->worker_cap) pthread_cond_signal(&q->cv);
        pthread_mutex_unlock(&q->mu);
        return;
    }
    if (q->count == q->capacity) {
        int ncap = q->capacity ? q->capacity * 2 : 64;
        fv_render_job *ni = (fv_render_job *)realloc(q->items, (size_t)ncap * sizeof(*ni));
        if (!ni) {
            pthread_mutex_unlock(&q->mu);
            return;
        }
        q->items = ni;
        q->capacity = ncap;
    }
    fv_render_job copy = *job;
    copy.seq = ++q->next_seq;
    q->items[q->count++] = copy;
    if (q->active_workers < q->worker_cap) pthread_cond_signal(&q->cv);
    pthread_mutex_unlock(&q->mu);
}

typedef struct worker_arg {
    fv_doc *doc;
    int idx;
} worker_arg;

static void *render_worker_main(void *arg) {
    worker_arg *wa = (worker_arg *)arg;
    fv_doc *doc = wa->doc;
    int widx = wa->idx;
    fz_context *tctx = doc->worker_ctxs[widx];
    free(wa);

    for (;;) {
        fv_render_job job;
        pthread_mutex_lock(&doc->rq.mu);
        while ((doc->rq.count == 0 || doc->rq.active_workers >= doc->rq.worker_cap) && !doc->rq.shutdown) {
            pthread_cond_wait(&doc->rq.cv, &doc->rq.mu);
        }
        if (doc->rq.shutdown && doc->rq.count == 0) {
            pthread_mutex_unlock(&doc->rq.mu);
            break;
        }
        if (!rq_pop(doc, &job)) {
            pthread_mutex_unlock(&doc->rq.mu);
            continue;
        }
        doc->rq.active_workers++;
        if (widx >= 0 && widx < 16) {
            doc->rq.active_keys[widx] = job.key;
            doc->rq.active_valid[widx] = true;
        }
        pthread_mutex_unlock(&doc->rq.mu);

        /* Never skip permanent base previews (priority == 0 / is_preview) as stale. */
        uint64_t cur_gen = atomic_load(&doc->active_gen);
        bool stale = (!job.is_preview && job.priority > 0 && job.priority < 20 && job.view_gen + 1 < cur_gen);
        if (!stale) {
            execute_render_job(doc, tctx, &job);
        } else {
            atomic_fetch_add(&doc->skipped_stale_jobs, 1);
        }

        pthread_mutex_lock(&doc->rq.mu);
        if (widx >= 0 && widx < 16) {
            doc->rq.active_valid[widx] = false;
        }
        doc->rq.active_workers--;
        if (doc->rq.count > 0 && doc->rq.active_workers < doc->rq.worker_cap) {
            pthread_cond_signal(&doc->rq.cv);
        }
        if (doc->rq.count == 0 && doc->rq.active_workers == 0) {
            pthread_cond_broadcast(&doc->rq.idle_cv);
        }
        pthread_mutex_unlock(&doc->rq.mu);
    }
    return NULL;
}

void fv_render_pool_start(fv_doc *doc) {
    pthread_mutex_init(&doc->rq.mu, NULL);
    pthread_cond_init(&doc->rq.cv, NULL);
    pthread_cond_init(&doc->rq.idle_cv, NULL);
    doc->rq.shutdown = false;
    memset(doc->rq.active_valid, 0, sizeof(doc->rq.active_valid));

    int wc = doc->worker_count;
    int nav_cap = 1;
    const char *env_nav = getenv("FOLVO_NAV_WORKERS");
    if (env_nav && *env_nav) {
        int en = atoi(env_nav);
        if (en >= 1 && en <= wc) nav_cap = en;
    }
    doc->rq.nav_worker_cap = nav_cap;
    doc->rq.worker_cap = wc;

    doc->workers = (pthread_t *)calloc((size_t)wc, sizeof(pthread_t));
    doc->worker_ctxs = (fz_context **)calloc((size_t)wc, sizeof(fz_context *));
    for (int i = 0; i < wc; i++) {
        doc->worker_ctxs[i] = fz_clone_context(doc->ctx);
        worker_arg *wa = (worker_arg *)malloc(sizeof(*wa));
        wa->doc = doc;
        wa->idx = i;
        pthread_create(&doc->workers[i], NULL, render_worker_main, wa);
    }
}

void fv_render_set_nav_mode(fv_doc *doc, bool navigating) {
    if (!doc || !doc->workers) return;
    pthread_mutex_lock(&doc->rq.mu);
    int target = navigating ? doc->rq.nav_worker_cap : doc->worker_count;
    if (target < 1) target = 1;
    if (target != doc->rq.worker_cap) {
        doc->rq.worker_cap = target;
        if (!navigating) pthread_cond_broadcast(&doc->rq.cv);
    }
    pthread_mutex_unlock(&doc->rq.mu);
}

void fv_render_get_worker_caps(const fv_doc *doc, int *out_max, int *out_nav, int *out_cur) {
    if (!doc) {
        if (out_max) *out_max = 0;
        if (out_nav) *out_nav = 0;
        if (out_cur) *out_cur = 0;
        return;
    }
    if (out_max) *out_max = doc->worker_count;
    if (out_nav) *out_nav = doc->rq.nav_worker_cap;
    if (out_cur) *out_cur = doc->rq.worker_cap;
}

void fv_render_get_efficiency_stats(const fv_doc *doc, uint64_t *out_useful_us,
                                    uint64_t *out_wasted_us, uint64_t *out_skipped_stale) {
    if (!doc) {
        if (out_useful_us) *out_useful_us = 0;
        if (out_wasted_us) *out_wasted_us = 0;
        if (out_skipped_stale) *out_skipped_stale = 0;
        return;
    }
    if (out_useful_us) *out_useful_us = atomic_load(&doc->useful_render_us);
    if (out_wasted_us) *out_wasted_us = atomic_load(&doc->wasted_render_us);
    if (out_skipped_stale) *out_skipped_stale = atomic_load(&doc->skipped_stale_jobs);
}

void fv_render_get_perf_counters(const fv_doc *doc, fv_render_perf_counters *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!doc) return;
    out->useful_cpu_us       = atomic_load(&doc->useful_render_us);
    out->stale_cached_cpu_us = atomic_load(&doc->stale_cached_cpu_us);
    out->wasted_cpu_us       = atomic_load(&doc->wasted_render_us);
    out->jobs_rendered       = atomic_load(&doc->jobs_rendered);
    out->jobs_stale_cached   = atomic_load(&doc->jobs_stale_cached);
    out->jobs_discarded      = atomic_load(&doc->jobs_discarded);
    out->jobs_skipped_stale  = atomic_load(&doc->skipped_stale_jobs);
    out->jobs_dedup_pending  = atomic_load(&doc->jobs_dedup_pending);
    out->jobs_dedup_inflight = atomic_load(&doc->jobs_dedup_inflight);
}

void fv_render_get_tile_audit_stats(const fv_doc *doc, fv_tile_audit_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!doc) return;
    fv_tile_cache *c = (fv_tile_cache *)&doc->tiles;
    pthread_mutex_lock(&c->mu);
    out->rendered_total_count = c->put_count;
    out->rendered_total_cpu_us = c->put_cpu_us;
    out->fetched_count = c->fetched_count;
    out->fetched_cpu_us = c->fetched_cpu_us;
    out->never_fetched_evicted_count = c->evicted_unfetched_count;
    out->never_fetched_evicted_cpu_us = c->evicted_unfetched_cpu_us;
    fv_tile_entry *e = c->lru_head;
    while (e) {
        if (!e->fetched_by_ui) {
            out->never_fetched_cached_count++;
            out->never_fetched_cached_cpu_us += e->render_cpu_us;
        }
        e = e->lru_next;
    }
    pthread_mutex_unlock(&c->mu);
}

void fv_render_pool_stop(fv_doc *doc) {
    if (!doc->workers) return;
    pthread_mutex_lock(&doc->rq.mu);
    doc->rq.shutdown = true;
    doc->rq.count = 0;
    pthread_cond_broadcast(&doc->rq.cv);
    pthread_mutex_unlock(&doc->rq.mu);

    for (int i = 0; i < doc->worker_count; i++) {
        pthread_join(doc->workers[i], NULL);
        if (doc->worker_ctxs[i]) fz_drop_context(doc->worker_ctxs[i]);
    }
    free(doc->workers);
    free(doc->worker_ctxs);
    free(doc->rq.items);
    doc->workers = NULL;
    doc->worker_ctxs = NULL;
    doc->rq.items = NULL;
    doc->rq.capacity = 0;
    pthread_cond_destroy(&doc->rq.idle_cv);
    pthread_cond_destroy(&doc->rq.cv);
    pthread_mutex_destroy(&doc->rq.mu);
}

/* ── Public Render API ─────────────────────────────────────────── */
uint64_t fv_render_begin_frame(fv_doc *doc) {
    if (!doc) return 0;
    uint64_t new_gen = atomic_fetch_add(&doc->active_gen, 1) + 1;
    /* Eagerly prune obsolete non-preview pending jobs so queue stays lean */
    if (doc->workers) {
        fv_render_queue *q = &doc->rq;
        pthread_mutex_lock(&q->mu);
        int keep = 0;
        for (int i = 0; i < q->count; i++) {
            const fv_render_job *j = &q->items[i];
            bool obsolete = (!j->is_preview && j->priority > 0 && j->priority < 20 && j->view_gen + 2 < new_gen);
            if (obsolete) {
                atomic_fetch_add(&doc->skipped_stale_jobs, 1);
            } else {
                q->items[keep++] = q->items[i];
            }
        }
        q->count = keep;
        pthread_mutex_unlock(&q->mu);
    }
    return new_gen;
}

fv_tile_buf *fv_tile_get_or_queue(fv_doc *doc, int page, float scale, int rotation,
                                  int tile_x, int tile_y, int priority, uint64_t view_gen) {
    if (!doc || page < 0 || page >= fv_page_count(doc)) return NULL;
    fv_tile_key key;
    key.page = page;
    key.scale_q = (int)lroundf(scale * 1000.0f);
    if (key.scale_q < 50) key.scale_q = 50;
    key.rotation = norm_rot(rotation);
    key.tile_x = tile_x;
    key.tile_y = tile_y;
    key.page_rev = atomic_load(&doc->page_revs[page]);
    key.layer_cfg_hash = atomic_load(&doc->layer_cfg_hash);

    fv_tile_buf *hit = fv_tile_cache_get(&doc->tiles, &key);
    if (hit) {
        fv_tile_cache_mark_fetched(&doc->tiles, &key);
        return hit;
    }

    fv_render_job job;
    memset(&job, 0, sizeof(job));
    job.key = key;
    job.scale = (float)key.scale_q / 1000.0f;
    job.is_preview = 0;
    job.priority = priority;
    job.view_gen = view_gen;
    rq_push(doc, &job);
    return NULL;
}

fv_tile_buf *fv_preview_get_or_queue(fv_doc *doc, int page, int target_width, int rotation,
                                     uint64_t view_gen) {
    if (!doc || page < 0 || page >= fv_page_count(doc)) return NULL;
    if (target_width < 64) target_width = 64;
    if (target_width > 1536) target_width = 1536;

    fv_tile_key key;
    key.page = page;
    key.scale_q = 0;
    key.rotation = norm_rot(rotation);
    key.tile_x = -1;
    key.tile_y = target_width;
    key.page_rev = atomic_load(&doc->page_revs[page]);
    key.layer_cfg_hash = atomic_load(&doc->layer_cfg_hash);

    fv_tile_buf *hit = fv_tile_cache_get(&doc->tiles, &key);
    if (hit) {
        fv_tile_cache_mark_fetched(&doc->tiles, &key);
        return hit;
    }

    fv_render_job job;
    memset(&job, 0, sizeof(job));
    job.key = key;
    job.is_preview = 1;
    job.preview_target_w = target_width;
    job.priority = 0; /* Permanent base preview always renders first */
    job.view_gen = view_gen;
    rq_push(doc, &job);
    return NULL;
}

fv_status fv_render_page_sync(fv_doc *doc, int page, float scale, int rotation, fv_tile_buf **out) {
    if (!doc || !out) return FV_ERR_IO;
    *out = NULL;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;
    if (scale < 0.05f) scale = 0.05f;

    uint32_t rev = atomic_load(&doc->page_revs[page]);
    uint64_t lhash = atomic_load(&doc->layer_cfg_hash);
    fz_rect box;
    fz_display_list *dl = fv_acquire_dlist(doc, doc->ctx, page, rev, lhash, &box, NULL);
    if (!dl) return FV_ERR_INTERNAL;

    int fw = 0, fh = 0;
    fz_matrix ctm = compute_page_ctm(box, scale, norm_rot(rotation), &fw, &fh);
    fz_irect bbox = {0, 0, fw, fh};

    fz_context *tctx = fz_clone_context(doc->ctx);
    fv_tile_buf *buf = rasterize_bbox(tctx, dl, ctm, bbox);
    fz_drop_display_list(tctx, dl);
    fz_drop_context(tctx);

    if (!buf) return FV_ERR_MEMORY;
    *out = buf;
    return FV_OK;
}

fv_status fv_render_page_clipped_exact(fv_doc *doc, int page, float scale, int rotation,
                                       int x0, int y0, int x1, int y1,
                                       bool use_display_list, fv_tile_buf **out) {
    if (!doc || !out) return FV_ERR_IO;
    *out = NULL;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;
    if (scale < 0.05f) scale = 0.05f;
    if (x1 <= x0 || y1 <= y0) return FV_ERR_RANGE;

    fz_irect bbox = {x0, y0, x1, y1};
    int rot = norm_rot(rotation);

    if (use_display_list) {
        uint32_t rev = atomic_load(&doc->page_revs[page]);
        uint64_t lhash = atomic_load(&doc->layer_cfg_hash);
        fz_rect box;
        fz_display_list *dl = fv_acquire_dlist(doc, doc->ctx, page, rev, lhash, &box, NULL);
        if (!dl) return FV_ERR_INTERNAL;
        int fw = 0, fh = 0;
        fz_matrix ctm = compute_page_ctm(box, scale, rot, &fw, &fh);
        fz_context *tctx = fz_clone_context(doc->ctx);
        fv_tile_buf *buf = rasterize_bbox(tctx, dl, ctm, bbox);
        fz_drop_display_list(tctx, dl);
        fz_drop_context(tctx);
        if (!buf) return FV_ERR_MEMORY;
        *out = buf;
        return FV_OK;
    }

    /* Direct stock MuPDF render under doc_mu (reference ground truth). */
    fv_tile_buf *res = NULL;
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    fz_page *p = NULL;
    fz_pixmap *pix = NULL;
    fz_device *dev = NULL;
    fz_var(p); fz_var(pix); fz_var(dev); fz_var(res);
    fz_try(doc->ctx) {
        p = fz_load_page(doc->ctx, doc->fzdoc, page);
        fz_rect box = fz_bound_page(doc->ctx, p);
        int fw = 0, fh = 0;
        fz_matrix ctm = compute_page_ctm(box, scale, rot, &fw, &fh);
        pix = fz_new_pixmap_with_bbox(doc->ctx, fz_device_rgb(doc->ctx), bbox, NULL, 1);
        fz_clear_pixmap_with_value(doc->ctx, pix, 255);
        dev = fz_new_draw_device(doc->ctx, ctm, pix);
        fz_run_page(doc->ctx, p, dev, fz_identity, NULL);
        fz_close_device(doc->ctx, dev);
        fz_drop_device(doc->ctx, dev);
        dev = NULL;
        res = fv_tile_buf_alloc(pix->w, pix->h);
        if (res) {
            for (int y = 0; y < pix->h; y++) {
                memcpy(res->rgba + (size_t)y * (size_t)res->stride,
                       pix->samples + (size_t)y * (size_t)pix->stride,
                       (size_t)pix->w * 4u);
            }
        }
    }
    fz_always(doc->ctx) {
        if (dev) fz_drop_device(doc->ctx, dev);
        if (pix) fz_drop_pixmap(doc->ctx, pix);
        if (p) fz_drop_page(doc->ctx, p);
    }
    fz_catch(doc->ctx) {
        if (res) { fv_tile_unref(res); res = NULL; }
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    if (st != FV_OK) return st;
    if (!res) return FV_ERR_MEMORY;
    *out = res;
    return FV_OK;
}

fv_status fv_render_region_sync(fv_doc *doc, int page, fv_rect clip, float scale, int rotation, fv_tile_buf **out) {
    if (!doc || !out) return FV_ERR_IO;
    *out = NULL;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;
    if (scale < 0.05f) scale = 0.05f;

    uint32_t rev = atomic_load(&doc->page_revs[page]);
    uint64_t lhash = atomic_load(&doc->layer_cfg_hash);
    fz_rect box;
    fz_display_list *dl = fv_acquire_dlist(doc, doc->ctx, page, rev, lhash, &box, NULL);
    if (!dl) return FV_ERR_INTERNAL;

    int fw = 0, fh = 0;
    fz_matrix ctm = compute_page_ctm(box, scale, norm_rot(rotation), &fw, &fh);
    fz_rect rclip = {clip.x0, clip.y0, clip.x1, clip.y1};
    rclip = fz_transform_rect(rclip, ctm);
    fz_irect bbox = fz_round_rect(rclip);
    if (bbox.x0 < 0) bbox.x0 = 0;
    if (bbox.y0 < 0) bbox.y0 = 0;
    if (bbox.x1 > fw) bbox.x1 = fw;
    if (bbox.y1 > fh) bbox.y1 = fh;
    if (bbox.x1 <= bbox.x0 || bbox.y1 <= bbox.y0) {
        fz_drop_display_list(doc->ctx, dl);
        return FV_ERR_RANGE;
    }

    fz_context *tctx = fz_clone_context(doc->ctx);
    fv_tile_buf *buf = rasterize_bbox(tctx, dl, ctm, bbox);
    fz_drop_display_list(tctx, dl);
    fz_drop_context(tctx);

    if (!buf) return FV_ERR_MEMORY;
    *out = buf;
    return FV_OK;
}

void fv_render_wait_idle(fv_doc *doc) {
    if (!doc || !doc->workers) return;
    pthread_mutex_lock(&doc->rq.mu);
    while (doc->rq.count > 0 || doc->rq.active_workers > 0) {
        pthread_cond_wait(&doc->rq.idle_cv, &doc->rq.mu);
    }
    pthread_mutex_unlock(&doc->rq.mu);
}

void fv_invalidate_page(fv_doc *doc, int page) {
    if (!doc || page < 0 || page >= fv_page_count(doc)) return;
    atomic_fetch_add(&doc->page_revs[page], 1);
    fv_tile_cache_invalidate_page(&doc->tiles, page);
    pthread_mutex_lock(&doc->doc_mu);
    fv_dlist_cache_invalidate_page(&doc->dlists, doc->ctx, page);
    fv_stext_cache_invalidate_page(&doc->stexts, doc->ctx, page);
    pthread_mutex_unlock(&doc->doc_mu);
    fv_index_invalidate_page(&doc->index, page);
}

void fv_invalidate_all(fv_doc *doc) {
    if (!doc) return;
    int n = fv_page_count(doc);
    for (int i = 0; i < n; i++) {
        atomic_fetch_add(&doc->page_revs[i], 1);
    }
    fv_tile_cache_clear(&doc->tiles);
    pthread_mutex_lock(&doc->doc_mu);
    fv_dlist_cache_clear(&doc->dlists, doc->ctx);
    fv_stext_cache_clear(&doc->stexts, doc->ctx);
    pthread_mutex_unlock(&doc->doc_mu);
    fv_index_reset(&doc->index);
}

/* Warm sepia/slate dark-mode inversion (zero re-render!). */
void fv_invert_rgba_buf(uint8_t *rgba, int width, int height, int stride) {
    static uint8_t lut_r[256], lut_g[256], lut_b[256];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < 256; i++) {
            float v = 1.0f - (float)i / 255.0f;
            /* Lift pure black slightly to comfortable charcoal (#16181c) and soften bright white (#e2e6ec) */
            float r = 22.0f + v * 204.0f;
            float g = 24.0f + v * 206.0f;
            float b = 28.0f + v * 208.0f;
            lut_r[i] = (uint8_t)(r > 255.0f ? 255 : r);
            lut_g[i] = (uint8_t)(g > 255.0f ? 255 : g);
            lut_b[i] = (uint8_t)(b > 255.0f ? 255 : b);
        }
        init = true;
    }
    for (int y = 0; y < height; y++) {
        uint8_t *row = rgba + (size_t)y * (size_t)stride;
        for (int x = 0; x < width; x++) {
            uint8_t r = row[0], g = row[1], b = row[2];
            /* Preserve chroma slightly by blending luminance-inverted color with inverted channels */
            row[0] = lut_r[r];
            row[1] = lut_g[g];
            row[2] = lut_b[b];
            row += 4;
        }
    }
}
