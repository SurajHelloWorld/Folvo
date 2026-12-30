#include "folvo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VW = 1920, VH = 1080 };

static int g_checks = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); exit(1); } \
    g_checks++; \
} while (0)

static bool check_sheet_marker(const fv_tile_buf *buf, int expected_sheet_1based) {
    /* Companion kit encodes 14-bit sheet id in blue marks at (32+j*9, 42). */
    const uint8_t *px = fv_tile_pixels(buf);
    int stride = fv_tile_stride(buf);
    for (int j = 0; j < 14; j++) {
        const uint8_t *v = px + 42 * stride + (32 + j * 9) * 4;
        /* RGBA: blue mark is R=0, G=0, B=255 */
        bool is_blue = (v[0] == 0 && v[1] == 0 && v[2] == 255);
        bool bit = ((expected_sheet_1based >> j) & 1) != 0;
        if (is_blue != bit) return false;
    }
    return true;
}

static int count_diff_pixels(const fv_tile_buf *a, const fv_tile_buf *b, int *out_max_delta) {
    int w = fv_tile_width(a), h = fv_tile_height(a);
    int sa = fv_tile_stride(a), sb = fv_tile_stride(b);
    const uint8_t *pa = fv_tile_pixels(a), *pb = fv_tile_pixels(b);
    int diff = 0, max_d = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t *ra = pa + (size_t)y * (size_t)sa;
        const uint8_t *rb = pb + (size_t)y * (size_t)sb;
        for (int x = 0; x < w; x++) {
            bool changed = false;
            for (int c = 0; c < 4; c++) {
                int d = abs((int)ra[c] - (int)rb[c]);
                if (d > 0) changed = true;
                if (d > max_d) max_d = d;
            }
            if (changed) diff++;
            ra += 4; rb += 4;
        }
    }
    if (out_max_delta) *out_max_delta = max_d;
    return diff;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static double median(double *arr, int n) {
    qsort(arr, (size_t)n, sizeof(double), cmp_double);
    if (n % 2 == 1) return arr[n / 2];
    return 0.5 * (arr[n / 2 - 1] + arr[n / 2]);
}

static const char *fv_page_count_hint_str(int p) {
    return p == 0 ? "plan-1" : "plan-10000";
}

