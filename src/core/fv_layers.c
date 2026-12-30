#include "folvo_internal.h"

#include <stdlib.h>
#include <string.h>

/* Deterministic FNV-1a 64-bit hash of the document's EFFECTIVE OCG layer visibility state.
 * Must be called while holding doc->doc_mu. */
uint64_t fv_layers_compute_hash_locked(fv_doc *doc) {
    uint64_t h = 1469598103934665603ULL;
    if (!doc || !doc->pdf) return h;

    int count = 0;
    fz_try(doc->ctx) {
        count = pdf_count_layers(doc->ctx, doc->pdf);
        h ^= (uint64_t)(uint32_t)count;
        h *= 1099511628211ULL;
        for (int i = 0; i < count; i++) {
            uint8_t en = pdf_layer_is_enabled(doc->ctx, doc->pdf, i) ? 1u : 0u;
            h ^= en;
            h *= 1099511628211ULL;
        }
    }
    fz_catch(doc->ctx) {
        count = 0;
    }
    doc->layer_count_cached = count;
    return h;
}

static void publish_layer_state_locked(fv_doc *doc, bool force_bump,
                                       uint64_t *out_rev, uint64_t *out_hash) {
    uint64_t old_hash = atomic_load(&doc->layer_cfg_hash);
    uint64_t new_hash = fv_layers_compute_hash_locked(doc);
    uint64_t rev = atomic_load(&doc->layer_rev);
    if (force_bump || new_hash != old_hash) {
        atomic_store(&doc->layer_cfg_hash, new_hash);
        rev = atomic_fetch_add(&doc->layer_rev, 1) + 1;
    }
    if (out_rev) *out_rev = rev;
    if (out_hash) *out_hash = new_hash;
}

void fv_layer_get_state(fv_doc *doc, uint64_t *out_rev, uint64_t *out_cfg_hash) {
    if (!doc) {
        if (out_rev) *out_rev = 0;
        if (out_cfg_hash) *out_cfg_hash = 0;
        return;
    }
    if (out_rev) *out_rev = atomic_load(&doc->layer_rev);
    if (out_cfg_hash) *out_cfg_hash = atomic_load(&doc->layer_cfg_hash);
}

