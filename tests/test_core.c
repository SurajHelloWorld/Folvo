#include "folvo.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); exit(1); } \
    g_pass++; \
} while (0)

int main(void) {
    printf("=== Folvo Core Integration Tests ===\n");
    fv_config cfg = fv_default_config();

    /* 1. Large 1000-page PDF open, outline, geometry, render, cache */
    fv_doc *doc = NULL;
    fv_status st = fv_open("tests/fixtures/large_1000p.pdf", NULL, &cfg, &doc);
    CHECK(st == FV_OK && doc != NULL, "open large_1000p.pdf");

    fv_doc_info info;
    fv_get_info(doc, &info);
    CHECK(info.page_count == 1000, "page_count == 1000");
    CHECK(info.open_ms < 500.0, "cold open fast (<500ms)");
    printf("  [large_1000p] open=%.2f ms, pages=%d, size=%.2f MiB\n",
           info.open_ms, info.page_count, (double)info.file_size / (1024.0 * 1024.0));

    fv_outline_item *ol = NULL; int ol_n = 0;
    CHECK(fv_get_outline(doc, &ol, &ol_n) == FV_OK && ol_n == 10, "outline has 10 chapters");
    fv_free_outline(ol, ol_n);

    /* Parallel tile rendering */
    uint64_t gen = fv_render_begin_frame(doc);
    for (int p = 0; p < 5; p++) {
        fv_tile_buf *t = fv_tile_get_or_queue(doc, p, 1.5f, 0, 0, 0, 2, gen);
        if (t) fv_tile_unref(t);
    }
    fv_render_wait_idle(doc);
    fv_tile_buf *hit = fv_tile_get_or_queue(doc, 0, 1.5f, 0, 0, 0, 2, gen);
    CHECK(hit != NULL, "tile cache hit after wait_idle");
    CHECK(fv_tile_width(hit) == 512 && fv_tile_height(hit) == 512, "tile size 512x512");
    fv_tile_unref(hit);

    /* 2. Search raw + trigram index */
    fv_search_results sr;
    CHECK(fv_search_all(doc, "needle in page 777", false, 100, &sr) == FV_OK, "raw search ok");
    CHECK(sr.count == 1 && sr.hits[0].page == 776, "found marker on page 777");
    printf("  [search raw]  %.2f ms (1 hit on p.%d)\n", sr.elapsed_ms, sr.hits[0].page + 1);
    fv_free_search_results(&sr);

    CHECK(fv_build_search_index(doc) == FV_OK, "build trigram index ok");
    CHECK(fv_search_all(doc, "needle in page 777", false, 100, &sr) == FV_OK, "indexed search ok");
    CHECK(sr.used_index && sr.count == 1 && sr.hits[0].page == 776, "indexed search exact hit");
    printf("  [search idx]  %.3f ms (used_index=%d)\n", sr.elapsed_ms, sr.used_index);
    fv_free_search_results(&sr);
    fv_close(doc);

    /* 3. Copy-restricted PDF: extract text + unlock copy */
    fv_doc *locked = NULL;
    CHECK(fv_open("tests/fixtures/copy_locked.pdf", NULL, &cfg, &locked) == FV_OK, "open copy_locked.pdf");
    fv_doc_info li;
    fv_get_info(locked, &li);
    printf("  [copy_locked] encrypted=%d copy_restricted=%d\n", li.is_encrypted, li.is_copy_restricted);
    CHECK(li.is_copy_restricted, "detected copy-restricted permission bit");
    char *ltxt = NULL; size_t llen = 0;
    CHECK(fv_extract_page_text(locked, 0, &ltxt, &llen) == FV_OK && ltxt != NULL, "extract text from copy-locked PDF");
    CHECK(strstr(ltxt, "Merge Extra") != NULL, "extracted real text from copy-locked PDF");
    free(ltxt);

    const char *unlocked_path = "/tmp/folvo_test_unlocked.pdf";
    CHECK(fv_save_as(locked, unlocked_path, false, true, NULL) == FV_OK, "save unlocked copy");
    fv_close(locked);

    fv_doc *ul = NULL;
    CHECK(fv_open(unlocked_path, NULL, &cfg, &ul) == FV_OK, "reopen unlocked copy");
    fv_doc_info uli;
    fv_get_info(ul, &uli);
    CHECK(!uli.is_copy_restricted, "unlocked copy allows copying");
    fv_close(ul);
    remove(unlocked_path);

    /* 4. Scanned image-only PDF: embedded text empty, OCR recovers text! */
    fv_doc *ocrdoc = NULL;
    CHECK(fv_open("tests/fixtures/scanned_ocr.pdf", NULL, &cfg, &ocrdoc) == FV_OK, "open scanned_ocr.pdf");
    char *otxt = NULL; size_t olen = 0;
    CHECK(fv_extract_page_text(ocrdoc, 0, &otxt, &olen) == FV_OK, "extract scanned page text");
    CHECK(olen < 5, "scanned page has no embedded text layer");
    free(otxt);
    if (fv_ocr_available()) {
        bool used_ocr = false;
        fv_rect full = {0, 0, 612, 300};
        CHECK(fv_smart_copy_rect(ocrdoc, 0, full, "eng", &otxt, &used_ocr) == FV_OK, "smart OCR copy ok");
        CHECK(used_ocr, "smart copy fell back to OCR");
        CHECK(strstr(otxt, "Folvo") != NULL || strstr(otxt, "OCR") != NULL, "OCR recognized page text");
        printf("  [ocr]         used_ocr=%d text=\"%.60s...\"\n", used_ocr, otxt);
        free(otxt);
    } else {
        printf("  [ocr]         SKIP (tessdata unavailable)\n");
    }
    fv_close(ocrdoc);

    /* 5. Annotations, Undo/Redo, Editing, Merge, Incremental Save */
    const char *work_pdf = "/tmp/folvo_test_work.pdf";
    fv_doc *ed = NULL;
    CHECK(fv_open("tests/fixtures/small_extra.pdf", NULL, &cfg, &ed) == FV_OK, "open small_extra.pdf");
    CHECK(fv_save_as(ed, work_pdf, false, false, NULL) == FV_OK, "save work copy");
    fv_close(ed);

    CHECK(fv_open(work_pdf, NULL, &cfg, &ed) == FV_OK, "reopen work copy");
    fv_quad q = {50, 100, 200, 100, 50, 118, 200, 118};
    int hi = -1, ni = -1, fi = -1, ii = -1;
    fv_status hst = fv_annot_add_markup(ed, 0, FV_ANNOT_HIGHLIGHT, &q, 1, NULL, "hl", &hi);
    if (hst != FV_OK) fprintf(stderr, "highlight err: %s\n", fv_last_error(ed));
    CHECK(hst == FV_OK, "add highlight");
    CHECK(fv_annot_add_note(ed, 0, (fv_point){80, 150}, NULL, "sticky note", &ni) == FV_OK, "add note");
    CHECK(fv_annot_add_freetext(ed, 0, (fv_rect){100, 200, 320, 240}, "Hello Folvo", 14.0f, NULL, &fi) == FV_OK, "add freetext");
    fv_point stroke[3] = {{30, 30}, {60, 50}, {90, 35}};
    CHECK(fv_annot_add_ink(ed, 0, stroke, 3, NULL, 2.0f, &ii) == FV_OK, "add ink");

    fv_annot_info *alist = NULL; int an = 0;
    fv_status ast = fv_get_annots(ed, 0, &alist, &an);
    if (ast != FV_OK || an != 4) fprintf(stderr, "get_annots st=%d an=%d\n", ast, an);
    CHECK(ast == FV_OK && an == 4, "4 annotations present");
    fv_free_annots(alist, an);

    CHECK(fv_can_undo(ed), "can undo");
    CHECK(fv_undo(ed, NULL) == FV_OK, "undo ink");
    CHECK(fv_get_annots(ed, 0, &alist, &an) == FV_OK && an == 3, "3 annots after undo");
    fv_free_annots(alist, an);
    CHECK(fv_redo(ed, NULL) == FV_OK, "redo ink");
    CHECK(fv_get_annots(ed, 0, &alist, &an) == FV_OK && an == 4, "4 annots after redo");
    fv_free_annots(alist, an);

    double inc_ms = 0;
    CHECK(fv_save_incremental(ed, &inc_ms) == FV_OK, "incremental save ok");
    printf("  [annot+save]  4 annots saved incrementally in %.2f ms\n", inc_ms);
    fv_close(ed);

    /* Reopen and verify persistence + page edits + merge + extract */
    CHECK(fv_open(work_pdf, NULL, &cfg, &ed) == FV_OK, "reopen after incremental save");
    CHECK(fv_get_annots(ed, 0, &alist, &an) == FV_OK && an == 4, "4 annots persisted");
    fv_free_annots(alist, an);

    CHECK(fv_edit_rotate_page(ed, 0, 90) == FV_OK, "rotate page");
    CHECK(fv_edit_insert_blank(ed, 1, 612, 792) == FV_OK, "insert blank page");
    CHECK(fv_page_count(ed) == 4, "4 pages after insert");
    CHECK(fv_edit_duplicate_page(ed, 0, NULL) == FV_OK, "duplicate page");
    CHECK(fv_page_count(ed) == 5, "5 pages after duplicate");
    CHECK(fv_edit_delete_page(ed, 2) == FV_OK, "delete page");
    CHECK(fv_page_count(ed) == 4, "4 pages after delete");
    int added = 0;
    CHECK(fv_edit_merge_file(ed, "tests/fixtures/small_extra.pdf", NULL, &added) == FV_OK && added == 3, "merge 3 pages");
    CHECK(fv_page_count(ed) == 7, "7 pages after merge");
    CHECK(fv_edit_set_metadata(ed, "Edited Title", "Folvo User", NULL, NULL) == FV_OK, "set metadata");
    CHECK(fv_edit_flatten_annots(ed) == FV_OK, "flatten annots");

    const char *ext_pdf = "/tmp/folvo_test_extract.pdf";
    CHECK(fv_edit_extract_range(ed, 0, 1, ext_pdf) == FV_OK, "extract range");
    fv_close(ed);

    fv_doc *ex = NULL;
    CHECK(fv_open(ext_pdf, NULL, &cfg, &ex) == FV_OK && fv_page_count(ex) == 2, "extracted pdf has 2 pages");
    fv_close(ex);
    remove(work_pdf);
    remove(ext_pdf);

    /* 6. Reading state persistence */
    fv_state_save("tests/fixtures/small_extra.pdf", 2, 1.75f, 90, true);
    int sp = 0, sr_deg = 0; float sz = 1.0f; bool sd = false;
    CHECK(fv_state_load("tests/fixtures/small_extra.pdf", &sp, &sz, &sr_deg, &sd), "state load ok");
    CHECK(sp == 2 && sr_deg == 90 && sd == true, "state values persisted");

    printf("ALL %d CHECKS PASSED!\n", g_pass);
    return 0;
}