static void run_layer_regression(const char *path, int target_page_0based, int trials) {
    int target_human = target_page_0based + 1;
    double *t_open = calloc((size_t)trials, sizeof(double));
    double *t_direct = calloc((size_t)trials, sizeof(double));
    double *t_list = calloc((size_t)trials, sizeof(double));
    double *t_strip = calloc((size_t)trials, sizeof(double));
    double *t_toggle = calloc((size_t)trials, sizeof(double));
    double *t_aba_restore = calloc((size_t)trials, sizeof(double));
    double *t_jump = calloc((size_t)trials, sizeof(double));
    int changed_px_last = 0, max_mismatch_last = 0;

    for (int tr = 0; tr < trials; tr++) {
        fv_config cfg = fv_config_for_tier(FV_TIER_MINIMUM);
        cfg.skip_initial_probe = true;
        cfg.worker_threads = 1;

        fv_doc *doc = NULL;
        double a = fv_now_ms();
        CHECK(fv_open(path, NULL, &cfg, &doc) == FV_OK, "open layered pdf");
        t_open[tr] = fv_now_ms() - a;

        int nlayers = fv_layer_count(doc);
        CHECK(nlayers == 500, "500 OCG layers present");

        /* 1. Direct stock render vs recorded list render at sheet target_human */
        fv_tile_buf *ref_on = NULL, *list_on = NULL, *strip = NULL;
        double t0 = fv_now_ms();
        CHECK(fv_render_page_clipped_exact(doc, target_page_0based, 1.0f, 0, 0, 0, VW, VH, false, &ref_on) == FV_OK, "direct render on");
        t_direct[tr] = fv_now_ms() - t0;
        CHECK(check_sheet_marker(ref_on, target_human), "sheet identity marker matches target");

        t0 = fv_now_ms();
        CHECK(fv_render_page_clipped_exact(doc, target_page_0based, 1.0f, 0, 0, 0, VW, VH, true, &list_on) == FV_OK, "list render on");
        t_list[tr] = fv_now_ms() - t0;

        int max_d = 0;
        CHECK(count_diff_pixels(ref_on, list_on, &max_d) == 0, "list matches direct (all layers ON)");

        /* 2. 64x1080 exposed right edge strip exactness */
        t0 = fv_now_ms();
        CHECK(fv_render_page_clipped_exact(doc, target_page_0based, 1.0f, 0, VW - 64, 0, VW, VH, true, &strip) == FV_OK, "strip render");
        t_strip[tr] = fv_now_ms() - t0;
        for (int y = 0; y < VH; y++) {
            const uint8_t *sr = fv_tile_pixels(strip) + (size_t)y * (size_t)fv_tile_stride(strip);
            const uint8_t *fr = fv_tile_pixels(ref_on) + (size_t)y * (size_t)fv_tile_stride(ref_on) + (size_t)(VW - 64) * 4u;
            CHECK(memcmp(sr, fr, 64u * 4u) == 0, "64x1080 strip exact match");
        }
        fv_tile_unref(strip);
        fv_tile_unref(list_on);

        /* 3. Hide Layer 127, verify visible change + exact match vs fresh direct render (ZERO stale pixels!) */
        int lid = fv_layer_find_by_name(doc, "Layer 127");
        CHECK(lid >= 0, "found Layer 127");
        uint64_t rev_a = 0, hash_a = 0, rev_b = 0, hash_b = 0;
        fv_layer_get_state(doc, &rev_a, &hash_a);

        t0 = fv_now_ms();
        CHECK(fv_layer_set_enabled(doc, lid, false, &rev_b, &hash_b) == FV_OK, "hide Layer 127");
        fv_tile_buf *list_off = NULL, *ref_off = NULL;
        CHECK(fv_render_page_clipped_exact(doc, target_page_0based, 1.0f, 0, 0, 0, VW, VH, true, &list_off) == FV_OK, "engine render off");
        t_toggle[tr] = fv_now_ms() - t0;
        CHECK(rev_b > rev_a && hash_b != hash_a, "layer_rev & hash changed on hide");

        CHECK(fv_render_page_clipped_exact(doc, target_page_0based, 1.0f, 0, 0, 0, VW, VH, false, &ref_off) == FV_OK, "direct render off");
        changed_px_last = count_diff_pixels(ref_on, ref_off, NULL);
        CHECK(changed_px_last > 0, "Layer 127 toggle produces visible pixel change");

        int mismatch = count_diff_pixels(list_off, ref_off, &max_d);
        max_mismatch_last = mismatch;
        CHECK(mismatch == 0 && max_d == 0, "ZERO stale pixels after hiding Layer 127");

        /* 4. Restore Layer 127 (A -> B -> A): reuses cached display list A with zero rebuild! */
        uint64_t rev_a2 = 0, hash_a2 = 0;
        t0 = fv_now_ms();
        CHECK(fv_layer_set_enabled(doc, lid, true, &rev_a2, &hash_a2) == FV_OK, "restore Layer 127");
        CHECK(hash_a2 == hash_a, "restored hash equals original config A hash");
        fv_tile_buf *list_aba = NULL;
        CHECK(fv_render_page_clipped_exact(doc, target_page_0based, 1.0f, 0, 0, 0, VW, VH, true, &list_aba) == FV_OK, "A->B->A render");
        t_aba_restore[tr] = fv_now_ms() - t0;
        CHECK(count_diff_pixels(list_aba, ref_on, NULL) == 0, "A->B->A exact match");

        /* 5. Jump to sheet 17 if multi-page */
        if (fv_page_count(doc) > 17) {
            fv_tile_buf *p17 = NULL;
            t0 = fv_now_ms();
            CHECK(fv_render_page_clipped_exact(doc, 16, 1.0f, 0, 0, 0, VW, VH, false, &p17) == FV_OK, "jump sheet 17");
            t_jump[tr] = fv_now_ms() - t0;
            CHECK(check_sheet_marker(p17, 17), "sheet 17 marker verified");
            fv_tile_unref(p17);
        }

        fv_tile_unref(list_aba);
        fv_tile_unref(list_off);
        fv_tile_unref(ref_off);
        fv_tile_unref(ref_on);
        fv_close(doc);
    }

    printf("  [%-12s sheet=%5d n=%d] open=%.2fms | direct=%.1fms | list=%.1fms | strip64=%.2fms | toggle_to_exact=%.1fms (changed=%d, stale=%d) | ABA_restore=%.1fms | jump17=%.1fms\n",
           fv_page_count_hint_str(target_page_0based), target_human, trials,
           median(t_open, trials), median(t_direct, trials), median(t_list, trials),
           median(t_strip, trials), median(t_toggle, trials),
           changed_px_last, max_mismatch_last, median(t_aba_restore, trials), median(t_jump, trials));

    free(t_open); free(t_direct); free(t_list); free(t_strip);
    free(t_toggle); free(t_aba_restore); free(t_jump);
}

