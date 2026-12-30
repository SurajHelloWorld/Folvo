#include "folvo_internal.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static double thread_cpu_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

typedef struct layer_q_item {
    fv_layer_change *changes;
    int count;
    uint64_t req_seq;
} layer_q_item;

typedef struct view_q_item {
    fv_view_req req;
} view_q_item;

typedef struct snap_node {
    fv_snapshot snap;
    struct snap_node *next;
} snap_node;

struct fv_session {
    fv_doc *doc;
    fv_sched_policy policy;

    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_cond_t idle_cv;
    pthread_t worker;
    fz_context *worker_ctx;
    bool shutdown;
    bool busy;

    /* Latest requested generation (bumped on cancel/new submit) */
    _Atomic uint64_t active_gen;
    _Atomic uint64_t next_snap_seq;
    _Atomic uint64_t next_layer_req_seq;

    /* Bounded FIFO/merge view demand queue */
    view_q_item *view_q;
    int view_q_head;
    int view_q_count;
    int view_q_cap;

    /* Ordered layer change queue (acknowledged immediately on submit!) */
    layer_q_item *layer_q;
    int layer_q_head;
    int layer_q_count;
    int layer_q_cap;

    /* Completed snapshot queue (non-blocking acquire!) */
    pthread_mutex_t snap_mu;
    snap_node *snap_head;
    snap_node *snap_tail;
    int snap_count;
    int snap_cap;

    /* Stats */
    fv_session_stats stats;
};

static bool rect_can_merge(const fv_view_req *a, const fv_view_req *b) {
    if (a->page != b->page || a->rotation != b->rotation ||
        a->generation != b->generation || a->scale != b->scale) {
        return false;
    }
    /* Merge if overlapping or directly adjacent on either axis (within 2 px). */
    bool x_adj = !(a->view_x1 + 2 < b->view_x0 || b->view_x1 + 2 < a->view_x0);
    bool y_adj = !(a->view_y1 + 2 < b->view_y0 || b->view_y1 + 2 < a->view_y0);
    bool same_y = (a->view_y0 == b->view_y0 && a->view_y1 == b->view_y1);
    bool same_x = (a->view_x0 == b->view_x0 && a->view_x1 == b->view_x1);
    return (same_y && x_adj) || (same_x && y_adj) || (x_adj && y_adj);
}

static void push_snapshot(fv_session *s, fv_snapshot snap) {
    snap_node *node = (snap_node *)calloc(1, sizeof(*node));
    if (!node) {
        for (int i = 0; i < snap.tile_count; i++) fv_tile_unref(snap.tiles[i].buf);
        free(snap.tiles);
        return;
    }
    node->snap = snap;
    pthread_mutex_lock(&s->snap_mu);
    /* Drop oldest unacquired snapshot if queue is full (keep memory strictly bounded). */
    while (s->snap_count >= s->snap_cap && s->snap_head) {
        snap_node *old = s->snap_head;
        s->snap_head = old->next;
        if (!s->snap_head) s->snap_tail = NULL;
        s->snap_count--;
        for (int i = 0; i < old->snap.tile_count; i++) fv_tile_unref(old->snap.tiles[i].buf);
        free(old->snap.tiles);
        free(old);
    }
    if (s->snap_tail) s->snap_tail->next = node;
    else s->snap_head = node;
    s->snap_tail = node;
    s->snap_count++;
    pthread_mutex_unlock(&s->snap_mu);
}

static void clear_view_q_locked(fv_session *s) {
    s->view_q_head = 0;
    s->view_q_count = 0;
}

static void process_layer_item(fv_session *s, layer_q_item *item) {
    if (item->count > 0 && item->changes) {
        fv_layer_apply_batch(s->doc, item->changes, item->count, NULL, NULL);
    }
    free(item->changes);
    pthread_mutex_lock(&s->mu);
    s->stats.layer_applied++;
    pthread_mutex_unlock(&s->mu);
}

