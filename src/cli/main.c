#include "folvo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_outline_tree(const fv_outline_item *items, int count, int depth) {
    for (int i = 0; i < count; i++) {
        for (int d = 0; d < depth; d++) printf("  ");
        printf("- %s (p.%d)\n", items[i].title ? items[i].title : "", items[i].page_index + 1);
        if (items[i].children && items[i].child_count > 0) {
            print_outline_tree(items[i].children, items[i].child_count, depth + 1);
        }
    }
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Folvo CLI — fast core engine inspector, editor & benchmark\n"
        "Usage:\n"
        "  %s info   <file.pdf> [--pw PASS] [--outline]\n"
        "  %s text   <file.pdf> [--page N] [--pw PASS]\n"
        "  %s ocr    <file.pdf> [--page N] [--dpi D] [--lang eng] [--pw PASS]\n"
        "  %s search <file.pdf> <query> [--index] [--pw PASS]\n"
        "  %s edit   <file.pdf> [ops...] -o <out.pdf> [--pw PASS]\n"
        "      --rotate PAGE DEG    rotate page (1-based) by DEG\n"
        "      --delete PAGE        delete page (1-based)\n"
        "      --dup PAGE           duplicate page (1-based)\n"
        "      --blank AT           insert blank page at 1-based position\n"
        "      --merge OTHER.pdf    append another PDF\n"
        "      --extract FROM-TO    extract 1-based range to -o <out.pdf>\n"
        "      --title STR          set PDF title metadata\n"
        "      --author STR         set PDF author metadata\n"
        "      --unlock             strip copy/print encryption restrictions\n"
        "      --optimize           GC + compress streams on save\n"
        "      --flatten            flatten annotations into page content\n"
        "  %s bench  <file.pdf> [--workers W] [--pages N] [--pw PASS]\n",
        prog, prog, prog, prog, prog, prog);
}

static int cmd_info(int argc, char **argv) {
    if (argc < 1) return 1;
    const char *path = argv[0], *pw = NULL;
    bool show_outline = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pw") == 0 && i + 1 < argc) pw = argv[++i];
        else if (strcmp(argv[i], "--outline") == 0) show_outline = true;
    }
    fv_doc *doc = NULL;
    fv_config cfg = fv_default_config();
    fv_status st = fv_open(path, pw, &cfg, &doc);
    if (st != FV_OK) { fprintf(stderr, "Error: %s\n", fv_status_str(st)); return 1; }

    fv_doc_info info;
    fv_get_info(doc, &info);
    printf("File:            %s\n", info.path);
    printf("Size:            %.2f MiB (%llu bytes)\n", (double)info.file_size / (1024.0 * 1024.0),
           (unsigned long long)info.file_size);
    printf("Pages:           %d\n", info.page_count);
    printf("PDF Version:     %.1f\n", (double)info.pdf_version / 10.0);
    printf("Open Time:       %.2f ms\n", info.open_ms);
    printf("Encrypted:       %s\n", info.is_encrypted ? "yes" : "no");
    printf("Copy Restricted: %s%s\n", info.is_copy_restricted ? "yes" : "no",
           info.is_copy_restricted ? " (Folvo can still extract text!)" : "");
    printf("Permissions:    %s%s%s%s\n",
           (info.permissions & FV_PERM_PRINT) ? " print" : "",
           (info.permissions & FV_PERM_MODIFY) ? " modify" : "",
           (info.permissions & FV_PERM_COPY) ? " copy" : "",
           (info.permissions & FV_PERM_ANNOTATE) ? " annotate" : "");
    if (info.title[0])    printf("Title:           %s\n", info.title);
    if (info.author[0])   printf("Author:          %s\n", info.author);
    if (info.subject[0])  printf("Subject:         %s\n", info.subject);
    if (info.producer[0]) printf("Producer:        %s\n", info.producer);
    printf("OCR Available:   %s\n", fv_ocr_available() ? "yes (Tesseract)" : "no");
    printf("IncrementalSave: %s\n", fv_can_save_incremental(doc) ? "yes" : "no");

    if (show_outline) {
        fv_outline_item *ol = NULL;
        int ol_n = 0;
        if (fv_get_outline(doc, &ol, &ol_n) == FV_OK && ol_n > 0) {
            printf("\nOutline (%d top-level items):\n", ol_n);
            print_outline_tree(ol, ol_n, 0);
            fv_free_outline(ol, ol_n);
        } else {
            printf("\nOutline: (none)\n");
        }
    }
    fv_close(doc);
    return 0;
}

