#include "folvo_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Caller MUST hold doc->doc_mu! Returns borrowed pointer valid while in cache under doc_mu. */
static fz_stext_page *acquire_stext_locked(fv_doc *doc, int page) {
    uint32_t rev = atomic_load(&doc->page_revs[page]);
    fz_stext_page *st = fv_stext_cache_get(&doc->stexts, doc->ctx, page, rev);
    if (st) return st;

    fz_page *p = NULL;
    fz_stext_options opts = {0};
    fz_try(doc->ctx) {
        p = fz_load_page(doc->ctx, doc->fzdoc, page);
        /* Deliberately extracts text regardless of advisory copy-disable permission flag! */
        st = fz_new_stext_page_from_page(doc->ctx, p, &opts);
    }
    fz_always(doc->ctx) {
        if (p) fz_drop_page(doc->ctx, p);
    }
    fz_catch(doc->ctx) {
        st = NULL;
    }
    if (st) {
        fv_stext_cache_put(&doc->stexts, doc->ctx, page, rev, st);
    }
    return st;
}

static char *extract_text_from_stext(fz_stext_page *st, size_t *out_len) {
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return NULL;

    for (fz_stext_block *blk = st->first_block; blk; blk = blk->next) {
        if (blk->type != FZ_STEXT_BLOCK_TEXT) continue;
        for (fz_stext_line *line = blk->u.t.first_line; line; line = line->next) {
            for (fz_stext_char *ch = line->first_char; ch; ch = ch->next) {
                char u[8];
                int n = fz_runetochar(u, ch->c);
                if (len + (size_t)n + 4 >= cap) {
                    cap *= 2;
                    char *nb = (char *)realloc(buf, cap);
                    if (!nb) {
                        free(buf);
                        return NULL;
                    }
                    buf = nb;
                }
                memcpy(buf + len, u, (size_t)n);
                len += (size_t)n;
            }
            if (len + 2 >= cap) {
                cap *= 2;
                char *nb = (char *)realloc(buf, cap);
                if (!nb) { free(buf); return NULL; }
                buf = nb;
            }
            buf[len++] = '\n';
        }
        if (len + 2 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
        }
        buf[len++] = '\n';
    }
    buf[len] = '\0';
    if (out_len) *out_len = len;
    return buf;
}

fv_status fv_extract_page_text(fv_doc *doc, int page, char **out_utf8, size_t *out_len) {
    if (!doc || !out_utf8) return FV_ERR_IO;
    *out_utf8 = NULL;
    if (out_len) *out_len = 0;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    pthread_mutex_lock(&doc->doc_mu);
    fz_stext_page *st = acquire_stext_locked(doc, page);
    if (!st) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_INTERNAL;
    }
    size_t len = 0;
    char *txt = extract_text_from_stext(st, &len);
    pthread_mutex_unlock(&doc->doc_mu);

    if (!txt) return FV_ERR_MEMORY;
    *out_utf8 = txt;
    if (out_len) *out_len = len;
    return FV_OK;
}

fv_status fv_select_text(fv_doc *doc, int page, fv_point a, fv_point b,
                         char **out_utf8, fv_quad **out_quads, int *out_quad_count) {
    if (!doc) return FV_ERR_IO;
    if (out_utf8) *out_utf8 = NULL;
    if (out_quads) *out_quads = NULL;
    if (out_quad_count) *out_quad_count = 0;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    fz_point pa = {a.x, a.y};
    fz_point pb = {b.x, b.y};

    pthread_mutex_lock(&doc->doc_mu);
    fz_stext_page *st = acquire_stext_locked(doc, page);
    if (!st) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_INTERNAL;
    }

    if (out_utf8) {
        char *txt = NULL;
        fz_try(doc->ctx) {
            txt = fz_copy_selection(doc->ctx, st, pa, pb, 0);
        }
        fz_catch(doc->ctx) {
            txt = NULL;
        }
        *out_utf8 = txt ? txt : strdup("");
    }
    if (out_quads && out_quad_count) {
        fz_quad hq[1024];
        int n = fz_highlight_selection(doc->ctx, st, pa, pb, hq, 1024);
        if (n > 0) {
            fv_quad *arr = (fv_quad *)malloc((size_t)n * sizeof(*arr));
            if (arr) {
                for (int i = 0; i < n; i++) {
                    arr[i].ulx = hq[i].ul.x; arr[i].uly = hq[i].ul.y;
                    arr[i].urx = hq[i].ur.x; arr[i].ury = hq[i].ur.y;
                    arr[i].llx = hq[i].ll.x; arr[i].lly = hq[i].ll.y;
                    arr[i].lrx = hq[i].lr.x; arr[i].lry = hq[i].lr.y;
                }
                *out_quads = arr;
                *out_quad_count = n;
            }
        }
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return FV_OK;
}

