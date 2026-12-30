#define _POSIX_C_SOURCE 200809L
#include "folvo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void sleep_until_ms(double target_ms) {
    for (;;) {
        double now = fv_now_ms();
        double rem = target_ms - now;
        if (rem <= 0.05) break;
        struct timespec ts;
        ts.tv_sec = (time_t)(rem / 1000.0);
        ts.tv_nsec = (long)((rem - ts.tv_sec * 1000.0) * 1e6);
        nanosleep(&ts, NULL);
    }
}

static int run_pan_control(const char *pdf_path, int page, int vw, int vh,
                           int steps, double cadence_ms, fv_sched_policy policy,
                           int trials) {
    fv_config cfg = fv_config_for_tier(FV_TIER_MINIMUM);
    cfg.skip_initial_probe = true;
    cfg.worker_threads = 1;

    double best_settle = 1e9, med_settle = 0, med_missing = 0;
    double *settles = calloc((size_t)trials, sizeof(double));
    double *missings = calloc((size_t)trials, sizeof(double));
    uint64_t last_jobs = 0, last_merged = 0;
    double last_cpu = 0;

    for (int tr = 0; tr < trials; tr++) {
        fv_doc *doc = NULL;
        if (fv_open(pdf_path, NULL, &cfg, &doc) != FV_OK) {
            fprintf(stderr, "Failed to open %s\n", pdf_path);
            free(settles); free(missings);
            return 1;
        }
        /* Warm initial display list so we isolate pan rasterization scheduling */
        fv_tile_buf *warm = NULL;
        fv_render_page_clipped_exact(doc, page, 2.0f, 0, 0, 1130, 64, 1130 + vh, true, &warm);
        fv_tile_unref(warm);

        fv_session *s = fv_session_create(doc, policy);
        double t0 = fv_now_ms();
        double submit_times[32] = {0};
        for (int i = 0; i < steps; i++) {
            sleep_until_ms(t0 + i * cadence_ms);
            int x0 = i * 64;
            submit_times[i] = fv_now_ms();
            fv_view_req req = {
                .generation = 1,
                .page = page,
                .scale = 2.0f,
                .rotation = 0,
                .view_x0 = x0,
                .view_y0 = 1130,
                .view_x1 = x0 + 64,
                .view_y1 = 1130 + vh,
            };
            fv_session_submit_view(s, &req);
        }

        /* Drain snapshots as they publish and measure area-time missing fraction */
        int covered_x = 0;
        double area_time_ms = 0.0;
        fv_snapshot snap;
        while (covered_x < steps * 64) {
            if (fv_session_acquire_snapshot(s, &snap)) {
                double done_t = fv_now_ms();
                int s0 = snap.view_x0 / 64;
                int s1 = snap.view_x1 / 64;
                for (int k = s0; k < s1 && k < steps; k++) {
                    double wait_ms = done_t - submit_times[k];
                    if (wait_ms > 0) area_time_ms += wait_ms * (64.0 / (double)vw);
                }
                if (snap.view_x1 > covered_x) covered_x = snap.view_x1;
                fv_session_release_snapshot(s, &snap);
            } else {
                struct timespec ts = {0, 200000}; /* 0.2ms */
                nanosleep(&ts, NULL);
            }
        }
        double settle_ms = fv_now_ms() - (t0 + (steps - 1) * cadence_ms);
        if (settle_ms < 0) settle_ms = 0;
        settles[tr] = settle_ms;
        missings[tr] = area_time_ms;
        if (settle_ms < best_settle) best_settle = settle_ms;

        fv_session_stats st;
        fv_session_get_stats(s, &st);
        last_jobs = st.jobs_dispatched;
        last_merged = st.jobs_merged;
        last_cpu = st.total_job_cpu_ms;

        fv_session_destroy(s);
        fv_close(doc);
    }

    for (int i = 0; i < trials; i++) {
        for (int j = i + 1; j < trials; j++) {
            if (settles[j] < settles[i]) { double t = settles[i]; settles[i] = settles[j]; settles[j] = t; }
            if (missings[j] < missings[i]) { double t = missings[i]; missings[i] = missings[j]; missings[j] = t; }
        }
    }
    med_settle = settles[trials / 2];
    med_missing = missings[trials / 2];

    printf("  [%4dx%-4d %2dx64px @ %5.2fms | %-9s] jobs=%2llu merged=%2llu | settle_med=%6.2fms | missing_area_ms=%6.2f | cpu=%6.2fms\n",
           vw, vh, steps, cadence_ms,
           policy == FV_SCHED_FIFO ? "FIFO" : "MERGE_DUE",
           (unsigned long long)last_jobs, (unsigned long long)last_merged,
           med_settle, med_missing, last_cpu);

    free(settles); free(missings);
    return 0;
}

int main(int argc, char **argv) {
    const char *pdf = argc > 1 ? argv[1] :
        "/home/antigravity/.gemini/jetski/brain/v1/default/jetski_remote_agents_3p_devbox/60c03409-849a-4f4b-bf92-77ce81eb7cea/scratch/agent_kit/PDF-Engine-Agent-Kit/layers/plan-1.pdf";
    printf("=== Folvo Core Deterministic Pan Controls (FIFO vs MERGE_DUE) ===\n");
    printf("Fixture: %s\n", pdf);
    run_pan_control(pdf, 0, 1920, 1080, 16, 5.56,  FV_SCHED_FIFO,      5);
    run_pan_control(pdf, 0, 1920, 1080, 16, 5.56,  FV_SCHED_MERGE_DUE, 5);
    run_pan_control(pdf, 0, 1366, 768,   8, 16.67, FV_SCHED_FIFO,      5);
    run_pan_control(pdf, 0, 1366, 768,   8, 16.67, FV_SCHED_MERGE_DUE, 5);
    return 0;
}