static int cmd_text(int argc, char **argv) {
    if (argc < 1) return 1;
    const char *path = argv[0], *pw = NULL;
    int page = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pw") == 0 && i + 1 < argc) pw = argv[++i];
        else if (strcmp(argv[i], "--page") == 0 && i + 1 < argc) page = atoi(argv[++i]);
    }
    fv_doc *doc = NULL;
    fv_config cfg = fv_default_config();
    if (fv_open(path, pw, &cfg, &doc) != FV_OK) { fprintf(stderr, "Failed to open\n"); return 1; }
    char *txt = NULL;
    size_t len = 0;
    fv_status st = fv_extract_page_text(doc, page - 1, &txt, &len);
    if (st == FV_OK && txt) {
        fwrite(txt, 1, len, stdout);
        free(txt);
    } else {
        fprintf(stderr, "Extract failed: %s\n", fv_status_str(st));
    }
    fv_close(doc);
    return st == FV_OK ? 0 : 1;
}

static int cmd_ocr(int argc, char **argv) {
    if (argc < 1) return 1;
    const char *path = argv[0], *pw = NULL, *lang = "eng";
    int page = 1, dpi = 250;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pw") == 0 && i + 1 < argc) pw = argv[++i];
        else if (strcmp(argv[i], "--page") == 0 && i + 1 < argc) page = atoi(argv[++i]);
        else if (strcmp(argv[i], "--dpi") == 0 && i + 1 < argc) dpi = atoi(argv[++i]);
        else if (strcmp(argv[i], "--lang") == 0 && i + 1 < argc) lang = argv[++i];
    }
    fv_doc *doc = NULL;
    fv_config cfg = fv_default_config();
    if (fv_open(path, pw, &cfg, &doc) != FV_OK) { fprintf(stderr, "Failed to open\n"); return 1; }
    char *txt = NULL;
    size_t len = 0;
    double t0 = fv_now_ms();
    fv_status st = fv_ocr_page(doc, page - 1, dpi, lang, &txt, &len);
    double dt = fv_now_ms() - t0;
    if (st == FV_OK && txt) {
        fprintf(stderr, "[OCR p.%d @ %d dpi finished in %.1f ms, %zu bytes]\n", page, dpi, dt, len);
        fwrite(txt, 1, len, stdout);
        free(txt);
    } else {
        fprintf(stderr, "OCR failed: %s (%s)\n", fv_status_str(st), fv_last_error(doc));
    }
    fv_close(doc);
    return st == FV_OK ? 0 : 1;
}

static int cmd_search(int argc, char **argv) {
    if (argc < 2) return 1;
    const char *path = argv[0], *query = argv[1], *pw = NULL;
    bool use_idx = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--pw") == 0 && i + 1 < argc) pw = argv[++i];
        else if (strcmp(argv[i], "--index") == 0) use_idx = true;
    }
    fv_doc *doc = NULL;
    fv_config cfg = fv_default_config();
    if (fv_open(path, pw, &cfg, &doc) != FV_OK) { fprintf(stderr, "Failed to open\n"); return 1; }
    if (use_idx) {
        double ti = fv_now_ms();
        fv_build_search_index(doc);
        printf("Index built in %.1f ms\n", fv_now_ms() - ti);
    }
    fv_search_results res;
    fv_search_all(doc, query, false, 5000, &res);
    printf("Found %d matches in %.2f ms (used_index=%s)\n",
           res.count, res.elapsed_ms, res.used_index ? "yes" : "no");
    int show = res.count < 20 ? res.count : 20;
    for (int i = 0; i < show; i++) {
        printf("  p.%d  [%.1f, %.1f, %.1f, %.1f]\n", res.hits[i].page + 1,
               res.hits[i].rect.x0, res.hits[i].rect.y0, res.hits[i].rect.x1, res.hits[i].rect.y1);
    }
    fv_free_search_results(&res);
    fv_close(doc);
    return 0;
}