static void run_rapid_20_toggles_session(const char *path) {
    fv_config cfg = fv_config_for_tier(FV_TIER_MINIMUM);
    cfg.skip_initial_probe = true;
    fv_doc *doc = NULL;
    CHECK(fv_open(path, NULL, &cfg, &doc) == FV_OK, "open for rapid toggle session");
    fv_session *s = fv_session_create(doc, FV_SCHED_MERGE_DUE);
    CHECK(s != NULL, "session created");

    int lid = fv_layer_find_by_name(doc, "Layer 127");
    CHECK(lid >= 0, "Layer 127 found");

    double t_start = fv_now_ms();
    double max_ack = 0.0;
    uint64_t gen = 1;
    bool state = true;
    for (int i = 0; i < 20; i++) {
        state = !state;
        double ts = fv_now_ms();
        CHECK(fv_session_request_layer(s, lid, state, NULL) == FV_OK, "queue layer toggle");
        fv_view_req req = {
            .generation = ++gen, .page = 8999, .scale = 1.0f, .rotation = 0,
            .view_x0 = 0, .view_y0 = 0, .view_x1 = VW, .view_y1 = VH,
        };
        CHECK(fv_session_submit_view(s, &req) == FV_OK, "submit view after toggle");
        double ack = fv_now_ms() - ts;
        if (ack > max_ack) max_ack = ack;
    }

    /* Final state after 20 toggles (even count) is ON (true) */
    fv_session_wait_idle(s);
    double settle_ms = fv_now_ms() - t_start;

    /* Acquire all snapshots and verify final snapshot matches ground-truth direct render */
    fv_snapshot last_snap = {0};
    bool have_last = false;
    fv_snapshot cur;
    while (fv_session_acquire_snapshot(s, &cur)) {
        if (have_last) fv_session_release_snapshot(s, &last_snap);
        last_snap = cur;
        have_last = true;
    }
    CHECK(have_last && last_snap.status == FV_SNAP_FINAL, "got final snapshot");
    CHECK(last_snap.generation == gen, "final snapshot matches latest generation");
    CHECK(check_sheet_marker(last_snap.tiles[0].buf, 9000), "final sheet marker 9000");

    fv_tile_buf *ref = NULL;
    CHECK(fv_render_page_clipped_exact(doc, 8999, 1.0f, 0, 0, 0, VW, VH, false, &ref) == FV_OK, "ref render");
    CHECK(count_diff_pixels(last_snap.tiles[0].buf, ref, NULL) == 0, "final rapid-toggle snapshot exact match");
    fv_tile_unref(ref);
    fv_session_release_snapshot(s, &last_snap);

    fv_session_stats st;
    fv_session_get_stats(s, &st);
    printf("  [rapid 20x toggles] max_ack=%.3fms | total_settle=%.1fms | layer_applied=%llu | dropped_stale=%llu | dlist_rebuilds=%llu | dlist_hits=%llu\n",
           max_ack, settle_ms,
           (unsigned long long)st.layer_applied,
           (unsigned long long)st.jobs_dropped_stale,
           (unsigned long long)st.dlist_rebuilds,
           (unsigned long long)st.dlist_cache_hits);

    /* Jump to sheet 17 + close under load test */
    fv_view_req jreq = {
        .generation = ++gen, .page = 16, .scale = 1.0f, .rotation = 0,
        .view_x0 = 0, .view_y0 = 0, .view_x1 = VW, .view_y1 = VH,
    };
    fv_session_request_layer(s, lid, false, NULL);
    fv_session_submit_view(s, &jreq);
    fv_session_destroy(s); /* Must never deadlock or leak! */
    fv_close(doc);
}