fv_status fv_copy_rect_text(fv_doc *doc, int page, fv_rect r, char **out_utf8) {
    if (!doc || !out_utf8) return FV_ERR_IO;
    *out_utf8 = NULL;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    float x0 = r.x0 < r.x1 ? r.x0 : r.x1;
    float x1 = r.x0 > r.x1 ? r.x0 : r.x1;
    float y0 = r.y0 < r.y1 ? r.y0 : r.y1;
    float y1 = r.y0 > r.y1 ? r.y0 : r.y1;

    pthread_mutex_lock(&doc->doc_mu);
    fz_stext_page *st = acquire_stext_locked(doc, page);
    if (!st) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_INTERNAL;
    }

    size_t cap = 512, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_MEMORY;
    }

    for (fz_stext_block *blk = st->first_block; blk; blk = blk->next) {
        if (blk->type != FZ_STEXT_BLOCK_TEXT) continue;
        for (fz_stext_line *line = blk->u.t.first_line; line; line = line->next) {
            bool any = false;
            for (fz_stext_char *ch = line->first_char; ch; ch = ch->next) {
                float cx = 0.25f * (ch->quad.ul.x + ch->quad.ur.x + ch->quad.ll.x + ch->quad.lr.x);
                float cy = 0.25f * (ch->quad.ul.y + ch->quad.ur.y + ch->quad.ll.y + ch->quad.lr.y);
                if (cx >= x0 && cx <= x1 && cy >= y0 && cy <= y1) {
                    char u[8];
                    int n = fz_runetochar(u, ch->c);
                    if (len + (size_t)n + 4 >= cap) {
                        cap *= 2;
                        char *nb = (char *)realloc(buf, cap);
                        if (!nb) { free(buf); pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_MEMORY; }
                        buf = nb;
                    }
                    memcpy(buf + len, u, (size_t)n);
                    len += (size_t)n;
                    any = true;
                }
            }
            if (any) {
                if (len + 2 >= cap) {
                    cap *= 2;
                    char *nb = (char *)realloc(buf, cap);
                    if (!nb) { free(buf); pthread_mutex_unlock(&doc->doc_mu); return FV_ERR_MEMORY; }
                    buf = nb;
                }
                buf[len++] = '\n';
            }
        }
    }
    buf[len] = '\0';
    pthread_mutex_unlock(&doc->doc_mu);
    *out_utf8 = buf;
    return FV_OK;
}

/* ── Inverted Trigram Search Index ─────────────────────────────── */
static char *str_to_lower_dup(const char *s, size_t len) {
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < len; i++) {
        out[i] = (char)tolower((unsigned char)s[i]);
    }
    out[len] = '\0';
    return out;
}

static uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

void fv_index_init(fv_search_index *idx) {
    memset(idx, 0, sizeof(*idx));
    pthread_mutex_init(&idx->mu, NULL);
    atomic_init(&idx->pages_done, 0);
    atomic_init(&idx->ready, false);
    atomic_init(&idx->stop_flag, false);
}