static int cmd_edit(int argc, char **argv) {
    if (argc < 1) return 1;
    const char *path = argv[0], *pw = NULL, *out_path = NULL;
    bool unlock = false, optimize = false, flatten = false;
    int extract_a = -1, extract_b = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pw") == 0 && i + 1 < argc) pw = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (strcmp(argv[i], "--unlock") == 0) unlock = true;
        else if (strcmp(argv[i], "--optimize") == 0) optimize = true;
        else if (strcmp(argv[i], "--flatten") == 0) flatten = true;
    }
    if (!out_path) { fprintf(stderr, "Missing -o <out.pdf>\n"); return 1; }

    fv_doc *doc = NULL;
    fv_config cfg = fv_default_config();
    if (fv_open(path, pw, &cfg, &doc) != FV_OK) { fprintf(stderr, "Failed to open\n"); return 1; }

    fv_status st = FV_OK;
    for (int i = 1; i < argc && st == FV_OK; i++) {
        if (strcmp(argv[i], "--pw") == 0 || strcmp(argv[i], "-o") == 0) { i++; continue; }
        else if (strcmp(argv[i], "--rotate") == 0 && i + 2 < argc) {
            int p = atoi(argv[++i]) - 1, d = atoi(argv[++i]);
            st = fv_edit_rotate_page(doc, p, d);
        } else if (strcmp(argv[i], "--delete") == 0 && i + 1 < argc) {
            st = fv_edit_delete_page(doc, atoi(argv[++i]) - 1);
        } else if (strcmp(argv[i], "--dup") == 0 && i + 1 < argc) {
            st = fv_edit_duplicate_page(doc, atoi(argv[++i]) - 1, NULL);
        } else if (strcmp(argv[i], "--blank") == 0 && i + 1 < argc) {
            st = fv_edit_insert_blank(doc, atoi(argv[++i]) - 1, 612, 792);
        } else if (strcmp(argv[i], "--merge") == 0 && i + 1 < argc) {
            st = fv_edit_merge_file(doc, argv[++i], NULL, NULL);
        } else if (strcmp(argv[i], "--extract") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d-%d", &extract_a, &extract_b) != 2) {
                fprintf(stderr, "Invalid --extract range (expected FROM-TO)\n");
                fv_close(doc); return 1;
            }
        } else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            st = fv_edit_set_metadata(doc, argv[++i], NULL, NULL, NULL);
        } else if (strcmp(argv[i], "--author") == 0 && i + 1 < argc) {
            st = fv_edit_set_metadata(doc, NULL, argv[++i], NULL, NULL);
        }
    }
    if (st == FV_OK && flatten) st = fv_edit_flatten_annots(doc);

    double save_ms = 0;
    if (st == FV_OK) {
        if (extract_a > 0 && extract_b >= extract_a) {
            double t0 = fv_now_ms();
            st = fv_edit_extract_range(doc, extract_a - 1, extract_b - 1, out_path);
            save_ms = fv_now_ms() - t0;
        } else {
            st = fv_save_as(doc, out_path, optimize, unlock, &save_ms);
        }
    }
    if (st == FV_OK) {
        printf("Saved %s in %.2f ms (pages=%d)\n", out_path, save_ms, fv_page_count(doc));
    } else {
        fprintf(stderr, "Edit/save failed: %s (%s)\n", fv_status_str(st), fv_last_error(doc));
    }
    fv_close(doc);
    return st == FV_OK ? 0 : 1;
}