int fv_layer_count(fv_doc *doc) {
    if (!doc) return 0;
    int n = 0;
    pthread_mutex_lock(&doc->doc_mu);
    if (doc->pdf) {
        fz_try(doc->ctx) {
            n = pdf_count_layers(doc->ctx, doc->pdf);
        }
        fz_catch(doc->ctx) {
            n = 0;
        }
        doc->layer_count_cached = n;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return n;
}

fv_status fv_get_layers(fv_doc *doc, fv_layer_info **out, int *out_count) {
    if (!doc || !out || !out_count) return FV_ERR_IO;
    *out = NULL;
    *out_count = 0;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_OK;
    }
    fz_try(doc->ctx) {
        int n = pdf_count_layers(doc->ctx, doc->pdf);
        doc->layer_count_cached = n;
        if (n > 0) {
            fv_layer_info *arr = (fv_layer_info *)calloc((size_t)n, sizeof(*arr));
            if (!arr) fz_throw(doc->ctx, FZ_ERROR_GENERIC, "out of memory");
            for (int i = 0; i < n; i++) {
                arr[i].id = i;
                const char *nm = pdf_layer_name(doc->ctx, doc->pdf, i);
                arr[i].name = strdup(nm ? nm : "");
                arr[i].enabled = pdf_layer_is_enabled(doc->ctx, doc->pdf, i) != 0;
            }
            *out = arr;
            *out_count = n;
        }
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}

void fv_free_layers(fv_layer_info *list, int count) {
    if (!list) return;
    for (int i = 0; i < count; i++) free(list[i].name);
    free(list);
}

int fv_layer_find_by_name(fv_doc *doc, const char *name) {
    if (!doc || !name || !name[0]) return -1;
    int found = -1;
    pthread_mutex_lock(&doc->doc_mu);
    if (doc->pdf) {
        fz_try(doc->ctx) {
            int n = pdf_count_layers(doc->ctx, doc->pdf);
            for (int i = 0; i < n; i++) {
                const char *nm = pdf_layer_name(doc->ctx, doc->pdf, i);
                if (nm && strcmp(nm, name) == 0) {
                    found = i;
                    break;
                }
            }
        }
        fz_catch(doc->ctx) {
            found = -1;
        }
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return found;
}

fv_status fv_layer_set_enabled(fv_doc *doc, int layer_id, bool enabled,
                               uint64_t *out_rev, uint64_t *out_cfg_hash) {
    fv_layer_change ch = { layer_id, enabled };
    return fv_layer_apply_batch(doc, &ch, 1, out_rev, out_cfg_hash);
}

fv_status fv_layer_apply_batch(fv_doc *doc, const fv_layer_change *changes, int count,
                               uint64_t *out_rev, uint64_t *out_cfg_hash) {
    if (!doc || (!changes && count > 0)) return FV_ERR_IO;
    if (count <= 0) {
        fv_layer_get_state(doc, out_rev, out_cfg_hash);
        return FV_OK;
    }

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_UNSUPPORTED;
    }
    fz_try(doc->ctx) {
        int n = pdf_count_layers(doc->ctx, doc->pdf);
        for (int i = 0; i < count; i++) {
            int id = changes[i].layer_id;
            if (id < 0 || id >= n) {
                st = FV_ERR_RANGE;
                break;
            }
            pdf_enable_layer(doc->ctx, doc->pdf, id, changes[i].enabled ? 1 : 0);
        }
        if (st == FV_OK) {
            /* Compute effective hash — note: never iterates/reopens/rasterizes pages! */
            publish_layer_state_locked(doc, false, out_rev, out_cfg_hash);
        }
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}

fv_status fv_get_layer_configs(fv_doc *doc, fv_layer_config_info **out, int *out_count) {
    if (!doc || !out || !out_count) return FV_ERR_IO;
    *out = NULL;
    *out_count = 0;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_OK;
    }
    fz_try(doc->ctx) {
        int n = pdf_count_layer_configs(doc->ctx, doc->pdf);
        if (n > 0) {
            fv_layer_config_info *arr = (fv_layer_config_info *)calloc((size_t)n, sizeof(*arr));
            if (!arr) fz_throw(doc->ctx, FZ_ERROR_GENERIC, "out of memory");
            for (int i = 0; i < n; i++) {
                pdf_layer_config info;
                memset(&info, 0, sizeof(info));
                pdf_layer_config_info(doc->ctx, doc->pdf, i, &info);
                arr[i].index = i;
                arr[i].name = strdup(info.name ? info.name : "");
                arr[i].creator = strdup(info.creator ? info.creator : "");
            }
            *out = arr;
            *out_count = n;
        }
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}

void fv_free_layer_configs(fv_layer_config_info *list, int count) {
    if (!list) return;
    for (int i = 0; i < count; i++) {
        free(list[i].name);
        free(list[i].creator);
    }
    free(list);
}

fv_status fv_layer_select_config(fv_doc *doc, int config_index,
                                 uint64_t *out_rev, uint64_t *out_cfg_hash) {
    if (!doc) return FV_ERR_IO;
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_UNSUPPORTED;
    }
    fz_try(doc->ctx) {
        int n = pdf_count_layer_configs(doc->ctx, doc->pdf);
        if (config_index < 0 || config_index >= n) {
            st = FV_ERR_RANGE;
        } else {
            pdf_select_layer_config(doc->ctx, doc->pdf, config_index);
            publish_layer_state_locked(doc, false, out_rev, out_cfg_hash);
        }
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}

fv_status fv_get_layer_ui(fv_doc *doc, fv_layer_ui_info **out, int *out_count) {
    if (!doc || !out || !out_count) return FV_ERR_IO;
    *out = NULL;
    *out_count = 0;

    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_OK;
    }
    fz_try(doc->ctx) {
        int n = pdf_count_layer_config_ui(doc->ctx, doc->pdf);
        if (n > 0) {
            fv_layer_ui_info *arr = (fv_layer_ui_info *)calloc((size_t)n, sizeof(*arr));
            if (!arr) fz_throw(doc->ctx, FZ_ERROR_GENERIC, "out of memory");
            for (int i = 0; i < n; i++) {
                pdf_layer_config_ui info;
                memset(&info, 0, sizeof(info));
                pdf_layer_config_ui_info(doc->ctx, doc->pdf, i, &info);
                arr[i].index = i;
                arr[i].text = strdup(info.text ? info.text : "");
                arr[i].depth = info.depth;
                arr[i].type = (fv_layer_ui_type)info.type;
                arr[i].selected = info.selected != 0;
                arr[i].locked = info.locked != 0;
            }
            *out = arr;
            *out_count = n;
        }
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}

void fv_free_layer_ui(fv_layer_ui_info *list, int count) {
    if (!list) return;
    for (int i = 0; i < count; i++) free(list[i].text);
    free(list);
}

fv_status fv_layer_toggle_ui(fv_doc *doc, int ui_index,
                             uint64_t *out_rev, uint64_t *out_cfg_hash) {
    if (!doc) return FV_ERR_IO;
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_UNSUPPORTED;
    }
    fz_try(doc->ctx) {
        int n = pdf_count_layer_config_ui(doc->ctx, doc->pdf);
        if (ui_index < 0 || ui_index >= n) {
            st = FV_ERR_RANGE;
        } else {
            pdf_toggle_layer_config_ui(doc->ctx, doc->pdf, ui_index);
            publish_layer_state_locked(doc, false, out_rev, out_cfg_hash);
        }
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}

fv_status fv_layer_persist_default(fv_doc *doc) {
    if (!doc) return FV_ERR_IO;
    fv_status st = FV_OK;
    pthread_mutex_lock(&doc->doc_mu);
    if (!doc->pdf) {
        pthread_mutex_unlock(&doc->doc_mu);
        return FV_ERR_UNSUPPORTED;
    }
    fz_try(doc->ctx) {
        pdf_set_layer_config_as_default(doc->ctx, doc->pdf);
        doc->is_dirty = true;
    }
    fz_catch(doc->ctx) {
        fv_set_error(doc, "%s", fz_caught_message(doc->ctx));
        st = FV_ERR_INTERNAL;
    }
    pthread_mutex_unlock(&doc->doc_mu);
    return st;
}