static void process_view_req(fv_session *s, const fv_view_req *req) {
    fv_doc *doc = s->doc;
    uint64_t start_gen = atomic_load(&s->active_gen);
    if (req->generation < start_gen) {
        pthread_mutex_lock(&s->mu);
        s->stats.jobs_dropped_stale++;
        pthread_mutex_unlock(&s->mu);
        return;
    }

    int pcount = fv_page_count(doc);
    if (req->page < 0 || req->page >= pcount) return;

    int x0 = req->view_x0, y0 = req->view_y0, x1 = req->view_x1, y1 = req->view_y1;
    if (x1 <= x0 || y1 <= y0) return;

    double wall0 = fv_now_ms();
    double cpu0 = thread_cpu_ms();

    uint32_t page_rev = atomic_load(&doc->page_revs[req->page]);
    uint64_t layer_rev = atomic_load(&doc->layer_rev);
    uint64_t layer_hash = atomic_load(&doc->layer_cfg_hash);

    /* Acquire immutable display list keyed by (page, page_rev, layer_cfg_hash) */
    bool rebuilt = false;
    fz_rect bounds = fz_empty_rect;
    fz_display_list *dl = fv_acquire_dlist(doc, s->worker_ctx, req->page, page_rev,
                                           layer_hash, &bounds, &rebuilt);

    pthread_mutex_lock(&s->mu);
    if (rebuilt) s->stats.dlist_rebuilds++;
    else if (dl) s->stats.dlist_cache_hits++;
    pthread_mutex_unlock(&s->mu);

    if (!dl) {
        /* Layer state changed mid-acquire or format error — do not publish stale pixels! */
        pthread_mutex_lock(&s->mu);
        s->stats.jobs_dropped_stale++;
        s->stats.wasted_stale_cpu_ms += (thread_cpu_ms() - cpu0);
        pthread_mutex_unlock(&s->mu);
        return;
    }

    /* Check cancellation / layer change before starting raster */
    if (req->generation < atomic_load(&s->active_gen) ||
        atomic_load(&doc->layer_cfg_hash) != layer_hash ||
        atomic_load(&doc->page_revs[req->page]) != page_rev) {
        fz_drop_display_list(s->worker_ctx, dl);
        pthread_mutex_lock(&s->mu);
        s->stats.jobs_dropped_stale++;
        s->stats.wasted_stale_cpu_ms += (thread_cpu_ms() - cpu0);
        pthread_mutex_unlock(&s->mu);
        return;
    }

    int rot = ((req->rotation % 360) + 360) % 360;
    float scale = req->scale > 0.05f ? req->scale : 0.05f;
    fz_matrix ctm = fz_pre_rotate(fz_scale(scale, scale), (float)rot);
    fz_rect rb = fz_transform_rect(bounds, ctm);
    ctm = fz_concat(ctm, fz_translate(-rb.x0, -rb.y0));
    fz_irect bbox = {x0, y0, x1, y1};

    fz_pixmap *pix = NULL;
    fz_device *dev = NULL;
    fv_tile_buf *buf = NULL;
    fz_var(pix); fz_var(dev); fz_var(buf);
    fz_try(s->worker_ctx) {
        pix = fz_new_pixmap_with_bbox(s->worker_ctx, fz_device_rgb(s->worker_ctx), bbox, NULL, 1);
        fz_clear_pixmap_with_value(s->worker_ctx, pix, 255);
        dev = fz_new_draw_device(s->worker_ctx, ctm, pix);
        fz_matrix inv_ctm;
        fz_rect scissor = fz_infinite_rect;
        if (!fz_try_invert_matrix(&inv_ctm, ctm)) {
            scissor = fz_expand_rect(fz_transform_rect(fz_rect_from_irect(bbox), inv_ctm), 4.0f);
        }
        fz_run_display_list(s->worker_ctx, dl, dev, fz_identity, scissor, NULL);
        fz_close_device(s->worker_ctx, dev);
        fz_drop_device(s->worker_ctx, dev);
        dev = NULL;
        buf = fv_tile_buf_alloc(pix->w, pix->h);
        if (buf) {
            for (int y = 0; y < pix->h; y++) {
                memcpy(buf->rgba + (size_t)y * (size_t)buf->stride,
                       pix->samples + (size_t)y * (size_t)pix->stride,
                       (size_t)pix->w * 4u);
            }
        }
    }
    fz_always(s->worker_ctx) {
        if (dev) fz_drop_device(s->worker_ctx, dev);
        if (pix) fz_drop_pixmap(s->worker_ctx, pix);
    }
    fz_catch(s->worker_ctx) {
        if (buf) { fv_tile_unref(buf); buf = NULL; }
    }
    fz_drop_display_list(s->worker_ctx, dl);

    double wall_ms = fv_now_ms() - wall0;
    double cpu_ms = thread_cpu_ms() - cpu0;

    /* Recheck generation, page_rev, and layer_cfg_hash AT PUBLICATION (zero stale pixels!) */
    bool stale = (req->generation < atomic_load(&s->active_gen) ||
                  atomic_load(&doc->layer_cfg_hash) != layer_hash ||
                  atomic_load(&doc->page_revs[req->page]) != page_rev);
    if (!buf || stale) {
        if (buf) fv_tile_unref(buf);
        pthread_mutex_lock(&s->mu);
        s->stats.jobs_dropped_stale++;
        s->stats.wasted_stale_cpu_ms += cpu_ms;
        pthread_mutex_unlock(&s->mu);
        return;
    }

    fv_snapshot snap;
    memset(&snap, 0, sizeof(snap));
    snap.status = FV_SNAP_FINAL;
    snap.generation = req->generation;
    snap.seq = atomic_fetch_add(&s->next_snap_seq, 1) + 1;
    snap.page = req->page;
    snap.page_rev = page_rev;
    snap.layer_rev = layer_rev;
    snap.layer_cfg_hash = layer_hash;
    snap.scale = scale;
    snap.view_x0 = x0; snap.view_y0 = y0;
    snap.view_x1 = x1; snap.view_y1 = y1;
    snap.publish_ms = fv_now_ms();
    snap.job_wall_ms = wall_ms;
    snap.job_cpu_ms = cpu_ms;
    snap.tile_count = 1;
    snap.tiles = (fv_snap_tile *)calloc(1, sizeof(fv_snap_tile));
    snap.tiles[0].buf = buf;
    snap.tiles[0].dst_x = x0;
    snap.tiles[0].dst_y = y0;
    snap.tiles[0].w = buf->width;
    snap.tiles[0].h = buf->height;
    snap.tiles[0].is_preview = false;
    snap.exact_complete = true;

    pthread_mutex_lock(&s->mu);
    s->stats.jobs_dispatched++;
    s->stats.snapshots_published++;
    s->stats.last_job_wall_ms = wall_ms;
    s->stats.total_job_cpu_ms += cpu_ms;
    pthread_mutex_unlock(&s->mu);

    push_snapshot(s, snap);
}

