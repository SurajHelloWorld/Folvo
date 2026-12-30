#include "folvo_internal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <tesseract/capi.h>
#include <unistd.h>

static bool find_tessdata_dir(char *out, size_t out_sz) {
    const char *env = getenv("TESSDATA_PREFIX");
    if (env && env[0] && access(env, R_OK) == 0) {
        snprintf(out, out_sz, "%s", env);
        return true;
    }
    const char *candidates[] = {
        "/usr/share/tesseract-ocr/5/tessdata",
        "/usr/share/tesseract-ocr/4.00/tessdata",
        "/usr/share/tessdata",
        NULL
    };
    for (int i = 0; candidates[i]; i++) {
        if (access(candidates[i], R_OK) == 0) {
            snprintf(out, out_sz, "%s", candidates[i]);
            return true;
        }
    }
    return false;
}

bool fv_ocr_available(void) {
    char dir[512];
    return find_tessdata_dir(dir, sizeof(dir));
}

static fv_status run_tesseract_on_tile(fv_tile_buf *tile, int dpi, const char *lang,
                                       char **out_utf8, size_t *out_len) {
    if (!tile || !out_utf8) return FV_ERR_OCR;
    *out_utf8 = NULL;
    if (out_len) *out_len = 0;

    char tessdir[512];
    if (!find_tessdata_dir(tessdir, sizeof(tessdir))) {
        return FV_ERR_OCR;
    }
    const char *use_lang = (lang && lang[0]) ? lang : "eng";

    TessBaseAPI *api = TessBaseAPICreate();
    if (!api) return FV_ERR_MEMORY;

    if (TessBaseAPIInit3(api, tessdir, use_lang) != 0) {
        TessBaseAPIDelete(api);
        return FV_ERR_OCR;
    }

    /* Set source image directly from our RGBA8888 buffer (4 bytes/pixel, zero file I/O!). */
    TessBaseAPISetImage(api, fv_tile_pixels(tile),
                        fv_tile_width(tile), fv_tile_height(tile),
                        4, fv_tile_stride(tile));
    TessBaseAPISetSourceResolution(api, dpi > 0 ? dpi : 300);

    char *raw = TessBaseAPIGetUTF8Text(api);
    fv_status st = FV_OK;
    if (raw) {
        size_t len = strlen(raw);
        char *dup = (char *)malloc(len + 1);
        if (dup) {
            memcpy(dup, raw, len + 1);
            *out_utf8 = dup;
            if (out_len) *out_len = len;
        } else {
            st = FV_ERR_MEMORY;
        }
        TessDeleteText(raw);
    } else {
        st = FV_ERR_OCR;
    }

    TessBaseAPIEnd(api);
    TessBaseAPIDelete(api);
    return st;
}

fv_status fv_ocr_page(fv_doc *doc, int page, int dpi, const char *lang,
                      char **out_utf8, size_t *out_len) {
    if (!doc || !out_utf8) return FV_ERR_IO;
    if (dpi <= 0) dpi = 250;
    float scale = (float)dpi / 72.0f;
    fv_tile_buf *tile = NULL;
    fv_status st = fv_render_page_sync(doc, page, scale, 0, &tile);
    if (st != FV_OK) return st;

    st = run_tesseract_on_tile(tile, dpi, lang, out_utf8, out_len);
    fv_tile_unref(tile);
    if (st != FV_OK) fv_set_error(doc, "Tesseract OCR failed (check tessdata language pack)");
    return st;
}

fv_status fv_ocr_region(fv_doc *doc, int page, fv_rect clip, int dpi, const char *lang,
                        char **out_utf8, size_t *out_len) {
    if (!doc || !out_utf8) return FV_ERR_IO;
    if (dpi <= 0) dpi = 300;
    float scale = (float)dpi / 72.0f;
    fv_tile_buf *tile = NULL;
    fv_status st = fv_render_region_sync(doc, page, clip, scale, 0, &tile);
    if (st != FV_OK) return st;

    st = run_tesseract_on_tile(tile, dpi, lang, out_utf8, out_len);
    fv_tile_unref(tile);
    if (st != FV_OK) fv_set_error(doc, "Tesseract OCR region failed");
    return st;
}

static bool is_mostly_blank(const char *s) {
    if (!s) return true;
    while (*s) {
        if (!isspace((unsigned char)*s)) return false;
        s++;
    }
    return true;
}

fv_status fv_smart_copy_rect(fv_doc *doc, int page, fv_rect clip, const char *lang,
                             char **out_utf8, bool *out_used_ocr) {
    if (!doc || !out_utf8) return FV_ERR_IO;
    *out_utf8 = NULL;
    if (out_used_ocr) *out_used_ocr = false;

    char *embedded = NULL;
    if (fv_copy_rect_text(doc, page, clip, &embedded) == FV_OK && !is_mostly_blank(embedded)) {
        *out_utf8 = embedded;
        return FV_OK;
    }
    free(embedded);

    /* Fallback to lazy OCR directly on the selected region! */
    if (fv_ocr_available()) {
        size_t len = 0;
        fv_status st = fv_ocr_region(doc, page, clip, 300, lang, out_utf8, &len);
        if (st == FV_OK && out_used_ocr) *out_used_ocr = true;
        return st;
    }
    *out_utf8 = strdup("");
    return FV_ERR_OCR;
}
