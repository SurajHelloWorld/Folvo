#include "folvo_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

double fv_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

uint64_t fv_process_rss_bytes(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long size_pages = 0, rss_pages = 0;
    if (fscanf(f, "%lu %lu", &size_pages, &rss_pages) != 2) {
        fclose(f);
        return 0;
    }
    fclose(f);
    long page_sz = 4096;
    return (uint64_t)rss_pages * (uint64_t)page_sz;
}

void fv_set_error(fv_doc *doc, const char *fmt, ...) {
    if (!doc) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(doc->last_err, sizeof(doc->last_err), fmt, ap);
    va_end(ap);
}

const char *fv_last_error(const fv_doc *doc) {
    if (!doc) return "null document";
    return doc->last_err[0] ? doc->last_err : "no error";
}

const char *fv_status_str(fv_status st) {
    switch (st) {
        case FV_OK:              return "ok";
        case FV_ERR_IO:          return "io error";
        case FV_ERR_PASSWORD:    return "password required or incorrect";
        case FV_ERR_FORMAT:      return "invalid or unsupported format";
        case FV_ERR_RANGE:       return "page or index out of range";
        case FV_ERR_UNSUPPORTED: return "unsupported operation";
        case FV_ERR_OCR:         return "ocr error";
        case FV_ERR_MEMORY:      return "out of memory";
        case FV_ERR_CANCELLED:   return "cancelled";
        case FV_ERR_INTERNAL:    return "internal error";
        default:                 return "unknown error";
    }
}

static void fv_mu_lock(void *user, int lock) {
    fv_doc *doc = (fv_doc *)user;
    if (lock >= 0 && lock < FZ_LOCK_MAX) {
        pthread_mutex_lock(&doc->fz_locks[lock]);
    }
}

static void fv_mu_unlock(void *user, int lock) {
    fv_doc *doc = (fv_doc *)user;
    if (lock >= 0 && lock < FZ_LOCK_MAX) {
        pthread_mutex_unlock(&doc->fz_locks[lock]);
    }
}

void fv_locks_init(fv_doc *doc) {
    for (int i = 0; i < FZ_LOCK_MAX; i++) {
        pthread_mutex_init(&doc->fz_locks[i], NULL);
    }
    doc->locks_ctx.user = doc;
    doc->locks_ctx.lock = fv_mu_lock;
    doc->locks_ctx.unlock = fv_mu_unlock;
}

void fv_locks_destroy(fv_doc *doc) {
    for (int i = 0; i < FZ_LOCK_MAX; i++) {
        pthread_mutex_destroy(&doc->fz_locks[i]);
    }
}