static int cmd_bench(int argc, char **argv) {
    if (argc < 1) return 1;
    const char *path = argv[0], *pw = NULL;
    int workers = 0, sample_pages = 40;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pw") == 0 && i + 1 < argc) pw = argv[++i];
        else if (strcmp(argv[i], "--workers") == 0 && i + 1 < argc) workers = atoi(argv[++i]);
        else if (strcmp(argv[i], "--pages") == 0 && i + 1 < argc) sample_pages = atoi(argv[++i]);
    }

    fv_config cfg = fv_default_config();
    cfg.worker_threads = workers;
    fv_doc *doc = NULL;
    double rss0 = (double)fv_process_rss_bytes() / (1024.0 * 1024.0);
    fv_status st = fv_open(path, pw, &cfg, &doc);
    if (st != FV_OK) { fprintf(stderr, "Failed to open: %s\n", fv_status_str(st)); return 1; }

    fv_doc_info info;
    fv_get_info(doc, &info);
    if (sample_pages > info.page_count) sample_pages = info.page_count;

    printf("=== Folvo Benchmark: %s ===\n", info.path);
    printf("Size: %.2f MiB | Pages: %d | Workers: %d\n",
           (double)info.file_size / (1024.0 * 1024.0), info.page_count,
           cfg.worker_threads > 0 ? cfg.worker_threads : 3);
    printf("1. Cold open:                  %.2f ms (RSS %.1f -> %.1f MiB)\n",
           info.open_ms, rss0, (double)fv_process_rss_bytes() / (1024.0 * 1024.0));

    /* 2. First page sync render (cold parse + raster) */
    fv_tile_buf *tb = NULL;
    double t0 = fv_now_ms();
    fv_render_page_sync(doc, 0, 1.5f, 0, &tb);
    double first_ms = fv_now_ms() - t0;
    int pw_px = fv_tile_width(tb), ph_px = fv_tile_height(tb);
    fv_tile_unref(tb);
    printf("2. First page render (1.5x):   %.2f ms (%dx%d px)\n", first_ms, pw_px, ph_px);

    /* 3. Zoom re-render (display-list cache HIT!) */
    t0 = fv_now_ms();
    fv_render_page_sync(doc, 0, 2.5f, 0, &tb);
    double zoom_ms = fv_now_ms() - t0;
    fv_tile_unref(tb);
    printf("3. Zoom re-render (2.5x DL):   %.2f ms\n", zoom_ms);

    /* 4. Parallel tiled rendering throughput */
    uint64_t gen = fv_render_begin_frame(doc);
    t0 = fv_now_ms();
    int tiles_queued = 0;
    for (int p = 0; p < sample_pages; p++) {
        fv_page_geom g;
        fv_page_geom_get(doc, p, &g);
        float scale = 1.5f;
        int tx_n = (int)((g.width * scale + 511) / 512);
        int ty_n = (int)((g.height * scale + 511) / 512);
        for (int ty = 0; ty < ty_n; ty++) {
            for (int tx = 0; tx < tx_n; tx++) {
                fv_tile_buf *hit = fv_tile_get_or_queue(doc, p, scale, 0, tx, ty, 5, gen);
                if (hit) fv_tile_unref(hit);
                tiles_queued++;
            }
        }
    }
    fv_render_wait_idle(doc);
    double tile_total_ms = fv_now_ms() - t0;
    printf("4. Tiled render (%2d pages, %d tiles): %.1f ms (%.2f ms/page, %.1f tiles/s)\n",
           sample_pages, tiles_queued, tile_total_ms,
           sample_pages > 0 ? tile_total_ms / sample_pages : 0,
           tile_total_ms > 0 ? tiles_queued * 1000.0 / tile_total_ms : 0);

    /* 5. Cache-hit re-request latency */
    t0 = fv_now_ms();
    int hits = 0;
    for (int p = 0; p < sample_pages; p++) {
        fv_tile_buf *hit = fv_tile_get_or_queue(doc, p, 1.5f, 0, 0, 0, 5, gen);
        if (hit) { hits++; fv_tile_unref(hit); }
    }
    double hit_ms = fv_now_ms() - t0;
    printf("5. Tile cache hits (%d/%d):     %.3f ms total (%.4f ms/tile)\n",
           hits, sample_pages, hit_ms, sample_pages > 0 ? hit_ms / sample_pages : 0);

    /* 6. Unindexed search across entire document */
    fv_search_results sr;
    fv_search_all(doc, "Performance", false, 10000, &sr);
    printf("6. Raw search ('Performance'): %.2f ms (%d hits)\n", sr.elapsed_ms, sr.count);
    fv_free_search_results(&sr);

    /* 7. Build trigram index + indexed repeat search */
    t0 = fv_now_ms();
    fv_build_search_index(doc);
    double idx_ms = fv_now_ms() - t0;
    fv_search_all(doc, "Performance", false, 10000, &sr);
    printf("7. Trigram index build:        %.1f ms\n", idx_ms);
    printf("8. Indexed search:             %.3f ms (%d hits, used_index=%s)\n",
           sr.elapsed_ms, sr.count, sr.used_index ? "yes" : "no");
    fv_free_search_results(&sr);

    /* 9. Incremental save test on a temp copy */
    char tmp_copy[] = "/tmp/folvo_bench_inc.pdf";
    double full_save_ms = 0;
    fv_save_as(doc, tmp_copy, false, false, &full_save_ms);
    fv_close(doc);

    fv_doc *cdoc = NULL;
    if (fv_open(tmp_copy, pw, &cfg, &cdoc) == FV_OK) {
        fv_annot_add_note(cdoc, 0, (fv_point){40, 40}, NULL, "benchmark note", NULL);
        double inc_ms = 0;
        fv_status ist = fv_save_incremental(cdoc, &inc_ms);
        printf("9. Save comparison:            full=%.2f ms | incremental=%.2f ms (%s)\n",
               full_save_ms, inc_ms, fv_status_str(ist));
        fv_perf_stats ps;
        fv_get_perf_stats(cdoc, &ps);
        printf("   Final RSS:                  %.1f MiB | Tile cache: %.1f/%.1f MiB\n",
               (double)ps.rss_bytes / (1024.0 * 1024.0),
               (double)ps.tile_cache_bytes / (1024.0 * 1024.0),
               (double)ps.tile_cache_budget / (1024.0 * 1024.0));
        fv_close(cdoc);
    }
    remove(tmp_copy);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { print_usage(argv[0]); return 1; }
    const char *cmd = argv[1];
    if (strcmp(cmd, "info") == 0)   return cmd_info(argc - 2, argv + 2);
    if (strcmp(cmd, "text") == 0)   return cmd_text(argc - 2, argv + 2);
    if (strcmp(cmd, "ocr") == 0)    return cmd_ocr(argc - 2, argv + 2);
    if (strcmp(cmd, "search") == 0) return cmd_search(argc - 2, argv + 2);
    if (strcmp(cmd, "edit") == 0)   return cmd_edit(argc - 2, argv + 2);
    if (strcmp(cmd, "bench") == 0)  return cmd_bench(argc - 2, argv + 2);
    print_usage(argv[0]);
    return 1;
}