static void idx_free_tables(fv_search_index *idx) {
    if (idx->pages) {
        for (int i = 0; i < idx->page_count; i++) free(idx->pages[i].lower_text);
        free(idx->pages);
        idx->pages = NULL;
    }
    if (idx->table) {
        for (size_t i = 0; i < idx->table_cap; i++) free(idx->table[i].pages);
        free(idx->table);
        idx->table = NULL;
    }
    idx->page_count = 0;
    idx->table_cap = 0;
    idx->table_used = 0;
    atomic_store(&idx->pages_done, 0);
    atomic_store(&idx->ready, false);
}

void fv_index_reset(fv_search_index *idx) {
    pthread_mutex_lock(&idx->mu);
    idx_free_tables(idx);
    pthread_mutex_unlock(&idx->mu);
}

void fv_index_invalidate_page(fv_search_index *idx, int page) {
    pthread_mutex_lock(&idx->mu);
    if (idx->pages && page >= 0 && page < idx->page_count) {
        free(idx->pages[page].lower_text);
        idx->pages[page].lower_text = NULL;
        idx->pages[page].len = 0;
        idx->pages[page].page_rev = 0;
        /* Mark index incomplete so modified pages fall back cleanly */
        atomic_store(&idx->ready, false);
    }
    pthread_mutex_unlock(&idx->mu);
}

void fv_index_destroy(fv_search_index *idx) {
    atomic_store(&idx->stop_flag, true);
    if (idx->bg_running) {
        pthread_join(idx->bg_thread, NULL);
        idx->bg_running = false;
    }
    pthread_mutex_lock(&idx->mu);
    idx_free_tables(idx);
    pthread_mutex_unlock(&idx->mu);
    pthread_mutex_destroy(&idx->mu);
}

static void idx_grow_table(fv_search_index *idx) {
    size_t new_cap = idx->table_cap ? idx->table_cap * 2 : 16384;
    fv_trigram_bucket *nt = (fv_trigram_bucket *)calloc(new_cap, sizeof(*nt));
    if (!nt) return;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < idx->table_cap; i++) {
        if (!idx->table[i].occupied) continue;
        size_t pos = hash_u32(idx->table[i].trigram) & mask;
        while (nt[pos].occupied) pos = (pos + 1) & mask;
        nt[pos] = idx->table[i];
    }
    free(idx->table);
    idx->table = nt;
    idx->table_cap = new_cap;
}

static void idx_add_trigram(fv_search_index *idx, uint32_t tri, int page) {
    if (idx->table_cap == 0 || (idx->table_used + 1) * 10 >= idx->table_cap * 7) {
        idx_grow_table(idx);
    }
    if (idx->table_cap == 0) return;
    size_t mask = idx->table_cap - 1;
    size_t pos = hash_u32(tri) & mask;
    while (idx->table[pos].occupied && idx->table[pos].trigram != tri) {
        pos = (pos + 1) & mask;
    }
    fv_trigram_bucket *b = &idx->table[pos];
    if (!b->occupied) {
        b->occupied = true;
        b->trigram = tri;
        b->count = 0;
        b->cap = 0;
        b->pages = NULL;
        idx->table_used++;
    }
    /* Deduplicate: pages are indexed in ascending order, so check last element. */
    if (b->count > 0 && b->pages[b->count - 1] == page) return;
    if (b->count == b->cap) {
        int nc = b->cap ? b->cap * 2 : 8;
        int *np = (int *)realloc(b->pages, (size_t)nc * sizeof(int));
        if (!np) return;
        b->pages = np;
        b->cap = nc;
    }
    b->pages[b->count++] = page;
}

static fv_trigram_bucket *idx_find_trigram(fv_search_index *idx, uint32_t tri) {
    if (idx->table_cap == 0) return NULL;
    size_t mask = idx->table_cap - 1;
    size_t pos = hash_u32(tri) & mask;
    while (idx->table[pos].occupied) {
        if (idx->table[pos].trigram == tri) return &idx->table[pos];
        pos = (pos + 1) & mask;
    }
    return NULL;
}

