#include "folvo_internal.h"

#include <stdlib.h>
#include <string.h>

/* ── Tile Buffer (refcounted, immutable once filled) ───────────── */
fv_tile_buf *fv_tile_buf_alloc(int width, int height) {
    if (width <= 0 || height <= 0) return NULL;
    size_t stride = (size_t)width * 4u;
    size_t bytes = stride * (size_t)height;
    fv_tile_buf *t = (fv_tile_buf *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->rgba = (uint8_t *)malloc(bytes);
    if (!t->rgba) {
        free(t);
        return NULL;
    }
    atomic_init(&t->refcount, 1);
    t->width = width;
    t->height = height;
    t->stride = (int)stride;
    t->byte_size = bytes;
    return t;
}

fv_tile_buf *fv_tile_buf_ref(fv_tile_buf *t) {
    if (t) {
        atomic_fetch_add_explicit(&t->refcount, 1, memory_order_relaxed);
    }
    return t;
}

void fv_tile_unref(fv_tile_buf *t) {
    if (!t) return;
    if (atomic_fetch_sub_explicit(&t->refcount, 1, memory_order_acq_rel) == 1) {
        free(t->rgba);
        free(t);
    }
}

int fv_tile_width(const fv_tile_buf *t) { return t ? t->width : 0; }
int fv_tile_height(const fv_tile_buf *t) { return t ? t->height : 0; }
int fv_tile_stride(const fv_tile_buf *t) { return t ? t->stride : 0; }
const uint8_t *fv_tile_pixels(const fv_tile_buf *t) { return t ? t->rgba : NULL; }
uint64_t fv_tile_created_ns(const fv_tile_buf *t) { return t ? t->created_ns : 0; }

/* ── Tile Cache Key Hashing ────────────────────────────────────── */
static uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

uint64_t fv_tile_key_hash(const fv_tile_key *k) {
    uint64_t h = splitmix64((uint64_t)(uint32_t)k->page);
    h ^= splitmix64(((uint64_t)(uint32_t)k->scale_q << 32) | (uint32_t)k->rotation);
    h ^= splitmix64(((uint64_t)(uint32_t)k->tile_x << 32) | (uint32_t)k->tile_y);
    h ^= splitmix64((uint64_t)k->page_rev * 0x517cc1b727220a95ULL);
    h ^= splitmix64(k->layer_cfg_hash);
    return h;
}

bool fv_tile_key_eq(const fv_tile_key *a, const fv_tile_key *b) {
    return a->page == b->page &&
           a->scale_q == b->scale_q &&
           a->rotation == b->rotation &&
           a->tile_x == b->tile_x &&
           a->tile_y == b->tile_y &&
           a->page_rev == b->page_rev &&
           a->layer_cfg_hash == b->layer_cfg_hash;
}

/* ── Byte-budgeted Tile LRU Cache ──────────────────────────────── */
void fv_tile_cache_init(fv_tile_cache *c, size_t budget_bytes) {
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->mu, NULL);
    c->budget_bytes = budget_bytes > (4u << 20) ? budget_bytes : (4u << 20);
}