static void run_highlight_edit_persistence_test(const char *src_pdf) {
    const char *copy_pdf = "/tmp/folvo_edit_test.pdf";
    fv_config cfg = fv_default_config();
    fv_doc *doc = NULL;
    CHECK(fv_open(src_pdf, NULL, &cfg, &doc) == FV_OK, "open for edit test");
    CHECK(fv_save_as(doc, copy_pdf, false, false, NULL) == FV_OK, "save copy");
    fv_close(doc);

    CHECK(fv_open(copy_pdf, NULL, &cfg, &doc) == FV_OK, "open edit copy");
    fv_quad q1 = {60, 120, 260, 120, 60, 145, 260, 145};
    int idx = -1;
    CHECK(fv_annot_add_markup(doc, 0, FV_ANNOT_HIGHLIGHT, &q1, 1, NULL, "edit-hl", &idx) == FV_OK, "create highlight");
    float blue[3] = {0.1f, 0.4f, 0.95f};
    CHECK(fv_annot_set_color(doc, 0, idx, blue) == FV_OK, "recolor highlight");
    CHECK(fv_annot_set_opacity(doc, 0, idx, 0.45f) == FV_OK, "change highlight opacity");
    fv_quad q2 = {80, 180, 300, 180, 80, 205, 300, 205};
    CHECK(fv_annot_move_quads(doc, 0, idx, &q2, 1) == FV_OK, "move highlight");

    fv_tile_buf *list_hl = NULL, *ref_hl = NULL;
    CHECK(fv_render_page_clipped_exact(doc, 0, 1.0f, 0, 0, 0, 612, 792, true, &list_hl) == FV_OK, "render edited list");
    CHECK(fv_render_page_clipped_exact(doc, 0, 1.0f, 0, 0, 0, 612, 792, false, &ref_hl) == FV_OK, "render edited direct");
    CHECK(count_diff_pixels(list_hl, ref_hl, NULL) == 0, "edited highlight list matches direct render");
    fv_tile_unref(list_hl); fv_tile_unref(ref_hl);

    double save_ms = 0;
    CHECK(fv_save_incremental(doc, &save_ms) == FV_OK, "incremental save edited highlight");
    fv_close(doc);

    /* Fresh reopen verification */
    CHECK(fv_open(copy_pdf, NULL, &cfg, &doc) == FV_OK, "reopen edited copy");
    fv_annot_info *alist = NULL; int an = 0;
    CHECK(fv_get_annots(doc, 0, &alist, &an) == FV_OK && an == 1, "highlight persisted after reopen");
    CHECK(alist[0].type == FV_ANNOT_HIGHLIGHT, "persisted type is highlight");
    CHECK(alist[0].color[2] > 0.8f, "persisted color is blue");
    fv_free_annots(alist, an);
    fv_close(doc);
    remove(copy_pdf);
    printf("  [highlight edit]    create/recolor/opacity/move/inc-save(%.2fms)/reopen OK (0 pixel diff)\n", save_ms);
}

static void run_zoom_scissor_regression_test(const char *path) {
    fv_config cfg = fv_config_for_tier(FV_TIER_MINIMUM);
    cfg.skip_initial_probe = true;
    fv_doc *doc = NULL;
    CHECK(fv_open(path, NULL, &cfg, &doc) == FV_OK, "open for zoom scissor test");

    /* 2048x2048 pt sheet: at 0.20x -> 410x410 px; at 0.50x -> 1024x1024 px; at 2.0x tile -> 512x512 px */
    struct { float scale; int x0, y0, x1, y1; const char *label; } cases[] = {
        { 0.20f,    0,    0,  410,  410, "0.20x full sheet (CAD zoom-out)" },
        { 0.50f,    0,    0, 1024, 1024, "0.50x full sheet" },
        { 2.00f, 1536, 1536, 2048, 2048, "2.00x far corner tile" },
    };
    for (int i = 0; i < 3; i++) {
        fv_tile_buf *list_b = NULL, *ref_b = NULL;
        CHECK(fv_render_page_clipped_exact(doc, 0, cases[i].scale, 0,
                                           cases[i].x0, cases[i].y0, cases[i].x1, cases[i].y1,
                                           true, &list_b) == FV_OK, "zoom list render");
        CHECK(fv_render_page_clipped_exact(doc, 0, cases[i].scale, 0,
                                           cases[i].x0, cases[i].y0, cases[i].x1, cases[i].y1,
                                           false, &ref_b) == FV_OK, "zoom direct render");
        int max_d = 0;
        int diff = count_diff_pixels(list_b, ref_b, &max_d);
        if (diff != 0) {
            fprintf(stderr, "ZOOM SCISSOR DIFF [%s]: diff=%d max_d=%d\n", cases[i].label, diff, max_d);
        }
        CHECK(diff == 0 && max_d == 0, "zoom list matches direct render pixel-for-pixel");
        printf("  [zoom scissor]      %-32s diff=%d max_d=%d\n", cases[i].label, diff, max_d);
        fv_tile_unref(list_b);
        fv_tile_unref(ref_b);
    }
    fv_close(doc);
}

int main(int argc, char **argv) {
    const char *kit = argc > 1 ? argv[1] :
        "/home/antigravity/.gemini/jetski/brain/v1/default/jetski_remote_agents_3p_devbox/60c03409-849a-4f4b-bf92-77ce81eb7cea/scratch/agent_kit/PDF-Engine-Agent-Kit/layers";
    char p1[1024], p10k[1024];
    snprintf(p1, sizeof(p1), "%s/plan-1.pdf", kit);
    snprintf(p10k, sizeof(p10k), "%s/plan-10000.pdf", kit);

    printf("=== Folvo Core Layer Correctness, Rapid Toggle & Edit Suite ===\n");
    run_layer_regression(p1, 0, 5);
    run_layer_regression(p10k, 8999, 5);
    run_rapid_20_toggles_session(p10k);
    run_zoom_scissor_regression_test(p1);
    run_highlight_edit_persistence_test("tests/fixtures/small_extra.pdf");
    printf("ALL %d CHECKS PASSED!\n", g_checks);
    return 0;
}