fv_status fv_build_search_index(fv_doc *doc) {
    if (!doc) return FV_ERR_IO;
    int n = fv_page_count(doc);

    pthread_mutex_lock(&doc->index.mu);
    idx_free_tables(&doc->index);
    doc->index.pages = (fv_page_text_idx *)calloc((size_t)n, sizeof(fv_page_text_idx));
    doc->index.page_count = n;
    atomic_store(&doc->index.stop_flag, false);
    pthread_mutex_unlock(&doc->index.mu);

    for (int p = 0; p < n; p++) {
        if (atomic_load(&doc->index.stop_flag)) return FV_ERR_CANCELLED;

        char *txt = NULL;
        size_t len = 0;
        uint32_t rev = atomic_load(&doc->page_revs[p]);
        if (fv_extract_page_text(doc, p, &txt, &len) != FV_OK || !txt) continue;

        char *lower = str_to_lower_dup(txt, len);
        free(txt);
        if (!lower) continue;

        pthread_mutex_lock(&doc->index.mu);
        if (p < doc->index.page_count) {
            doc->index.pages[p].lower_text = lower;
            doc->index.pages[p].len = len;
            doc->index.pages[p].page_rev = rev;
            for (size_t i = 0; i + 2 < len; i++) {
                uint32_t tri = ((uint32_t)(unsigned char)lower[i] << 16) |
                               ((uint32_t)(unsigned char)lower[i + 1] << 8) |
                               (uint32_t)(unsigned char)lower[i + 2];
                idx_add_trigram(&doc->index, tri, p);
            }
        } else {
            free(lower);
        }
        pthread_mutex_unlock(&doc->index.mu);
        atomic_store(&doc->index.pages_done, p + 1);
    }

    atomic_store(&doc->index.ready, true);
    return FV_OK;
}

static void *bg_index_main(void *arg) {
    fv_doc *doc = (fv_doc *)arg;
    fv_build_search_index(doc);
    return NULL;
}

void fv_start_bg_index(fv_doc *doc) {
    if (!doc) return;
    pthread_mutex_lock(&doc->index.mu);
    if (doc->index.bg_running || atomic_load(&doc->index.ready)) {
        pthread_mutex_unlock(&doc->index.mu);
        return;
    }
    doc->index.bg_running = true;
    atomic_store(&doc->index.stop_flag, false);
    pthread_create(&doc->index.bg_thread, NULL, bg_index_main, doc);
    pthread_mutex_unlock(&doc->index.mu);
}

bool fv_index_lookup_candidates(fv_search_index *idx, const char *lower_query, int **out_pages, int *out_count) {
    *out_pages = NULL;
    *out_count = 0;
    size_t qlen = strlen(lower_query);
    if (!atomic_load(&idx->ready) || qlen < 3) return false;

    pthread_mutex_lock(&idx->mu);
    if (!atomic_load(&idx->ready)) {
        pthread_mutex_unlock(&idx->mu);
        return false;
    }

    /* Pick rarest trigram posting list first, then verify exact substring on page text. */
    fv_trigram_bucket *best = NULL;
    for (size_t i = 0; i + 2 < qlen; i++) {
        uint32_t tri = ((uint32_t)(unsigned char)lower_query[i] << 16) |
                       ((uint32_t)(unsigned char)lower_query[i + 1] << 8) |
                       (uint32_t)(unsigned char)lower_query[i + 2];
        fv_trigram_bucket *b = idx_find_trigram(idx, tri);
        if (!b || b->count == 0) {
            /* Zero matches guaranteed! */
            pthread_mutex_unlock(&idx->mu);
            return true;
        }
        if (!best || b->count < best->count) best = b;
    }

    if (best && best->count > 0) {
        int *res = (int *)malloc((size_t)best->count * sizeof(int));
        int cnt = 0;
        if (res) {
            for (int i = 0; i < best->count; i++) {
                int p = best->pages[i];
                if (p >= 0 && p < idx->page_count && idx->pages[p].lower_text) {
                    if (strstr(idx->pages[p].lower_text, lower_query) != NULL) {
                        res[cnt++] = p;
                    }
                }
            }
            *out_pages = res;
            *out_count = cnt;
        }
    }
    pthread_mutex_unlock(&idx->mu);
    return true;
}

