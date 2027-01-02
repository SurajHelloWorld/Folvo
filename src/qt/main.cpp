#include "PdfViewItem.h"

#include <QDir>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QScreen>
#include <QSGRendererInterface>
#include <QStringList>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

#ifndef FOLVO_GIT_COMMIT
#define FOLVO_GIT_COMMIT "unknown"
#endif
#ifndef FOLVO_BUILD_ID
#define FOLVO_BUILD_ID "folvo-dev"
#endif
#ifndef FOLVO_RPM_RELEASE
#define FOLVO_RPM_RELEASE "dev"
#endif

static QString apiToString(QSGRendererInterface::GraphicsApi api) {
    switch (api) {
        case QSGRendererInterface::Vulkan:     return QStringLiteral("Vulkan");
        case QSGRendererInterface::OpenGL:     return QStringLiteral("OpenGL");
        case QSGRendererInterface::Software:   return QStringLiteral("Software");
        case QSGRendererInterface::Direct3D11: return QStringLiteral("D3D11");
        case QSGRendererInterface::Metal:      return QStringLiteral("Metal");
        default:                               return QStringLiteral("Unknown");
    }
}

static double rusageToMs(const struct timeval &tv) {
    return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

static double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = std::min(v.size() - 1, static_cast<size_t>((v.size() - 1) * p));
    return v[idx];
}