static void *session_worker_main(void *arg) {
    fv_session *s = (fv_session *)arg;
    for (;;) {
        bool have_layer = false;
        layer_q_item litem = {0};
        bool have_view = false;
        fv_view_req vreq = {0};

        pthread_mutex_lock(&s->mu);
        while (!s->shutdown && s->layer_q_count == 0 && s->view_q_count == 0) {
            pthread_cond_wait(&s->cv, &s->mu);
        }
        if (s->shutdown && s->layer_q_count == 0 && s->view_q_count == 0) {
            pthread_mutex_unlock(&s->mu);
            break;
        }
        /* Always drain pending ordered layer mutations BEFORE rendering new views! */
        if (s->layer_q_count > 0) {
            litem = s->layer_q[s->layer_q_head];
            s->layer_q_head = (s->layer_q_head + 1) % s->layer_q_cap;
            s->layer_q_count--;
            have_layer = true;
            s->busy = true;
        } else if (s->view_q_count > 0) {
            vreq = s->view_q[s->view_q_head].req;
            s->view_q_head = (s->view_q_head + 1) % s->view_q_cap;
            s->view_q_count--;
            have_view = true;
            s->busy = true;

            /* MERGE_DUE: coalesce any already-queued adjacent/overlapping strips with zero wait! */
            if (s->policy == FV_SCHED_MERGE_DUE && s->view_q_count > 0) {
                int remaining = s->view_q_count;
                int kept = 0;
                int read_idx = s->view_q_head;
                int write_idx = s->view_q_head;
                for (int i = 0; i < remaining; i++) {
                    fv_view_req cand = s->view_q[read_idx].req;
                    read_idx = (read_idx + 1) % s->view_q_cap;
                    if (rect_can_merge(&vreq, &cand)) {
                        if (cand.view_x0 < vreq.view_x0) vreq.view_x0 = cand.view_x0;
                        if (cand.view_y0 < vreq.view_y0) vreq.view_y0 = cand.view_y0;
                        if (cand.view_x1 > vreq.view_x1) vreq.view_x1 = cand.view_x1;
                        if (cand.view_y1 > vreq.view_y1) vreq.view_y1 = cand.view_y1;
                        s->stats.jobs_merged++;
                    } else {
                        s->view_q[write_idx].req = cand;
                        write_idx = (write_idx + 1) % s->view_q_cap;
                        kept++;
                    }
                }
                s->view_q_count = kept;
            }
        }
        pthread_mutex_unlock(&s->mu);

        if (have_layer) process_layer_item(s, &litem);
        else if (have_view) process_view_req(s, &vreq);

        pthread_mutex_lock(&s->mu);
        s->busy = false;
        if (s->layer_q_count == 0 && s->view_q_count == 0) {
            pthread_cond_broadcast(&s->idle_cv);
        }
        pthread_mutex_unlock(&s->mu);
    }
    return NULL;
}