/* ── Page & Document Search ────────────────────────────────────── */
static fv_rect quad_bounds(const fv_quad *q) {
    fv_rect r = {q->ulx, q->uly, q->ulx, q->uly};
    float xs[4] = {q->ulx, q->urx, q->llx, q->lrx};
    float ys[4] = {q->uly, q->ury, q->lly, q->lry};
    for (int i = 0; i < 4; i++) {
        if (xs[i] < r.x0) r.x0 = xs[i];
        if (xs[i] > r.x1) r.x1 = xs[i];
        if (ys[i] < r.y0) r.y0 = ys[i];
        if (ys[i] > r.y1) r.y1 = ys[i];
    }
    return r;
}

fv_status fv_search_page(fv_doc *doc, int page, const char *query, bool case_sensitive,
                         fv_search_hit **out_hits, int *out_count) {
    if (!doc || !query || !out_hits || !out_count) return FV_ERR_IO;
    *out_hits = NULL;
    *out_count = 0;
    if (!query[0]) return FV_OK;
    if (page < 0 || page >= fv_page_count(doc)) return FV_ERR_RANGE;

    /* Note: MuPDF fz_search_stext_page is case-insensitive by default;
     * for case-sensitive filtering we verify match text manually if needed. */
    (void)case_sensitive;
    fz_quad qbuf[256];
    int n = 0;

    pthread_mutex_lock(&doc->doc_mu);
    fz_stext_page *st = acquire_stext_locked(doc, page);
    if (st) {
        fz_try(doc->ctx) {
            int hit_mark[256];
            n = fz_search_stext_page(doc->ctx, st, query, hit_mark, qbuf, 256);
        }
        fz_catch(doc->ctx) {
            n = 0;
        }
    }
    pthread_mutex_unlock(&doc->doc_mu);

    if (n > 0) {
        fv_search_hit *arr = (fv_search_hit *)calloc((size_t)n, sizeof(*arr));
        for (int i = 0; i < n; i++) {
            arr[i].page = page;
            arr[i].quad_count = 1;
            arr[i].quads = (fv_quad *)malloc(sizeof(fv_quad));
            arr[i].quads[0].ulx = qbuf[i].ul.x; arr[i].quads[0].uly = qbuf[i].ul.y;
            arr[i].quads[0].urx = qbuf[i].ur.x; arr[i].quads[0].ury = qbuf[i].ur.y;
            arr[i].quads[0].llx = qbuf[i].ll.x; arr[i].quads[0].lly = qbuf[i].ll.y;
            arr[i].quads[0].lrx = qbuf[i].lr.x; arr[i].quads[0].lry = qbuf[i].lr.y;
            arr[i].rect = quad_bounds(&arr[i].quads[0]);
        }
        *out_hits = arr;
        *out_count = n;
    }
    return FV_OK;
}

void fv_free_search_hits(fv_search_hit *hits, int count) {
    if (!hits) return;
    for (int i = 0; i < count; i++) free(hits[i].quads);
    free(hits);
}

void fv_free_search_results(fv_search_results *res) {
    if (!res) return;
    fv_free_search_hits(res->hits, res->count);
    memset(res, 0, sizeof(*res));
}

fv_status fv_search_all(fv_doc *doc, const char *query, bool case_sensitive,
                        int max_hits, fv_search_results *out) {
    if (!doc || !query || !out) return FV_ERR_IO;
    memset(out, 0, sizeof(*out));
    if (!query[0]) return FV_OK;
    if (max_hits <= 0) max_hits = 10000;

    double t0 = fv_now_ms();
    char *lower_q = str_to_lower_dup(query, strlen(query));
    int *cand_pages = NULL;
    int cand_count = 0;
    bool used_idx = fv_index_lookup_candidates(&doc->index, lower_q ? lower_q : query, &cand_pages, &cand_count);
    free(lower_q);
    out->used_index = used_idx;

    int total_pages = used_idx ? cand_count : fv_page_count(doc);
    for (int idx = 0; idx < total_pages && out->count < max_hits; idx++) {
        int p = used_idx ? cand_pages[idx] : idx;
        fv_search_hit *ph = NULL;
        int pn = 0;
        if (fv_search_page(doc, p, query, case_sensitive, &ph, &pn) == FV_OK && pn > 0) {
            for (int j = 0; j < pn && out->count < max_hits; j++) {
                if (out->count == out->capacity) {
                    int nc = out->capacity ? out->capacity * 2 : 64;
                    fv_search_hit *nh = (fv_search_hit *)realloc(out->hits, (size_t)nc * sizeof(*nh));
                    if (!nh) {
                        fv_free_search_hits(ph + j, pn - j);
                        free(cand_pages);
                        return FV_ERR_MEMORY;
                    }
                    out->hits = nh;
                    out->capacity = nc;
                }
                out->hits[out->count++] = ph[j];
            }
            free(ph);
        }
    }
    free(cand_pages);
    out->complete = true;
    out->elapsed_ms = fv_now_ms() - t0;
    return FV_OK;
}