int main(int argc, char *argv[]) {
    QString rhiArg = qEnvironmentVariable("FOLVO_RHI_BACKEND", "auto").toLower();
    QString startupFile;
    QString screenshotDir;
    bool startupPerf = false;
    bool benchMode = false;
    bool suspendTestMode = false;
    bool soak120Mode = false;
    int gpuBudgetMB = -1;

    for (int i = 1; i < argc; ++i) {
        const QString a = QString::fromLocal8Bit(argv[i]);
        if (a == QStringLiteral("--perf")) {
            startupPerf = true;
        } else if (a == QStringLiteral("--bench")) {
            benchMode = true;
            startupPerf = true;
        } else if (a == QStringLiteral("--suspend-render-test")) {
            suspendTestMode = true;
            startupPerf = true;
        } else if (a == QStringLiteral("--soak-120s")) {
            soak120Mode = true;
            startupPerf = true;
        } else if (a == QStringLiteral("--rhi") && i + 1 < argc) {
            rhiArg = QString::fromLocal8Bit(argv[++i]).toLower();
        } else if (a == QStringLiteral("--gpu-budget-mb") && i + 1 < argc) {
            gpuBudgetMB = QString::fromLocal8Bit(argv[++i]).toInt();
        } else if (a == QStringLiteral("--cpu-budget-mb") && i + 1 < argc) {
            qputenv("FOLVO_CPU_BUDGET_MB", argv[++i]);
        } else if (a == QStringLiteral("--store-budget-mb") && i + 1 < argc) {
            qputenv("FOLVO_STORE_BUDGET_MB", argv[++i]);
        } else if (a == QStringLiteral("--screenshot-dir") && i + 1 < argc) {
            screenshotDir = QString::fromLocal8Bit(argv[++i]);
        } else if (!a.startsWith('-') && startupFile.isEmpty()) {
            startupFile = a;
        }
    }

    if (rhiArg == QStringLiteral("vulkan")) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Vulkan);
    } else if (rhiArg == QStringLiteral("opengl") || rhiArg == QStringLiteral("gl")) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    } else if (rhiArg == QStringLiteral("software") || rhiArg == QStringLiteral("sw")) {
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    }

    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("Folvo"));
    app.setOrganizationName(QStringLiteral("Folvo"));
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/folvo.png")));

    qmlRegisterType<PdfViewItem>("Folvo", 1, 0, "FolvoPdfView");

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty(QStringLiteral("startupFile"), startupFile);
    engine.rootContext()->setContextProperty(QStringLiteral("startupPerf"), startupPerf);

    const QUrl url(QStringLiteral("qrc:/qml/Main.qml"));
    QObject::connect(
        &engine, &QQmlApplicationEngine::objectCreated, &app,
        [&](QObject *obj, const QUrl &objUrl) {
            if (!obj && url == objUrl) {
                QCoreApplication::exit(-1);
                return;
            }
            if ((!benchMode && !suspendTestMode && !soak120Mode) || !obj) return;

            auto *win = qobject_cast<QQuickWindow *>(obj);
            auto *pdf = obj->findChild<PdfViewItem *>();
            if (!win || !pdf) {
                std::fprintf(stderr, "BENCH ERROR: could not locate QQuickWindow or PdfViewItem\n");
                QCoreApplication::exit(2);
                return;
            }
            if (gpuBudgetMB > 0) pdf->setGpuBudgetMB(gpuBudgetMB);
            if (!screenshotDir.isEmpty()) QDir().mkpath(screenshotDir);

            struct BenchState {
                enum Phase { WaitBase, RunSeq, HighMagPan, FinalSettle, Done } phase = WaitBase;
                QElapsedTimer totalTimer;
                QElapsedTimer phaseTimer;
                QElapsedTimer frameTimer;
                struct rusage ruStart{};

                double anchorPtX = 0.0;
                double anchorPtY = 0.0;
                double fitZoom = 1.0;
                double maxAnchorDriftPx = 0.0;

                double baseReadyMs = -1.0;
                double firstVisibleMs = -1.0;
                double finalSettleMs = 0.0;
                double zoomWallMs = 0.0;
                double panWallMs = 0.0;

                int visibilityChanges = 0;
                bool interruptedByUnexpose = false;
                bool everExposed = false;

                double minValidCovPct = 100.0;
                double sumValidCovPct = 0.0;
                double sumNativeCovPct = 0.0;
                double sumFallbackCovPct = 0.0;
                double sumOverdraw = 0.0;
                int covSamples = 0;
                int blankFrames = 0;
                int partialFrames = 0;
                int step = 0;
                int nextShotIdx = 0;
                int lastSoakSampleSec = -1;

                qint64 postBaseUpBytesStart = 0;
                qint64 postBaseUpCountStart = 0;

                std::vector<double> zoomFrameMs;
                std::vector<double> panFrameMs;
                std::vector<double> cameraMs;
                std::vector<double> syncMs;

                struct FrameSpike {
                    const char *phase;
                    double dtMs;
                    double updateMs;
                    double cameraMs;
                    double zoom;
                    int pyrLevel;
                    uint64_t fbLookups;
                    uint64_t uploads;
                    int queueDepth;
                    bool active;
                    bool exposed;
                    bool visible;
                };
                std::vector<FrameSpike> spikes50;
                uint64_t totalSpikes50 = 0;
                uint64_t maxFallbackLookups = 0;

                double zoomStart = 0.0;
                double zoomEnd = 0.0;
                double zoomMin = 1e9;
                double zoomMax = 0.0;
                int zoomSteps = 0;
                int panSteps = 0;
            };

            auto st = std::make_shared<BenchState>();
            getrusage(RUSAGE_SELF, &st->ruStart);
            st->totalTimer.start();
            st->phaseTimer.start();
            st->frameTimer.start();

            /* Track window exposure / visibility to flag interrupted benchmarks */
            QObject::connect(win, &QWindow::visibleChanged, pdf, [st](bool vis) {
                st->visibilityChanges++;
                if (!vis && (st->phase == BenchState::RunSeq || st->phase == BenchState::HighMagPan)) {
                    st->interruptedByUnexpose = true;
                }
            });
            QObject::connect(win, &QWindow::visibilityChanged, pdf, [st, win]() {
                st->visibilityChanges++;
                if (!win->isExposed() && (st->phase == BenchState::RunSeq || st->phase == BenchState::HighMagPan)) {
                    st->interruptedByUnexpose = true;
                }
            });

            const double screenHz = (win->screen() && win->screen()->refreshRate() > 1.0)
                                        ? win->screen()->refreshRate()
                                        : 60.0;

            auto *driver = new QTimer(win);
            driver->setInterval(8);

            auto maybeSaveShot = [win, screenshotDir](const QString &name) {
                if (screenshotDir.isEmpty()) return;
                const QImage img = win->grabWindow();
                if (!img.isNull()) img.save(QDir(screenshotDir).filePath(name));
            };

            auto printReport = [st, win, pdf, startupFile, screenHz, suspendTestMode, soak120Mode]() {
                struct rusage ruEnd{};
                getrusage(RUSAGE_SELF, &ruEnd);
                const double wallMs = st->totalTimer.nsecsElapsed() / 1e6;
                const double userMs = rusageToMs(ruEnd.ru_utime) - rusageToMs(st->ruStart.ru_utime);
                const double sysMs  = rusageToMs(ruEnd.ru_stime) - rusageToMs(st->ruStart.ru_stime);

                fv_render_perf_counters pc{};
                pdf->getPerfCounters(&pc);
                fv_tile_audit_stats ta{};
                pdf->getTileAuditStats(&ta);
                const auto lt = pdf->getTileLifetimeStats();
                const auto rq = pdf->getResQualityStats();
                int wMax = 0, wNav = 0, wCur = 0;
                pdf->getWorkerCaps(&wMax, &wNav, &wCur);
                fv_perf_stats ps{};
                pdf->getDocStats(&ps);
                const QString api = apiToString(win->rendererInterface()
                                                    ? win->rendererInterface()->graphicsApi()
                                                    : QSGRendererInterface::Unknown);

                const double avgValid = st->covSamples > 0 ? st->sumValidCovPct / st->covSamples : 0.0;
                const double avgNative = st->covSamples > 0 ? st->sumNativeCovPct / st->covSamples : 0.0;
                const double avgFallback = st->covSamples > 0 ? st->sumFallbackCovPct / st->covSamples : 0.0;
                const double avgOd = st->covSamples > 0 ? st->sumOverdraw / st->covSamples : 0.0;
                const double missingPct = std::max(0.0, 100.0 - st->minValidCovPct);
                const qint64 postUpBytes = pdf->uploadBytesTotal() - st->postBaseUpBytesStart;
                const qint64 postUpCount = pdf->uploadCountTotal() - st->postBaseUpCountStart;
                const double totalCpuMs = userMs + sysMs;
                const double avgCpuPct = wallMs > 0.0 ? (100.0 * totalCpuMs / wallMs) : 0.0;
                const double uniqueReusePct = lt.uniqueDisplayed > 0
                                                  ? (100.0 * lt.uniqueReused2Plus / static_cast<double>(lt.uniqueDisplayed))
                                                  : 0.0;
                const double avgC2D = lt.completeToDisplaySamples > 0
                                          ? (lt.sumCompleteToDisplayMs / lt.completeToDisplaySamples)
                                          : 0.0;
                const double rqDen = rq.samples > 0 ? static_cast<double>(rq.samples) : 1.0;

                const double zP50 = percentile(st->zoomFrameMs, 0.50);
                const double zP95 = percentile(st->zoomFrameMs, 0.95);
                const double zP99 = percentile(st->zoomFrameMs, 0.99);
                const double zMax = percentile(st->zoomFrameMs, 1.00);
                const double pP50 = percentile(st->panFrameMs, 0.50);
                const double pP95 = percentile(st->panFrameMs, 0.95);
                const double pP99 = percentile(st->panFrameMs, 0.99);
                const double pMax = percentile(st->panFrameMs, 1.00);
                const double zActualFps = st->zoomWallMs > 0.0 ? (1000.0 * st->zoomFrameMs.size() / st->zoomWallMs) : 0.0;
                const double pActualFps = st->panWallMs > 0.0 ? (1000.0 * st->panFrameMs.size() / st->panWallMs) : 0.0;

                const char *modeStr = soak120Mode ? "soak_120s"
                                      : (suspendTestMode ? "suspend_render_10s" : "center_anchored_pyramid");

                std::printf(
                    "{\n"
                    "  \"benchmark_version\": \"3.2\",\n"
                    "  \"mode\": \"%s\",\n"
                    "  \"git_commit\": \"%s\",\n"
                    "  \"rpm_release\": \"%s\",\n"
                    "  \"build_id\": \"%s\",\n"
                    "  \"backend\": \"%s\",\n"
                    "  \"gpu_device\": \"%s\",\n"
                    "  \"file\": \"%s\",\n"
                    "  \"window_visible\": %s,\n"
                    "  \"window_exposed\": %s,\n"
                    "  \"visibility_changes\": %d,\n"
                    "  \"interrupted\": %s,\n"
                    "  \"worker_count_max\": %d,\n"
                    "  \"worker_count_nav\": %d,\n"
                    "  \"tile_size\": %d,\n"
                    "  \"viewport_w\": %.0f,\n"
                    "  \"viewport_h\": %.0f,\n"
                    "  \"anchor_pt_x\": %.2f,\n"
                    "  \"anchor_pt_y\": %.2f,\n"
                    "  \"fit_zoom\": %.4f,\n"
                    "  \"max_anchor_drift_px\": %.4f,\n"
                    "  \"screen_hz\": %.1f,\n"
                    "  \"target_frame_ms\": %.2f,\n"
                    "  \"zoom_achieved_hz\": %.1f,\n"
                    "  \"zoom_actual_fps\": %.1f,\n"
                    "  \"zoom_frame_ms_p50\": %.2f,\n"
                    "  \"zoom_frame_ms_p95\": %.2f,\n"
                    "  \"zoom_frame_ms_p99\": %.2f,\n"
                    "  \"zoom_frame_ms_max\": %.2f,\n"
                    "  \"pan_achieved_hz\": %.1f,\n"
                    "  \"pan_actual_fps\": %.1f,\n"
                    "  \"pan_frame_ms_p50\": %.2f,\n"
                    "  \"pan_frame_ms_p95\": %.2f,\n"
                    "  \"pan_frame_ms_p99\": %.2f,\n"
                    "  \"pan_frame_ms_max\": %.2f,\n"
                    "  \"camera_ms_p50\": %.3f,\n"
                    "  \"sync_submit_ms_p50\": %.3f,\n"
                    "  \"first_visible_ms\": %.1f,\n"
                    "  \"base_ready_ms\": %.1f,\n"
                    "  \"final_settle_ms\": %.1f,\n"
                    "  \"min_valid_coverage_pct\": %.2f,\n"
                    "  \"avg_valid_coverage_pct\": %.2f,\n"
                    "  \"missing_content_pct\": %.2f,\n"
                    "  \"blank_frames\": %d,\n"
                    "  \"partial_frames\": %d,\n"
                    "  \"native_coverage_avg_pct\": %.2f,\n"
                    "  \"fallback_coverage_avg_pct\": %.2f,\n"
                    "  \"overdraw_avg\": %.3f,\n"
                    "  \"post_base_upload_mb\": %.2f,\n"
                    "  \"post_base_upload_count\": %lld,\n"
                    "  \"useful_cpu_ms\": %.1f,\n"
                    "  \"stale_cached_cpu_ms\": %.1f,\n"
                    "  \"wasted_cpu_ms\": %.1f,\n"
                    "  \"jobs_rendered\": %llu,\n"
                    "  \"jobs_stale_cached\": %llu,\n"
                    "  \"jobs_discarded\": %llu,\n"
                    "  \"skipped_stale_jobs\": %llu,\n"
                    "  \"jobs_dedup_pending\": %llu,\n"
                    "  \"jobs_dedup_inflight\": %llu,\n"
                    "  \"avg_cpu_util_pct_1core\": %.1f,\n"
                    "  \"total_wall_ms\": %.1f,\n"
                    "  \"total_cpu_user_ms\": %.1f,\n"
                    "  \"total_cpu_sys_ms\": %.1f,\n"
                    "  \"total_cpu_ms\": %.1f,\n"
                    "  \"tile_lifetime\": {\n"
                    "    \"unique_uploaded\": %llu,\n"
                    "    \"unique_displayed\": %llu,\n"
                    "    \"unique_never_displayed\": %llu,\n"
                    "    \"evicted_unused\": %llu,\n"
                    "    \"rendered_never_uploaded\": %llu,\n"
                    "    \"unique_reused_2plus\": %llu,\n"
                    "    \"unique_reuse_pct\": %.2f,\n"
                    "    \"stale_uploaded\": %llu,\n"
                    "    \"stale_displayed\": %llu,\n"
                    "    \"stale_reused_cross_level\": %llu,\n"
                    "    \"stale_never_displayed\": %llu,\n"
                    "    \"avg_complete_to_display_ms\": %.2f\n"
                    "  },\n"
                    "  \"resolution_quality\": {\n"
                    "    \"viewport_pct_100plus\": %.1f,\n"
                    "    \"viewport_pct_75_100\": %.1f,\n"
                    "    \"viewport_pct_50_75\": %.1f,\n"
                    "    \"viewport_pct_25_50\": %.1f,\n"
                    "    \"viewport_pct_below25\": %.1f,\n"
                    "    \"focal_pct_100plus\": %.1f,\n"
                    "    \"focal_pct_75_100\": %.1f,\n"
                    "    \"focal_pct_50_75\": %.1f,\n"
                    "    \"focal_pct_25_50\": %.1f,\n"
                    "    \"focal_pct_below25\": %.1f,\n"
                    "    \"focal_regressions\": %llu,\n"
                    "    \"focal_true_regressions\": %llu,\n"
                    "    \"focal_natural_zoom_drops\": %llu\n"
                    "  },\n"
                    "  \"tile_audit\": {\n"
                    "    \"rendered_total_count\": %llu,\n"
                    "    \"rendered_total_cpu_ms\": %.1f,\n"
                    "    \"fetched_count\": %llu,\n"
                    "    \"fetched_cpu_ms\": %.1f,\n"
                    "    \"never_fetched_cached_count\": %llu,\n"
                    "    \"never_fetched_cached_cpu_ms\": %.1f,\n"
                    "    \"never_fetched_evicted_count\": %llu,\n"
                    "    \"never_fetched_evicted_cpu_ms\": %.1f\n"
                    "  },\n"
                    "  \"trajectory\": {\n"
                    "    \"zoom_wall_ms\": %.1f,\n"
                    "    \"zoom_frames\": %zu,\n"
                    "    \"zoom_steps\": %d,\n"
                    "    \"zoom_start\": %.4f,\n"
                    "    \"zoom_end\": %.4f,\n"
                    "    \"zoom_min\": %.4f,\n"
                    "    \"zoom_max\": %.4f,\n"
                    "    \"pan_wall_ms\": %.1f,\n"
                    "    \"pan_frames\": %zu,\n"
                    "    \"pan_steps\": %d,\n"
                    "    \"max_fallback_lookups\": %llu,\n"
                    "    \"spikes_over_50ms_total\": %llu\n"
                    "  },\n"
                    "  \"memory_breakdown\": {\n"
                    "    \"mupdf_store_budget_mb\": %.1f,\n"
                    "    \"cpu_tile_cache_mb\": %.2f,\n"
                    "    \"cpu_tile_budget_mb\": %.1f,\n"
                    "    \"gpu_base_mb\": %.2f,\n"
                    "    \"gpu_tiles_mb\": %.2f,\n"
                    "    \"gpu_budget_mb\": %d,\n"
                    "    \"gpu_tiles\": %llu,\n"
                    "    \"evictions\": %llu,\n"
                    "    \"dlist_cache_count\": %d,\n"
                    "    \"stext_cache_count\": %d,\n"
                    "    \"rss_mb\": %.1f\n"
                    "  },\n"
                    "  \"pass_zero_blank\": %s,\n"
                    "  \"sharp_final\": %s\n"
                    "}\n",
                    modeStr,
                    FOLVO_GIT_COMMIT, FOLVO_RPM_RELEASE, FOLVO_BUILD_ID,
                    api.toUtf8().constData(),
                    pdf->gpuDevice().toUtf8().constData(),
                    startupFile.toUtf8().constData(),
                    win->isVisible() ? "true" : "false",
                    win->isExposed() ? "true" : "false",
                    st->visibilityChanges,
                    st->interruptedByUnexpose ? "true" : "false",
                    wMax, wNav, pdf->tileSize(),
                    pdf->width(), pdf->height(),
                    st->anchorPtX, st->anchorPtY, st->fitZoom, st->maxAnchorDriftPx,
                    screenHz, 1000.0 / screenHz,
                    zP50 > 0.0 ? 1000.0 / zP50 : 0.0, zActualFps, zP50, zP95, zP99, zMax,
                    pP50 > 0.0 ? 1000.0 / pP50 : 0.0, pActualFps, pP50, pP95, pP99, pMax,
                    percentile(st->cameraMs, 0.50), percentile(st->syncMs, 0.50),
                    st->firstVisibleMs, st->baseReadyMs, st->finalSettleMs,
                    st->minValidCovPct, avgValid, missingPct,
                    st->blankFrames, st->partialFrames,
                    avgNative, avgFallback, avgOd,
                    postUpBytes / (1024.0 * 1024.0), static_cast<long long>(postUpCount),
                    pc.useful_cpu_us / 1000.0,
                    pc.stale_cached_cpu_us / 1000.0,
                    pc.wasted_cpu_us / 1000.0,
                    static_cast<unsigned long long>(pc.jobs_rendered),
                    static_cast<unsigned long long>(pc.jobs_stale_cached),
                    static_cast<unsigned long long>(pc.jobs_discarded),
                    static_cast<unsigned long long>(pc.jobs_skipped_stale),
                    static_cast<unsigned long long>(pc.jobs_dedup_pending),
                    static_cast<unsigned long long>(pc.jobs_dedup_inflight),
                    avgCpuPct, wallMs, userMs, sysMs, totalCpuMs,
                    static_cast<unsigned long long>(lt.uniqueUploaded),
                    static_cast<unsigned long long>(lt.uniqueDisplayed),
                    static_cast<unsigned long long>(lt.uniqueNeverDisplayed),
                    static_cast<unsigned long long>(lt.evictedUnused),
                    static_cast<unsigned long long>(
                        (pc.jobs_rendered + pc.jobs_stale_cached > lt.uniqueUploaded)
                            ? (pc.jobs_rendered + pc.jobs_stale_cached - lt.uniqueUploaded)
                            : 0ULL),
                    static_cast<unsigned long long>(lt.uniqueReused2Plus),
                    uniqueReusePct,
                    static_cast<unsigned long long>(lt.staleUploaded),
                    static_cast<unsigned long long>(lt.staleDisplayed),
                    static_cast<unsigned long long>(lt.staleReusedCrossLevel),
                    static_cast<unsigned long long>(lt.staleNeverDisplayed),
                    avgC2D,
                    100.0 * rq.vp100Plus / rqDen, 100.0 * rq.vp75_100 / rqDen,
                    100.0 * rq.vp50_75 / rqDen, 100.0 * rq.vp25_50 / rqDen,
                    100.0 * rq.vpBelow25 / rqDen,
                    100.0 * rq.focal100Plus / rqDen, 100.0 * rq.focal75_100 / rqDen,
                    100.0 * rq.focal50_75 / rqDen, 100.0 * rq.focal25_50 / rqDen,
                    100.0 * rq.focalBelow25 / rqDen,
                    static_cast<unsigned long long>(rq.focalRegressions),
                    static_cast<unsigned long long>(rq.focalTrueRegressions),
                    static_cast<unsigned long long>(rq.focalNaturalZoomDrops),
                    static_cast<unsigned long long>(ta.rendered_total_count),
                    ta.rendered_total_cpu_us / 1000.0,
                    static_cast<unsigned long long>(ta.fetched_count),
                    ta.fetched_cpu_us / 1000.0,
                    static_cast<unsigned long long>(ta.never_fetched_cached_count),
                    ta.never_fetched_cached_cpu_us / 1000.0,
                    static_cast<unsigned long long>(ta.never_fetched_evicted_count),
                    ta.never_fetched_evicted_cpu_us / 1000.0,
                    st->zoomWallMs, st->zoomFrameMs.size(), st->zoomSteps,
                    st->zoomStart, st->zoomEnd,
                    st->zoomMin < 1e8 ? st->zoomMin : 0.0, st->zoomMax,
                    st->panWallMs, st->panFrameMs.size(), st->panSteps,
                    static_cast<unsigned long long>(st->maxFallbackLookups),
                    static_cast<unsigned long long>(st->totalSpikes50),
                    pdf->mupdfStoreBudgetBytes() / (1024.0 * 1024.0),
                    ps.tile_cache_bytes / (1024.0 * 1024.0),
                    ps.tile_cache_budget / (1024.0 * 1024.0),
                    pdf->baseUsedBytes() / (1024.0 * 1024.0),
                    pdf->gpuUsedBytes() / (1024.0 * 1024.0),
                    pdf->gpuBudgetMB(),
                    static_cast<unsigned long long>(pdf->gpuTileCount()),
                    static_cast<unsigned long long>(pdf->evictionsTotal()),
                    ps.dlist_cache_count, ps.stext_cache_count,
                    ps.rss_bytes / (1024.0 * 1024.0),
                    (st->blankFrames == 0 && st->partialFrames == 0 && st->minValidCovPct >= 99.99) ? "true" : "false",
                    pdf->isCurrentViewSharp() ? "true" : "false");
                for (const auto &sp : st->spikes50) {
                    std::fprintf(stderr,
                                 "SPIKE>50ms phase=%s dt=%.2fms update=%.2fms cam=%.3fms zoom=%.3f L%d fb_lookups=%llu uploads=%llu q=%d act=%d exp=%d vis=%d\n",
                                 sp.phase, sp.dtMs, sp.updateMs, sp.cameraMs, sp.zoom, sp.pyrLevel,
                                 static_cast<unsigned long long>(sp.fbLookups),
                                 static_cast<unsigned long long>(sp.uploads),
                                 sp.queueDepth, sp.active ? 1 : 0, sp.exposed ? 1 : 0, sp.visible ? 1 : 0);
                }
                std::fflush(stdout);
                QCoreApplication::exit(0);
            };

            const std::vector<double> zoomStops = {
                -1.0, 1.0, 2.0, 4.0, 8.0, 16.0, 32.0, 16.0, 8.0, 4.0, 2.0, 1.0, -1.0
            };
            const std::vector<std::pair<double, const char *>> shotStops = {
                {1.0, "shot_100.png"}, {4.0, "shot_400.png"}, {16.0, "shot_1600.png"}, {32.0, "shot_3200.png"}
            };

            auto advanceStep = [st, pdf, driver, printReport, maybeSaveShot, suspendTestMode, soak120Mode, zoomStops, shotStops]() {
                const double elapsed = st->phaseTimer.nsecsElapsed() / 1e6;

                if (st->phase == BenchState::WaitBase) {
                    if (st->firstVisibleMs < 0.0 && pdf->isAnyContentVisible()) {
                        st->firstVisibleMs = elapsed;
                    }
                    if (pdf->hasDocument() && (pdf->isBaseReady() || elapsed > 15000.0)) {
                        st->baseReadyMs = elapsed;
                        if (st->firstVisibleMs < 0.0) st->firstVisibleMs = elapsed;
                        pdf->getPageCenterPt(0, &st->anchorPtX, &st->anchorPtY);
                        pdf->fitPage();
                        st->fitZoom = pdf->zoom();
                        pdf->setZoomAnchoredToPagePoint(0, static_cast<float>(st->fitZoom),
                                                        st->anchorPtX, st->anchorPtY);
                        pdf->resetResQualityStats();
                        st->postBaseUpBytesStart = pdf->uploadBytesTotal();
                        st->postBaseUpCountStart = pdf->uploadCountTotal();
                        maybeSaveShot(QStringLiteral("shot_fit.png"));
                        if (suspendTestMode) pdf->setHighResSuspended(true);
                        st->phase = BenchState::RunSeq;
                        st->step = 0;
                        st->phaseTimer.restart();
                        st->frameTimer.restart();
                        st->zoomStart = st->fitZoom;
                    } else {
                        pdf->update();
                    }
                } else if (st->phase == BenchState::RunSeq) {
                    const double totalDur = soak120Mode ? 120000.0 : (suspendTestMode ? 10000.0 : 8000.0);
                    const double t = std::clamp(elapsed / totalDur, 0.0, 1.0);
                    float targetZ = static_cast<float>(st->fitZoom);
                    st->zoomSteps++;
                    if (soak120Mode) {
                        const int sec = static_cast<int>(elapsed / 1000.0);
                        if (sec % 10 == 0 && sec != st->lastSoakSampleSec) {
                            st->lastSoakSampleSec = sec;
                            fv_perf_stats ps{};
                            pdf->getDocStats(&ps);
                            std::fprintf(stderr, "SOAK t=%3ds | rss=%.1fMB | gpu_tiles=%.1fMB (%llu) | gpu_base=%.1fMB | cpu_cache=%.1fMB | evict=%llu\n",
                                         sec, ps.rss_bytes / (1024.0 * 1024.0),
                                         pdf->gpuUsedBytes() / (1024.0 * 1024.0),
                                         static_cast<unsigned long long>(pdf->gpuTileCount()),
                                         pdf->baseUsedBytes() / (1024.0 * 1024.0),
                                         ps.tile_cache_bytes / (1024.0 * 1024.0),
                                         static_cast<unsigned long long>(pdf->evictionsTotal()));
                        }
                        targetZ = static_cast<float>(1.0 + 7.0 * (0.5 + 0.5 * std::sin(t * 6.28318 * 8.0)));
                        pdf->setZoomAnchoredToPagePoint(0, targetZ, st->anchorPtX, st->anchorPtY);
                        double mx = 0.0, my = 0.0;
                        pdf->getScrollBounds(&mx, &my);
                        pdf->scrollToAbs(mx * (0.5 + 0.5 * std::cos(t * 6.28318 * 12.0)),
                                         my * (0.5 + 0.5 * std::sin(t * 6.28318 * 9.0)));
                    } else if (suspendTestMode) {
                        if (t < 0.35) {
                            targetZ = static_cast<float>(1.0 * std::pow(32.0, t / 0.35));
                            pdf->setZoomAnchoredToPagePoint(0, targetZ, st->anchorPtX, st->anchorPtY);
                        } else if (t < 0.65) {
                            targetZ = static_cast<float>(32.0 * std::pow(1.0 / 32.0, (t - 0.35) / 0.30));
                            pdf->setZoomAnchoredToPagePoint(0, targetZ, st->anchorPtX, st->anchorPtY);
                        } else {
                            targetZ = static_cast<float>(2.0 + 10.0 * (0.5 + 0.5 * std::sin((t - 0.65) * 28.0)));
                            pdf->setZoomAnchoredToPagePoint(0, targetZ, st->anchorPtX, st->anchorPtY);
                            double mx = 0.0, my = 0.0;
                            pdf->getScrollBounds(&mx, &my);
                            pdf->scrollToAbs(mx * (0.5 + 0.5 * std::cos(t * 25.0)),
                                             my * (0.5 + 0.5 * std::sin(t * 19.0)));
                        }
                    } else {
                        const double pos = t * static_cast<double>(zoomStops.size() - 1);
                        const size_t i0 = std::min(zoomStops.size() - 2, static_cast<size_t>(pos));
                        const double frac = pos - static_cast<double>(i0);
                        const double z0 = (zoomStops[i0] < 0.0) ? st->fitZoom : zoomStops[i0];
                        const double z1 = (zoomStops[i0 + 1] < 0.0) ? st->fitZoom : zoomStops[i0 + 1];
                        targetZ = static_cast<float>(z0 * std::pow(z1 / z0, frac));
                        pdf->setZoomAnchoredToPagePoint(0, targetZ, st->anchorPtX, st->anchorPtY);
                        const double drift = pdf->measureAnchorDriftPx(0, st->anchorPtX, st->anchorPtY);
                        if (drift > st->maxAnchorDriftPx) st->maxAnchorDriftPx = drift;

                        if (st->nextShotIdx < static_cast<int>(shotStops.size()) && t <= 0.55) {
                            const double want = shotStops[st->nextShotIdx].first;
                            if (targetZ >= want * 0.96) {
                                maybeSaveShot(QString::fromLatin1(shotStops[st->nextShotIdx].second));
                                st->nextShotIdx++;
                            }
                        }
                    }
                    st->zoomEnd = targetZ;
                    if (targetZ < st->zoomMin) st->zoomMin = targetZ;
                    if (targetZ > st->zoomMax) st->zoomMax = targetZ;

                    if (elapsed >= totalDur) {
                        st->zoomWallMs = elapsed;
                        st->phase = BenchState::HighMagPan;
                        st->step = 0;
                        st->phaseTimer.restart();
                        pdf->setZoomAnchoredToPagePoint(0, 4.0f, st->anchorPtX, st->anchorPtY);
                    }
                } else if (st->phase == BenchState::HighMagPan) {
                    const double panDur = 2500.0;
                    const double t = std::clamp(elapsed / panDur, 0.0, 1.0);
                    st->panSteps++;
                    double mx = 0.0, my = 0.0;
                    pdf->getScrollBounds(&mx, &my);
                    const double cx = mx * 0.5;
                    const double cy = my * 0.5;
                    const double rx = mx * 0.38;
                    const double ry = my * 0.38;
                    pdf->scrollToAbs(cx + rx * std::cos(t * 6.28318 * 1.5),
                                     cy + ry * std::sin(t * 6.28318 * 2.0));
                    if (st->step == 10) maybeSaveShot(QStringLiteral("shot_pan_400.png"));
                    st->step++;
                    if (elapsed >= panDur) {
                        st->panWallMs = elapsed;
                        st->phase = BenchState::FinalSettle;
                        st->phaseTimer.restart();
                        if (suspendTestMode) pdf->setHighResSuspended(false);
                        pdf->setZoomAnchoredToPagePoint(0, 1.0f, st->anchorPtX, st->anchorPtY);
                        pdf->forceZoomSettleNow();
                    }
                } else if (st->phase == BenchState::FinalSettle) {
                    if (pdf->isCurrentViewSharp() || elapsed > 12000.0) {
                        st->finalSettleMs = elapsed;
                        st->phase = BenchState::Done;
                        driver->stop();
                        printReport();
                    } else {
                        pdf->update();
                    }
                }
            };

            QObject::connect(win, &QQuickWindow::frameSwapped, pdf, [st, win, pdf, advanceStep]() {
                if (win->isExposed()) st->everExposed = true;
                const double dt = st->frameTimer.nsecsElapsed() / 1e6;
                st->frameTimer.restart();
                if (st->phase == BenchState::RunSeq || st->phase == BenchState::HighMagPan) {
                    const double vc = pdf->validCoveragePct();
                    const double nc = pdf->nativeCoveragePct();
                    const double fc = pdf->fallbackCoveragePct();
                    if (vc < st->minValidCovPct) st->minValidCovPct = vc;
                    st->sumValidCovPct += vc;
                    st->sumNativeCovPct += nc;
                    st->sumFallbackCovPct += fc;
                    st->sumOverdraw += pdf->lastOverdrawRatio();
                    st->covSamples++;
                    if (vc < 1.0) st->blankFrames++;
                    else if (vc < 99.99) st->partialFrames++;

                    const uint64_t fbLookups = pdf->lastFallbackLookups();
                    if (fbLookups > st->maxFallbackLookups) st->maxFallbackLookups = fbLookups;
                    if (dt > 50.0) {
                        st->totalSpikes50++;
                        if (st->spikes50.size() < 25) {
                            st->spikes50.push_back(BenchState::FrameSpike{
                                st->phase == BenchState::RunSeq ? "zoom" : "pan",
                                dt, pdf->lastFrameUpdateMs(), pdf->lastCameraMs(),
                                pdf->zoom(), pdf->activePyramidLevel(),
                                fbLookups, pdf->lastFrameUploads(), pdf->pendingQueueDepth(),
                                win->isActive(), win->isExposed(), win->isVisible()
                            });
                        }
                    }

                    st->cameraMs.push_back(pdf->lastCameraMs());
                    st->syncMs.push_back(pdf->lastFrameMs());
                    if (st->phase == BenchState::RunSeq) st->zoomFrameMs.push_back(dt);
                    else st->panFrameMs.push_back(dt);
                    advanceStep();
                }
            });

            QObject::connect(driver, &QTimer::timeout, win, [st, advanceStep]() {
                if (st->phase == BenchState::WaitBase || st->phase == BenchState::FinalSettle) {
                    advanceStep();
                }
            });
            driver->start();
        },
        Qt::QueuedConnection);

    engine.load(url);
    return app.exec();
}