fv_session *fv_session_create(fv_doc *doc, fv_sched_policy policy) {
    if (!doc) return NULL;
    fv_session *s = (fv_session *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->doc = doc;
    s->policy = policy;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    pthread_cond_init(&s->idle_cv, NULL);
    pthread_mutex_init(&s->snap_mu, NULL);

    atomic_init(&s->active_gen, 1);
    atomic_init(&s->next_snap_seq, 0);
    atomic_init(&s->next_layer_req_seq, 0);

    s->view_q_cap = 128;
    s->view_q = (view_q_item *)calloc((size_t)s->view_q_cap, sizeof(view_q_item));
    s->layer_q_cap = 128;
    s->layer_q = (layer_q_item *)calloc((size_t)s->layer_q_cap, sizeof(layer_q_item));
    s->snap_cap = 64;

    s->worker_ctx = fz_clone_context(doc->ctx);
    pthread_create(&s->worker, NULL, session_worker_main, s);
    return s;
}

void fv_session_destroy(fv_session *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    s->shutdown = true;
    clear_view_q_locked(s);
    while (s->layer_q_count > 0) {
        free(s->layer_q[s->layer_q_head].changes);
        s->layer_q_head = (s->layer_q_head + 1) % s->layer_q_cap;
        s->layer_q_count--;
    }
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);

    pthread_join(s->worker, NULL);
    if (s->worker_ctx) fz_drop_context(s->worker_ctx);

    pthread_mutex_lock(&s->snap_mu);
    snap_node *n = s->snap_head;
    while (n) {
        snap_node *next = n->next;
        for (int i = 0; i < n->snap.tile_count; i++) fv_tile_unref(n->snap.tiles[i].buf);
        free(n->snap.tiles);
        free(n);
        n = next;
    }
    s->snap_head = s->snap_tail = NULL;
    s->snap_count = 0;
    pthread_mutex_unlock(&s->snap_mu);

    free(s->view_q);
    free(s->layer_q);
    pthread_mutex_destroy(&s->snap_mu);
    pthread_cond_destroy(&s->idle_cv);
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

fv_status fv_session_submit_view(fv_session *s, const fv_view_req *req) {
    if (!s || !req) return FV_ERR_IO;
    double t0 = fv_now_ms();

    pthread_mutex_lock(&s->mu);
    if (req->generation > atomic_load(&s->active_gen)) {
        atomic_store(&s->active_gen, req->generation);
    }
    /* Drop oldest if demand queue saturated */
    if (s->view_q_count == s->view_q_cap) {
        s->view_q_head = (s->view_q_head + 1) % s->view_q_cap;
        s->view_q_count--;
        s->stats.jobs_dropped_stale++;
    }
    int tail = (s->view_q_head + s->view_q_count) % s->view_q_cap;
    s->view_q[tail].req = *req;
    s->view_q_count++;
    s->stats.submits++;
    double dt = fv_now_ms() - t0;
    if (dt > s->stats.max_submit_ms) s->stats.max_submit_ms = dt;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return FV_OK;
}

bool fv_session_acquire_snapshot(fv_session *s, fv_snapshot *out) {
    if (!s || !out) return false;
    double t0 = fv_now_ms();
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&s->snap_mu);
    snap_node *n = s->snap_head;
    if (!n) {
        pthread_mutex_unlock(&s->snap_mu);
        return false;
    }
    s->snap_head = n->next;
    if (!s->snap_head) s->snap_tail = NULL;
    s->snap_count--;
    pthread_mutex_unlock(&s->snap_mu);

    *out = n->snap;
    free(n);

    double dt = fv_now_ms() - t0;
    pthread_mutex_lock(&s->mu);
    s->stats.snapshots_acquired++;
    if (dt > s->stats.max_acquire_ms) s->stats.max_acquire_ms = dt;
    pthread_mutex_unlock(&s->mu);
    return true;
}