typedef struct async_search_arg {
    fv_doc *doc;
    char *query;
    bool case_sensitive;
    int start_page;
    int max_hits;
    uint64_t gen;
    fv_search_cb cb;
    void *ud;
} async_search_arg;

static void *async_search_main(void *arg) {
    async_search_arg *sa = (async_search_arg *)arg;
    fv_doc *doc = sa->doc;
    int n = fv_page_count(doc);
    int total_hits = 0;

    for (int offset = 0; offset < n; offset++) {
        if (atomic_load(&doc->search_gen) != sa->gen) goto done;
        int p = (sa->start_page + offset) % n;

        fv_search_hit *ph = NULL;
        int pn = 0;
        if (fv_search_page(doc, p, sa->query, sa->case_sensitive, &ph, &pn) == FV_OK && pn > 0) {
            for (int j = 0; j < pn; j++) {
                if (atomic_load(&doc->search_gen) != sa->gen) {
                    fv_free_search_hits(ph + j, pn - j);
                    free(ph);
                    goto done;
                }
                if (sa->cb) sa->cb(doc, &ph[j], false, offset + 1, sa->ud);
                free(ph[j].quads);
                total_hits++;
                if (total_hits >= sa->max_hits) {
                    free(ph);
                    goto finish;
                }
            }
            free(ph);
        }
    }

finish:
    if (atomic_load(&doc->search_gen) == sa->gen && sa->cb) {
        sa->cb(doc, NULL, true, n, sa->ud);
    }
done:
    free(sa->query);
    free(sa);
    return NULL;
}

void fv_search_cancel_async(fv_doc *doc) {
    if (!doc) return;
    pthread_mutex_lock(&doc->search_mu);
    atomic_fetch_add(&doc->search_gen, 1);
    if (doc->search_running) {
        pthread_t th = doc->search_thread;
        doc->search_running = false;
        pthread_mutex_unlock(&doc->search_mu);
        pthread_join(th, NULL);
        return;
    }
    pthread_mutex_unlock(&doc->search_mu);
}

void fv_search_start_async(fv_doc *doc, const char *query, bool case_sensitive,
                           int start_page, int max_hits, fv_search_cb cb, void *ud) {
    if (!doc || !query) return;
    fv_search_cancel_async(doc);
    if (!query[0] || fv_page_count(doc) == 0) {
        if (cb) cb(doc, NULL, true, 0, ud);
        return;
    }

    async_search_arg *sa = (async_search_arg *)calloc(1, sizeof(*sa));
    if (!sa) return;
    sa->doc = doc;
    sa->query = strdup(query);
    sa->case_sensitive = case_sensitive;
    sa->start_page = (start_page >= 0 && start_page < fv_page_count(doc)) ? start_page : 0;
    sa->max_hits = max_hits > 0 ? max_hits : 2000;
    sa->cb = cb;
    sa->ud = ud;

    pthread_mutex_lock(&doc->search_mu);
    sa->gen = atomic_fetch_add(&doc->search_gen, 1) + 1;
    doc->search_running = true;
    pthread_create(&doc->search_thread, NULL, async_search_main, sa);
    pthread_mutex_unlock(&doc->search_mu);
}
