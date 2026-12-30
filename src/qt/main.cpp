#include "PdfViewItem.h"

#include <QDir>
#include <QElapsedTimer>
#include <QGuiApplication>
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
        } else if (a == QStringLiteral("--rhi") && i + 1 < argc) {
            rhiArg = QString::fromLocal8Bit(argv[++i]).toLower();
        } else if (a == QStringLiteral("--gpu-budget-mb") && i + 1 < argc) {
            gpuBudgetMB = QString::fromLocal8Bit(argv[++i]).toInt();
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
            if ((!benchMode && !suspendTestMode) || !obj) return;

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

                qint64 postBaseUpBytesStart = 0;
                qint64 postBaseUpCountStart = 0;

                std::vector<double> zoomFrameMs;
                std::vector<double> panFrameMs;
                std::vector<double> cameraMs;
                std::vector<double> syncMs;
            };

            auto st = std::make_shared<BenchState>();
            getrusage(RUSAGE_SELF, &st->ruStart);
            st->totalTimer.start();
            st->phaseTimer.start();
            st->frameTimer.start();

            const double screenHz = (win->screen() && win->screen()->refreshRate() > 1.0)
                                        ? win->screen()->refreshRate()
                                        : 60.0;

            auto *driver = new QTimer(win);
            driver->setInterval(8);

            auto maybeSaveShot = [win, screenshotDir](const QString &name) {
                if (screenshotDir.isEmpty()) return;
                const QImage img = win->grabWindow();
                if (!img.isNull()) {
                    img.save(QDir(screenshotDir).filePath(name));
                }
            };

            auto printReport = [st, win, pdf, startupFile, screenHz, suspendTestMode]() {
                struct rusage ruEnd{};
                getrusage(RUSAGE_SELF, &ruEnd);
                const double wallMs = st->totalTimer.nsecsElapsed() / 1e6;
                const double userMs = rusageToMs(ruEnd.ru_utime) - rusageToMs(st->ruStart.ru_utime);
                const double sysMs  = rusageToMs(ruEnd.ru_stime) - rusageToMs(st->ruStart.ru_stime);

                fv_render_perf_counters pc{};
                pdf->getPerfCounters(&pc);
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
                const uint64_t totalJobs = pc.jobs_rendered + pc.jobs_stale_cached + pc.jobs_discarded;
                const uint64_t reuseHits = pdf->cacheHitsTotal();
                const double tileReusePct = (reuseHits + totalJobs) > 0
                                                ? (100.0 * reuseHits / static_cast<double>(reuseHits + totalJobs))
                                                : 0.0;

                const double zP50 = percentile(st->zoomFrameMs, 0.50);
                const double zP95 = percentile(st->zoomFrameMs, 0.95);
                const double zP99 = percentile(st->zoomFrameMs, 0.99);
                const double zMax = percentile(st->zoomFrameMs, 1.00);
                const double pP50 = percentile(st->panFrameMs, 0.50);
                const double pP95 = percentile(st->panFrameMs, 0.95);
                const double pP99 = percentile(st->panFrameMs, 0.99);
                const double pMax = percentile(st->panFrameMs, 1.00);

                std::printf(
                    "{\n"
                    "  \"benchmark_version\": \"3.1\",\n"
                    "  \"mode\": \"%s\",\n"
                    "  \"git_commit\": \"%s\",\n"
                    "  \"rpm_release\": \"%s\",\n"
                    "  \"build_id\": \"%s\",\n"
                    "  \"backend\": \"%s\",\n"
                    "  \"gpu_device\": \"%s\",\n"
                    "  \"file\": \"%s\",\n"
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
                    "  \"zoom_frame_ms_p50\": %.2f,\n"
                    "  \"zoom_frame_ms_p95\": %.2f,\n"
                    "  \"zoom_frame_ms_p99\": %.2f,\n"
                    "  \"zoom_frame_ms_max\": %.2f,\n"
                    "  \"pan_achieved_hz\": %.1f,\n"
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
                    "  \"gpu_base_mb\": %.2f,\n"
                    "  \"gpu_tiles_mb\": %.2f,\n"
                    "  \"gpu_budget_mb\": %d,\n"
                    "  \"gpu_tiles\": %llu,\n"
                    "  \"evictions\": %llu,\n"
                    "  \"useful_cpu_ms\": %.1f,\n"
                    "  \"stale_cached_cpu_ms\": %.1f,\n"
                    "  \"wasted_cpu_ms\": %.1f,\n"
                    "  \"jobs_rendered\": %llu,\n"
                    "  \"jobs_stale_cached\": %llu,\n"
                    "  \"jobs_discarded\": %llu,\n"
                    "  \"skipped_stale_jobs\": %llu,\n"
                    "  \"jobs_dedup_pending\": %llu,\n"
                    "  \"jobs_dedup_inflight\": %llu,\n"
                    "  \"tile_reuse_pct\": %.2f,\n"
                    "  \"avg_cpu_util_pct_1core\": %.1f,\n"
                    "  \"total_wall_ms\": %.1f,\n"
                    "  \"total_cpu_user_ms\": %.1f,\n"
                    "  \"total_cpu_sys_ms\": %.1f,\n"
                    "  \"total_cpu_ms\": %.1f,\n"
                    "  \"rss_mb\": %.1f,\n"
                    "  \"pass_zero_blank\": %s,\n"
                    "  \"sharp_final\": %s\n"
                    "}\n",
                    suspendTestMode ? "suspend_render_10s" : "center_anchored_pyramid",
                    FOLVO_GIT_COMMIT, FOLVO_RPM_RELEASE, FOLVO_BUILD_ID,
                    api.toUtf8().constData(),
                    pdf->gpuDevice().toUtf8().constData(),
                    startupFile.toUtf8().constData(),
                    wMax, wNav, pdf->tileSize(),
                    pdf->width(), pdf->height(),
                    st->anchorPtX, st->anchorPtY, st->fitZoom, st->maxAnchorDriftPx,
                    screenHz, 1000.0 / screenHz,
                    zP50 > 0.0 ? 1000.0 / zP50 : 0.0, zP50, zP95, zP99, zMax,
                    pP50 > 0.0 ? 1000.0 / pP50 : 0.0, pP50, pP95, pP99, pMax,
                    percentile(st->cameraMs, 0.50), percentile(st->syncMs, 0.50),
                    st->firstVisibleMs, st->baseReadyMs, st->finalSettleMs,
                    st->minValidCovPct, avgValid, missingPct,
                    st->blankFrames, st->partialFrames,
                    avgNative, avgFallback, avgOd,
                    postUpBytes / (1024.0 * 1024.0), static_cast<long long>(postUpCount),
                    pdf->baseUsedBytes() / (1024.0 * 1024.0),
                    pdf->gpuUsedBytes() / (1024.0 * 1024.0),
                    pdf->gpuBudgetMB(),
                    static_cast<unsigned long long>(pdf->gpuTileCount()),
                    static_cast<unsigned long long>(pdf->evictionsTotal()),
                    pc.useful_cpu_us / 1000.0,
                    pc.stale_cached_cpu_us / 1000.0,
                    pc.wasted_cpu_us / 1000.0,
                    static_cast<unsigned long long>(pc.jobs_rendered),
                    static_cast<unsigned long long>(pc.jobs_stale_cached),
                    static_cast<unsigned long long>(pc.jobs_discarded),
                    static_cast<unsigned long long>(pc.jobs_skipped_stale),
                    static_cast<unsigned long long>(pc.jobs_dedup_pending),
                    static_cast<unsigned long long>(pc.jobs_dedup_inflight),
                    tileReusePct, avgCpuPct,
                    wallMs, userMs, sysMs, totalCpuMs,
                    ps.rss_bytes / (1024.0 * 1024.0),
                    (st->blankFrames == 0 && st->partialFrames == 0 && st->minValidCovPct >= 99.99) ? "true" : "false",
                    pdf->isCurrentViewSharp() ? "true" : "false");
                std::fflush(stdout);
                QCoreApplication::exit(0);
            };

            /* Center-anchored zoom stops: Fit -> 100 -> 200 -> 400 -> 800 -> 1600 -> 3200 -> back to Fit */
            const std::vector<double> zoomStops = {
                -1.0, 1.0, 2.0, 4.0, 8.0, 16.0, 32.0, 16.0, 8.0, 4.0, 2.0, 1.0, -1.0
            };
            const std::vector<std::pair<double, const char *>> shotStops = {
                {1.0, "shot_100.png"}, {4.0, "shot_400.png"}, {16.0, "shot_1600.png"}, {32.0, "shot_3200.png"}
            };

            auto advanceStep = [st, pdf, driver, printReport, maybeSaveShot, suspendTestMode, zoomStops, shotStops]() {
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
                        st->postBaseUpBytesStart = pdf->uploadBytesTotal();
                        st->postBaseUpCountStart = pdf->uploadCountTotal();
                        maybeSaveShot(QStringLiteral("shot_fit.png"));
                        if (suspendTestMode) pdf->setHighResSuspended(true);
                        st->phase = BenchState::RunSeq;
                        st->step = 0;
                        st->phaseTimer.restart();
                    } else {
                        pdf->update();
                    }
                } else if (st->phase == BenchState::RunSeq) {
                    const double totalDur = suspendTestMode ? 10000.0 : 8000.0;
                    const double t = std::clamp(elapsed / totalDur, 0.0, 1.0);
                    float targetZ = static_cast<float>(st->fitZoom);
                    if (suspendTestMode) {
                        /* 10s suspended-render stress: 100%->3200%, zoom out, reversals, aggressive diagonal pan */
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
                        /* Smooth center-anchored interpolation across exact stops */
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

                    if (elapsed >= totalDur) {
                        st->phase = BenchState::HighMagPan;
                        st->step = 0;
                        st->phaseTimer.restart();
                        pdf->setZoomAnchoredToPagePoint(0, 4.0f, st->anchorPtX, st->anchorPtY);
                    }
                } else if (st->phase == BenchState::HighMagPan) {
                    const double panDur = 2500.0;
                    const double t = std::clamp(elapsed / panDur, 0.0, 1.0);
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

            QObject::connect(win, &QQuickWindow::frameSwapped, pdf, [st, pdf, advanceStep]() {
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