void fv_session_release_snapshot(fv_session *s, fv_snapshot *snap) {
    if (!s || !snap) return;
    for (int i = 0; i < snap->tile_count; i++) {
        fv_tile_unref(snap->tiles[i].buf);
    }
    free(snap->tiles);
    memset(snap, 0, sizeof(*snap));
    pthread_mutex_lock(&s->mu);
    s->stats.snapshots_released++;
    pthread_mutex_unlock(&s->mu);
}

fv_status fv_session_request_layer(fv_session *s, int layer_id, bool enabled, uint64_t *out_req_seq) {
    fv_layer_change ch = { layer_id, enabled };
    return fv_session_request_layer_batch(s, &ch, 1, out_req_seq);
}

fv_status fv_session_request_layer_batch(fv_session *s, const fv_layer_change *changes, int count, uint64_t *out_req_seq) {
    if (!s || (!changes && count > 0)) return FV_ERR_IO;
    uint64_t seq = atomic_fetch_add(&s->next_layer_req_seq, 1) + 1;
    if (out_req_seq) *out_req_seq = seq;
    if (count <= 0) return FV_OK;

    fv_layer_change *copy = (fv_layer_change *)malloc((size_t)count * sizeof(*copy));
    if (!copy) return FV_ERR_MEMORY;
    memcpy(copy, changes, (size_t)count * sizeof(*copy));

    pthread_mutex_lock(&s->mu);
    if (s->layer_q_count == s->layer_q_cap) {
        int ncap = s->layer_q_cap * 2;
        layer_q_item *nq = (layer_q_item *)calloc((size_t)ncap, sizeof(*nq));
        if (nq) {
            for (int i = 0; i < s->layer_q_count; i++) {
                nq[i] = s->layer_q[(s->layer_q_head + i) % s->layer_q_cap];
            }
            free(s->layer_q);
            s->layer_q = nq;
            s->layer_q_head = 0;
            s->layer_q_cap = ncap;
        }
    }
    int tail = (s->layer_q_head + s->layer_q_count) % s->layer_q_cap;
    s->layer_q[tail].changes = copy;
    s->layer_q[tail].count = count;
    s->layer_q[tail].req_seq = seq;
    s->layer_q_count++;
    s->stats.layer_requests++;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return FV_OK;
}

void fv_session_cancel(fv_session *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    atomic_fetch_add(&s->active_gen, 1);
    s->stats.jobs_dropped_stale += (uint64_t)s->view_q_count;
    clear_view_q_locked(s);
    pthread_mutex_unlock(&s->mu);
}

void fv_session_wait_idle(fv_session *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    while (s->busy || s->layer_q_count > 0 || s->view_q_count > 0) {
        pthread_cond_wait(&s->idle_cv, &s->mu);
    }
    pthread_mutex_unlock(&s->mu);
}

void fv_session_get_stats(fv_session *s, fv_session_stats *out) {
    if (!s || !out) return;
    pthread_mutex_lock(&s->mu);
    *out = s->stats;
    pthread_mutex_unlock(&s->mu);
}

void fv_session_reset_stats(fv_session *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    memset(&s->stats, 0, sizeof(s->stats));
    pthread_mutex_unlock(&s->mu);
}