static void tile_lru_remove(fv_tile_cache *c, fv_tile_entry *e) {
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
    else c->lru_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
    else c->lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void tile_lru_push_front(fv_tile_cache *c, fv_tile_entry *e) {
    e->lru_prev = NULL;
    e->lru_next = c->lru_head;
    if (c->lru_head) c->lru_head->lru_prev = e;
    else c->lru_tail = e;
    c->lru_head = e;
}

static void tile_hash_remove(fv_tile_cache *c, fv_tile_entry *e) {
    size_t b = (size_t)(e->hash & (FV_TILE_HASH_BUCKETS - 1));
    fv_tile_entry **pp = &c->buckets[b];
    while (*pp) {
        if (*pp == e) {
            *pp = e->hash_next;
            e->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

void fv_tile_cache_destroy(fv_tile_cache *c) {
    fv_tile_cache_clear(c);
    pthread_mutex_destroy(&c->mu);
}

void fv_tile_cache_clear(fv_tile_cache *c) {
    pthread_mutex_lock(&c->mu);
    fv_tile_entry *e = c->lru_head;
    while (e) {
        fv_tile_entry *next = e->lru_next;
        fv_tile_unref(e->buf);
        free(e);
        e = next;
    }
    memset(c->buckets, 0, sizeof(c->buckets));
    c->lru_head = c->lru_tail = NULL;
    c->used_bytes = 0;
    pthread_mutex_unlock(&c->mu);
}

fv_tile_buf *fv_tile_cache_get(fv_tile_cache *c, const fv_tile_key *k) {
    uint64_t h = fv_tile_key_hash(k);
    size_t b = (size_t)(h & (FV_TILE_HASH_BUCKETS - 1));
    pthread_mutex_lock(&c->mu);
    fv_tile_entry *e = c->buckets[b];
    while (e) {
        if (e->hash == h && fv_tile_key_eq(&e->key, k)) {
            if (e != c->lru_head) {
                tile_lru_remove(c, e);
                tile_lru_push_front(c, e);
            }
            c->hits++;
            fv_tile_buf *res = fv_tile_buf_ref(e->buf);
            pthread_mutex_unlock(&c->mu);
            return res;
        }
        e = e->hash_next;
    }
    c->misses++;
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

void fv_tile_cache_mark_fetched(fv_tile_cache *c, const fv_tile_key *k) {
    uint64_t h = fv_tile_key_hash(k);
    size_t b = (size_t)(h & (FV_TILE_HASH_BUCKETS - 1));
    pthread_mutex_lock(&c->mu);
    fv_tile_entry *e = c->buckets[b];
    while (e) {
        if (e->hash == h && fv_tile_key_eq(&e->key, k)) {
            if (!e->fetched_by_ui) {
                e->fetched_by_ui = true;
                c->fetched_count++;
                c->fetched_cpu_us += e->render_cpu_us;
            }
            break;
        }
        e = e->hash_next;
    }
    pthread_mutex_unlock(&c->mu);
}

void fv_tile_cache_put(fv_tile_cache *c, const fv_tile_key *k, fv_tile_buf *buf) {
    if (!buf) return;
    uint64_t h = fv_tile_key_hash(k);
    size_t b = (size_t)(h & (FV_TILE_HASH_BUCKETS - 1));

    pthread_mutex_lock(&c->mu);
    /* Check duplicate */
    fv_tile_entry *e = c->buckets[b];
    while (e) {
        if (e->hash == h && fv_tile_key_eq(&e->key, k)) {
            if (e != c->lru_head) {
                tile_lru_remove(c, e);
                tile_lru_push_front(c, e);
            }
            pthread_mutex_unlock(&c->mu);
            return;
        }
        e = e->hash_next;
    }

    /* Evict LRU non-base tiles until within budget; protect base previews (scale_q == 0) */
    while (c->used_bytes + buf->byte_size > c->budget_bytes) {
        fv_tile_entry *victim = c->lru_tail;
        while (victim && victim->key.scale_q == 0) {
            victim = victim->lru_prev;
        }
        if (!victim) break;
        if (!victim->fetched_by_ui) {
            c->evicted_unfetched_count++;
            c->evicted_unfetched_cpu_us += victim->render_cpu_us;
        }
        tile_lru_remove(c, victim);
        tile_hash_remove(c, victim);
        c->used_bytes -= victim->buf->byte_size;
        fv_tile_unref(victim->buf);
        free(victim);
    }

    fv_tile_entry *ne = (fv_tile_entry *)calloc(1, sizeof(*ne));
    if (!ne) {
        pthread_mutex_unlock(&c->mu);
        return;
    }
    ne->key = *k;
    ne->hash = h;
    ne->buf = fv_tile_buf_ref(buf);
    ne->render_cpu_us = buf->render_cpu_us;
    ne->fetched_by_ui = false;
    ne->hash_next = c->buckets[b];
    c->buckets[b] = ne;
    tile_lru_push_front(c, ne);
    c->used_bytes += buf->byte_size;
    c->put_count++;
    c->put_cpu_us += buf->render_cpu_us;
    pthread_mutex_unlock(&c->mu);
}

void fv_tile_cache_invalidate_page(fv_tile_cache *c, int page) {
    pthread_mutex_lock(&c->mu);
    fv_tile_entry *e = c->lru_head;
    while (e) {
        fv_tile_entry *next = e->lru_next;
        if (e->key.page == page) {
            tile_lru_remove(c, e);
            tile_hash_remove(c, e);
            c->used_bytes -= e->buf->byte_size;
            fv_tile_unref(e->buf);
            free(e);
        }
        e = next;
    }
    pthread_mutex_unlock(&c->mu);
}

/* ── Display-List LRU Cache ────────────────────────────────────── */
void fv_dlist_cache_init(fv_dlist_cache *c, int capacity) {
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->mu, NULL);
    c->capacity = capacity > 4 ? capacity : 4;
}

static void dl_lru_remove(fv_dlist_cache *c, fv_dlist_entry *e) {
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
    else c->lru_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
    else c->lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void dl_lru_push_front(fv_dlist_cache *c, fv_dlist_entry *e) {
    e->lru_prev = NULL;
    e->lru_next = c->lru_head;
    if (c->lru_head) c->lru_head->lru_prev = e;
    else c->lru_tail = e;
    c->lru_head = e;
}

static size_t dlist_bucket(int page, uint64_t layer_cfg_hash) {
    uint64_t h = splitmix64((uint64_t)(uint32_t)page ^ splitmix64(layer_cfg_hash));
    return (size_t)(h & (FV_DLIST_HASH_BUCKETS - 1));
}

static void dl_hash_remove(fv_dlist_cache *c, fv_dlist_entry *e) {
    size_t b = dlist_bucket(e->page, e->layer_cfg_hash);
    fv_dlist_entry **pp = &c->buckets[b];
    while (*pp) {
        if (*pp == e) {
            *pp = e->hash_next;
            e->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

void fv_dlist_cache_clear(fv_dlist_cache *c, fz_context *ctx) {
    pthread_mutex_lock(&c->mu);
    fv_dlist_entry *e = c->lru_head;
    while (e) {
        fv_dlist_entry *next = e->lru_next;
        if (e->dl) fz_drop_display_list(ctx, e->dl);
        free(e);
        e = next;
    }
    memset(c->buckets, 0, sizeof(c->buckets));
    c->lru_head = c->lru_tail = NULL;
    c->count = 0;
    pthread_mutex_unlock(&c->mu);
}

void fv_dlist_cache_destroy(fv_dlist_cache *c, fz_context *ctx) {
    fv_dlist_cache_clear(c, ctx);
    pthread_mutex_destroy(&c->mu);
}

fz_display_list *fv_dlist_cache_get(fv_dlist_cache *c, fz_context *ctx, int page,
                                    uint32_t page_rev, uint64_t layer_cfg_hash, fz_rect *out_box) {
    size_t b = dlist_bucket(page, layer_cfg_hash);
    pthread_mutex_lock(&c->mu);
    fv_dlist_entry *e = c->buckets[b];
    while (e) {
        if (e->page == page && e->page_rev == page_rev && e->layer_cfg_hash == layer_cfg_hash) {
            if (e != c->lru_head) {
                dl_lru_remove(c, e);
                dl_lru_push_front(c, e);
            }
            c->hits++;
            if (out_box) *out_box = e->mediabox;
            fz_display_list *res = fz_keep_display_list(ctx, e->dl);
            pthread_mutex_unlock(&c->mu);
            return res;
        }
        e = e->hash_next;
    }
    c->misses++;
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

void fv_dlist_cache_put(fv_dlist_cache *c, fz_context *ctx, int page,
                        uint32_t page_rev, uint64_t layer_cfg_hash, fz_display_list *dl, fz_rect box) {
    if (!dl) return;
    size_t b = dlist_bucket(page, layer_cfg_hash);
    pthread_mutex_lock(&c->mu);
    fv_dlist_entry *e = c->buckets[b];
    while (e) {
        if (e->page == page && e->layer_cfg_hash == layer_cfg_hash) {
            if (e->page_rev == page_rev) {
                if (e != c->lru_head) {
                    dl_lru_remove(c, e);
                    dl_lru_push_front(c, e);
                }
                pthread_mutex_unlock(&c->mu);
                return;
            }
            /* Replace stale page revision for this same layer config */
            fz_drop_display_list(ctx, e->dl);
            e->dl = fz_keep_display_list(ctx, dl);
            e->page_rev = page_rev;
            e->mediabox = box;
            if (e != c->lru_head) {
                dl_lru_remove(c, e);
                dl_lru_push_front(c, e);
            }
            pthread_mutex_unlock(&c->mu);
            return;
        }
        e = e->hash_next;
    }

    while (c->count >= c->capacity && c->lru_tail) {
        fv_dlist_entry *victim = c->lru_tail;
        dl_lru_remove(c, victim);
        dl_hash_remove(c, victim);
        fz_drop_display_list(ctx, victim->dl);
        free(victim);
        c->count--;
    }

    fv_dlist_entry *ne = (fv_dlist_entry *)calloc(1, sizeof(*ne));
    if (!ne) {
        pthread_mutex_unlock(&c->mu);
        return;
    }
    ne->page = page;
    ne->page_rev = page_rev;
    ne->layer_cfg_hash = layer_cfg_hash;
    ne->dl = fz_keep_display_list(ctx, dl);
    ne->mediabox = box;
    ne->hash_next = c->buckets[b];
    c->buckets[b] = ne;
    dl_lru_push_front(c, ne);
    c->count++;
    pthread_mutex_unlock(&c->mu);
}

void fv_dlist_cache_invalidate_page(fv_dlist_cache *c, fz_context *ctx, int page) {
    pthread_mutex_lock(&c->mu);
    fv_dlist_entry *e = c->lru_head;
    while (e) {
        fv_dlist_entry *next = e->lru_next;
        if (e->page == page) {
            dl_lru_remove(c, e);
            dl_hash_remove(c, e);
            fz_drop_display_list(ctx, e->dl);
            free(e);
            c->count--;
        }
        e = next;
    }
    pthread_mutex_unlock(&c->mu);
}

/* ── Structured-Text LRU Cache ─────────────────────────────────── */
void fv_stext_cache_init(fv_stext_cache *c, int capacity) {
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->mu, NULL);
    c->capacity = capacity > 4 ? capacity : 4;
}

static void st_lru_remove(fv_stext_cache *c, fv_stext_entry *e) {
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next;
    else c->lru_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev;
    else c->lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void st_lru_push_front(fv_stext_cache *c, fv_stext_entry *e) {
    e->lru_prev = NULL;
    e->lru_next = c->lru_head;
    if (c->lru_head) c->lru_head->lru_prev = e;
    else c->lru_tail = e;
    c->lru_head = e;
}

static void st_hash_remove(fv_stext_cache *c, fv_stext_entry *e) {
    size_t b = (size_t)((uint32_t)e->page & (FV_STEXT_HASH_BUCKETS - 1));
    fv_stext_entry **pp = &c->buckets[b];
    while (*pp) {
        if (*pp == e) {
            *pp = e->hash_next;
            e->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

void fv_stext_cache_clear(fv_stext_cache *c, fz_context *ctx) {
    pthread_mutex_lock(&c->mu);
    fv_stext_entry *e = c->lru_head;
    while (e) {
        fv_stext_entry *next = e->lru_next;
        if (e->st) fz_drop_stext_page(ctx, e->st);
        free(e);
        e = next;
    }
    memset(c->buckets, 0, sizeof(c->buckets));
    c->lru_head = c->lru_tail = NULL;
    c->count = 0;
    pthread_mutex_unlock(&c->mu);
}

void fv_stext_cache_destroy(fv_stext_cache *c, fz_context *ctx) {
    fv_stext_cache_clear(c, ctx);
    pthread_mutex_destroy(&c->mu);
}

fz_stext_page *fv_stext_cache_get(fv_stext_cache *c, fz_context *ctx, int page, uint32_t page_rev) {
    (void)ctx;
    size_t b = (size_t)((uint32_t)page & (FV_STEXT_HASH_BUCKETS - 1));
    pthread_mutex_lock(&c->mu);
    fv_stext_entry *e = c->buckets[b];
    while (e) {
        if (e->page == page && e->page_rev == page_rev) {
            if (e != c->lru_head) {
                st_lru_remove(c, e);
                st_lru_push_front(c, e);
            }
            fz_stext_page *res = e->st;
            pthread_mutex_unlock(&c->mu);
            return res;
        }
        e = e->hash_next;
    }
    pthread_mutex_unlock(&c->mu);
    return NULL;
}

void fv_stext_cache_put(fv_stext_cache *c, fz_context *ctx, int page, uint32_t page_rev, fz_stext_page *st) {
    if (!st) return;
    size_t b = (size_t)((uint32_t)page & (FV_STEXT_HASH_BUCKETS - 1));
    pthread_mutex_lock(&c->mu);
    fv_stext_entry *e = c->buckets[b];
    while (e) {
        if (e->page == page) {
            if (e->st != st) fz_drop_stext_page(ctx, e->st);
            e->st = st;
            e->page_rev = page_rev;
            if (e != c->lru_head) {
                st_lru_remove(c, e);
                st_lru_push_front(c, e);
            }
            pthread_mutex_unlock(&c->mu);
            return;
        }
        e = e->hash_next;
    }

    while (c->count >= c->capacity && c->lru_tail) {
        fv_stext_entry *victim = c->lru_tail;
        st_lru_remove(c, victim);
        st_hash_remove(c, victim);
        fz_drop_stext_page(ctx, victim->st);
        free(victim);
        c->count--;
    }

    fv_stext_entry *ne = (fv_stext_entry *)calloc(1, sizeof(*ne));
    if (!ne) {
        pthread_mutex_unlock(&c->mu);
        return;
    }
    ne->page = page;
    ne->page_rev = page_rev;
    ne->st = st;
    ne->hash_next = c->buckets[b];
    c->buckets[b] = ne;
    st_lru_push_front(c, ne);
    c->count++;
    pthread_mutex_unlock(&c->mu);
}

void fv_stext_cache_invalidate_page(fv_stext_cache *c, fz_context *ctx, int page) {
    size_t b = (size_t)((uint32_t)page & (FV_STEXT_HASH_BUCKETS - 1));
    pthread_mutex_lock(&c->mu);
    fv_stext_entry *e = c->buckets[b];
    while (e) {
        fv_stext_entry *next = e->hash_next;
        if (e->page == page) {
            st_lru_remove(c, e);
            st_hash_remove(c, e);
            fz_drop_stext_page(ctx, e->st);
            free(e);
            c->count--;
            break;
        }
        e = next;
    }
    pthread_mutex_unlock(&c->mu);
}
