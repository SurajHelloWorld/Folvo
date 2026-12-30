#include "PdfViewItem.h"

#include <QElapsedTimer>
#include <QGuiApplication>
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

struct PhaseMetrics {
    explicit PhaseMetrics(const char *n) : name(n) {}
    const char *name = "";
    double wallMs = 0.0;
    double userMs = 0.0;
    double sysMs = 0.0;
    qint64 uploadBytes = 0;
    qint64 uploadCount = 0;
    double sharpCovSum = 0.0;
    double sharpCovMin = 100.0;
    int sharpCovSamples = 0;
    double overdrawMax = 0.0;
    std::vector<double> frameMs;
    std::vector<double> cameraMs;
    std::vector<double> syncSubmitMs;

    void recordFrame(double dtMs, double camMs, double syncMs, double sharpCov, double od) {
        frameMs.push_back(dtMs);
        cameraMs.push_back(camMs);
        syncSubmitMs.push_back(syncMs);
        sharpCovSum += sharpCov;
        if (sharpCov < sharpCovMin) sharpCovMin = sharpCov;
        sharpCovSamples++;
        if (od > overdrawMax) overdrawMax = od;
    }

    void printJson(bool trailingComma) const {
        const double totalCpuMs = userMs + sysMs;
        const double cpuPct = wallMs > 0.0 ? (100.0 * totalCpuMs / wallMs) : 0.0;
        const double p50 = percentile(frameMs, 0.50);
        const double p95 = percentile(frameMs, 0.95);
        const double p99 = percentile(frameMs, 0.99);
        const double mx  = percentile(frameMs, 1.00);
        const double hz  = p50 > 0.0 ? (1000.0 / p50) : 0.0;
        const double covAvg = sharpCovSamples > 0 ? (sharpCovSum / sharpCovSamples) : 0.0;
        const double covMin = sharpCovSamples > 0 ? sharpCovMin : 0.0;
        std::printf(
            "    \"%s\": {\n"
            "      \"wall_ms\": %.1f,\n"
            "      \"frames\": %zu,\n"
            "      \"achieved_hz\": %.1f,\n"
            "      \"frame_ms_p50\": %.2f,\n"
            "      \"frame_ms_p95\": %.2f,\n"
            "      \"frame_ms_p99\": %.2f,\n"
            "      \"frame_ms_max\": %.2f,\n"
            "      \"camera_ms_p50\": %.3f,\n"
            "      \"sync_submit_ms_p50\": %.3f,\n"
            "      \"upload_mb\": %.2f,\n"
            "      \"upload_count\": %lld,\n"
            "      \"sharp_coverage_avg_pct\": %.1f,\n"
            "      \"sharp_coverage_min_pct\": %.1f,\n"
            "      \"overdraw_max\": %.3f,\n"
            "      \"cpu_user_ms\": %.1f,\n"
            "      \"cpu_sys_ms\": %.1f,\n"
            "      \"cpu_total_ms\": %.1f,\n"
            "      \"cpu_util_pct_1core\": %.1f\n"
            "    }%s\n",
            name, wallMs, frameMs.size(), hz, p50, p95, p99, mx,
            percentile(cameraMs, 0.50), percentile(syncSubmitMs, 0.50),
            uploadBytes / (1024.0 * 1024.0),
            static_cast<long long>(uploadCount),
            covAvg, covMin, overdrawMax,
            userMs, sysMs, totalCpuMs, cpuPct,
            trailingComma ? "," : "");
    }
};

int main(int argc, char *argv[]) {
    /* Parse RHI backend before QGuiApplication initializes the scene graph */
    QString rhiArg = qEnvironmentVariable("FOLVO_RHI_BACKEND", "auto").toLower();
    QString startupFile;
    bool startupPerf = false;
    bool benchMode = false;
    int gpuBudgetMB = -1;

    for (int i = 1; i < argc; ++i) {
        const QString a = QString::fromLocal8Bit(argv[i]);
        if (a == QStringLiteral("--perf")) {
            startupPerf = true;
        } else if (a == QStringLiteral("--bench")) {
            benchMode = true;
            startupPerf = true;
        } else if (a == QStringLiteral("--rhi") && i + 1 < argc) {
            rhiArg = QString::fromLocal8Bit(argv[++i]).toLower();
        } else if (a == QStringLiteral("--gpu-budget-mb") && i + 1 < argc) {
            gpuBudgetMB = QString::fromLocal8Bit(argv[++i]).toInt();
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
            if (!benchMode || !obj) return;

            auto *win = qobject_cast<QQuickWindow *>(obj);
            auto *pdf = obj->findChild<PdfViewItem *>();
            if (!win || !pdf) {
                std::fprintf(stderr, "BENCH ERROR: could not locate QQuickWindow or PdfViewItem\n");
                QCoreApplication::exit(2);
                return;
            }
            if (gpuBudgetMB > 0) pdf->setGpuBudgetMB(gpuBudgetMB);

            /* Benchmark v2.0: >= 10 seconds continuous VSync-paced navigation */
            struct BenchState {
                enum Phase {
                    WaitInit,
                    Zoom100To800,
                    Zoom800To100,
                    RapidDirChanges,
                    PanUncachedSetup,
                    PanUncached,
                    CombinedZoomPan,
                    RandomNav,
                    FinalSettle,
                    Done
                } phase = WaitInit;

                QElapsedTimer totalTimer;
                QElapsedTimer phaseTimer;
                QElapsedTimer frameTimer;
                struct rusage ruTotalStart{};
                struct rusage ruPhaseStart{};

                double firstVisibleMs = -1.0;
                double initialSharpMs = 0.0;
                double finalSettleMs = 0.0;
                double interactLatencyMs = 0.0;
                bool firstInteractRecorded = false;

                qint64 phaseUpBytesStart = 0;
                qint64 phaseUpCountStart = 0;
                qint64 totalUpBytes = 0;
                qint64 totalUpCount = 0;
                qint64 initUpBytes = 0;
                qint64 initUpCount = 0;
                double initOverdraw = 0.0;
                double finalOverdraw = 0.0;

                int step = 0;
                double panBaseMaxX = 0.0;
                double panBaseMaxY = 0.0;
                std::mt19937 rng{42};

                PhaseMetrics mZoomIn{"zoom_100_to_800"};
                PhaseMetrics mZoomOut{"zoom_800_to_100"};
                PhaseMetrics mRapid{"rapid_dir_changes"};
                PhaseMetrics mPanUncached{"pan_uncached"};
                PhaseMetrics mCombined{"combined_zoom_pan"};
                PhaseMetrics mRandom{"random_nav"};
                std::vector<double> allNavFrameMs;

                PhaseMetrics *activeMetrics() {
                    switch (phase) {
                        case Zoom100To800:    return &mZoomIn;
                        case Zoom800To100:    return &mZoomOut;
                        case RapidDirChanges: return &mRapid;
                        case PanUncached:     return &mPanUncached;
                        case CombinedZoomPan: return &mCombined;
                        case RandomNav:       return &mRandom;
                        default:              return nullptr;
                    }
                }

                void beginPhase(Phase next, PdfViewItem *p) {
                    phase = next;
                    step = 0;
                    phaseUpBytesStart = p->uploadBytesTotal();
                    phaseUpCountStart = p->uploadCountTotal();
                    getrusage(RUSAGE_SELF, &ruPhaseStart);
                    phaseTimer.restart();
                }

                void endPhase(PhaseMetrics &m, PdfViewItem *p) {
                    struct rusage ruNow{};
                    getrusage(RUSAGE_SELF, &ruNow);
                    m.wallMs = phaseTimer.nsecsElapsed() / 1e6;
                    m.userMs = rusageToMs(ruNow.ru_utime) - rusageToMs(ruPhaseStart.ru_utime);
                    m.sysMs  = rusageToMs(ruNow.ru_stime) - rusageToMs(ruPhaseStart.ru_stime);
                    m.uploadBytes = p->uploadBytesTotal() - phaseUpBytesStart;
                    m.uploadCount = p->uploadCountTotal() - phaseUpCountStart;
                }
            };

            auto st = std::make_shared<BenchState>();
            getrusage(RUSAGE_SELF, &st->ruTotalStart);
            getrusage(RUSAGE_SELF, &st->ruPhaseStart);
            st->totalTimer.start();
            st->phaseTimer.start();
            st->frameTimer.start();

            const double screenHz = (win->screen() && win->screen()->refreshRate() > 1.0)
                                        ? win->screen()->refreshRate()
                                        : 60.0;

            auto *driver = new QTimer(win);
            driver->setInterval(8);

            auto printReport = [st, win, pdf, startupFile, screenHz]() {
                struct rusage ruEnd{};
                getrusage(RUSAGE_SELF, &ruEnd);
                const double wallMs = st->totalTimer.nsecsElapsed() / 1e6;
                const double userMs = rusageToMs(ruEnd.ru_utime) - rusageToMs(st->ruTotalStart.ru_utime);
                const double sysMs  = rusageToMs(ruEnd.ru_stime) - rusageToMs(st->ruTotalStart.ru_stime);
                const double totalCpuMs = userMs + sysMs;
                const double totalNavMs = st->mZoomIn.wallMs + st->mZoomOut.wallMs +
                                          st->mRapid.wallMs + st->mPanUncached.wallMs +
                                          st->mCombined.wallMs + st->mRandom.wallMs;

                double peakCpuPct = 0.0;
                for (const auto *pm : {&st->mZoomIn, &st->mZoomOut, &st->mRapid,
                                       &st->mPanUncached, &st->mCombined, &st->mRandom}) {
                    if (pm->wallMs > 0.0) {
                        peakCpuPct = std::max(peakCpuPct, 100.0 * (pm->userMs + pm->sysMs) / pm->wallMs);
                    }
                }

                int wMax = 0, wNav = 0, wCur = 0;
                pdf->getWorkerCaps(&wMax, &wNav, &wCur);
                fv_perf_stats ps{};
                pdf->getDocStats(&ps);
                const QString api = apiToString(win->rendererInterface()
                                                    ? win->rendererInterface()->graphicsApi()
                                                    : QSGRendererInterface::Unknown);

                const double allP50 = percentile(st->allNavFrameMs, 0.50);
                const double allP95 = percentile(st->allNavFrameMs, 0.95);
                const double allP99 = percentile(st->allNavFrameMs, 0.99);
                const double allMax = percentile(st->allNavFrameMs, 1.00);
                const double navHz  = allP50 > 0.0 ? (1000.0 / allP50) : 0.0;

                std::printf(
                    "{\n"
                    "  \"benchmark_version\": \"2.0\",\n"
                    "  \"git_commit\": \"%s\",\n"
                    "  \"rpm_release\": \"%s\",\n"
                    "  \"build_id\": \"%s\",\n"
                    "  \"backend\": \"%s\",\n"
                    "  \"gpu_device\": \"%s\",\n"
                    "  \"file\": \"%s\",\n"
                    "  \"worker_count_max\": %d,\n"
                    "  \"worker_count_nav\": %d,\n"
                    "  \"tile_size\": %d,\n"
                    "  \"screen_hz\": %.1f,\n"
                    "  \"target_frame_ms\": %.2f,\n"
                    "  \"nav_achieved_hz\": %.1f,\n"
                    "  \"nav_frame_ms_p50\": %.2f,\n"
                    "  \"nav_frame_ms_p95\": %.2f,\n"
                    "  \"nav_frame_ms_p99\": %.2f,\n"
                    "  \"nav_frame_ms_max\": %.2f,\n"
                    "  \"total_nav_ms\": %.1f,\n"
                    "  \"total_wall_ms\": %.1f,\n"
                    "  \"total_cpu_user_ms\": %.1f,\n"
                    "  \"total_cpu_sys_ms\": %.1f,\n"
                    "  \"total_cpu_ms\": %.1f,\n"
                    "  \"peak_phase_cpu_pct_1core\": %.1f,\n"
                    "  \"first_visible_ms\": %.1f,\n"
                    "  \"initial_sharp_ms\": %.1f,\n"
                    "  \"interact_latency_ms\": %.2f,\n"
                    "  \"final_settle_ms\": %.1f,\n"
                    "  \"init_upload_mb\": %.2f,\n"
                    "  \"init_upload_count\": %lld,\n"
                    "  \"total_upload_mb\": %.2f,\n"
                    "  \"total_upload_count\": %lld,\n"
                    "  \"gpu_budget_mb\": %d,\n"
                    "  \"gpu_used_mb\": %.2f,\n"
                    "  \"gpu_tiles\": %llu,\n"
                    "  \"evictions\": %llu,\n"
                    "  \"overdraw_init\": %.3f,\n"
                    "  \"overdraw_final\": %.3f,\n"
                    "  \"rss_mb\": %.1f,\n"
                    "  \"sharp_final\": %s,\n"
                    "  \"wayland_presentation_feedback\": \"unavailable (Qt 6.4 QQuickWindow does not expose wp_presentation handle; reporting frameSwapped)\",\n"
                    "  \"gpu_util\": \"unavailable (no hardware GPU perf counters in sandbox)\",\n"
                    "  \"phases\": {\n",
                    FOLVO_GIT_COMMIT, FOLVO_RPM_RELEASE, FOLVO_BUILD_ID,
                    api.toUtf8().constData(),
                    pdf->gpuDevice().toUtf8().constData(),
                    startupFile.toUtf8().constData(),
                    wMax, wNav, pdf->tileSize(),
                    screenHz, 1000.0 / screenHz, navHz,
                    allP50, allP95, allP99, allMax,
                    totalNavMs, wallMs, userMs, sysMs, totalCpuMs, peakCpuPct,
                    st->firstVisibleMs, st->initialSharpMs, st->interactLatencyMs, st->finalSettleMs,
                    st->initUpBytes / (1024.0 * 1024.0), static_cast<long long>(st->initUpCount),
                    pdf->uploadBytesTotal() / (1024.0 * 1024.0), static_cast<long long>(pdf->uploadCountTotal()),
                    pdf->gpuBudgetMB(),
                    pdf->gpuUsedBytes() / (1024.0 * 1024.0),
                    static_cast<unsigned long long>(pdf->gpuTileCount()),
                    static_cast<unsigned long long>(pdf->evictionsTotal()),
                    st->initOverdraw, st->finalOverdraw,
                    ps.rss_bytes / (1024.0 * 1024.0),
                    pdf->isCurrentViewSharp() ? "true" : "false");

                st->mZoomIn.printJson(true);
                st->mZoomOut.printJson(true);
                st->mRapid.printJson(true);
                st->mPanUncached.printJson(true);
                st->mCombined.printJson(true);
                st->mRandom.printJson(false);

                std::printf("  }\n}\n");
                std::fflush(stdout);
                QCoreApplication::exit(0);
            };

            auto advanceStep = [st, pdf, driver, printReport]() {
                const double elapsed = st->phaseTimer.nsecsElapsed() / 1e6;
                const double initTimeout = 25000.0;

                if (st->phase == BenchState::WaitInit) {
                    if (st->firstVisibleMs < 0.0 && pdf->isAnyContentVisible()) {
                        st->firstVisibleMs = elapsed;
                    }
                    if (pdf->hasDocument() && (pdf->isCurrentViewSharp() || elapsed > initTimeout)) {
                        st->initialSharpMs = elapsed;
                        if (st->firstVisibleMs < 0.0) st->firstVisibleMs = elapsed;
                        st->initUpBytes = pdf->uploadBytesTotal();
                        st->initUpCount = pdf->uploadCountTotal();
                        st->initOverdraw = pdf->lastOverdrawRatio();
                        st->beginPhase(BenchState::Zoom100To800, pdf);
                        pdf->setZoomImmediate(1.0f, pdf->width() * 0.5, pdf->height() * 0.5);
                        pdf->zoomByAt(1.0, pdf->width() * 0.5, pdf->height() * 0.5);
                    } else {
                        pdf->update();
                    }
                } else if (st->phase == BenchState::Zoom100To800) {
                    const double dur = 2000.0;
                    const double t = std::clamp(elapsed / dur, 0.0, 1.0);
                    const float z = static_cast<float>(1.0 * std::pow(8.0, t));
                    pdf->zoomByAt(z / std::max(0.01f, pdf->zoom()), pdf->width() * 0.5, pdf->height() * 0.5);
                    if (elapsed >= dur) {
                        st->endPhase(st->mZoomIn, pdf);
                        st->beginPhase(BenchState::Zoom800To100, pdf);
                    }
                } else if (st->phase == BenchState::Zoom800To100) {
                    const double dur = 2000.0;
                    const double t = std::clamp(elapsed / dur, 0.0, 1.0);
                    const float z = static_cast<float>(8.0 * std::pow(1.0 / 8.0, t));
                    pdf->zoomByAt(z / std::max(0.01f, pdf->zoom()), pdf->width() * 0.5, pdf->height() * 0.5);
                    if (elapsed >= dur) {
                        st->endPhase(st->mZoomOut, pdf);
                        st->beginPhase(BenchState::RapidDirChanges, pdf);
                    }
                } else if (st->phase == BenchState::RapidDirChanges) {
                    const double dur = 1500.0;
                    const int s = st->step++;
                    const double dir = ((s / 6) % 2 == 0) ? 1.0 : -1.0;
                    pdf->zoomByAt(dir > 0 ? 1.05 : (1.0 / 1.05), pdf->width() * 0.5, pdf->height() * 0.5);
                    pdf->panBy(dir * 32.0, -dir * 24.0);
                    if (elapsed >= dur) {
                        st->endPhase(st->mRapid, pdf);
                        st->beginPhase(BenchState::PanUncachedSetup, pdf);
                        pdf->setZoomImmediate(3.0f, pdf->width() * 0.5, pdf->height() * 0.5);
                        pdf->getScrollBounds(&st->panBaseMaxX, &st->panBaseMaxY);
                        pdf->scrollToAbs(0.0, 0.0);
                    }
                } else if (st->phase == BenchState::PanUncachedSetup) {
                    if (elapsed >= 350.0 || pdf->isCurrentViewSharp()) {
                        st->beginPhase(BenchState::PanUncached, pdf);
                        pdf->setNavMode(true);
                    } else {
                        pdf->update();
                    }
                } else if (st->phase == BenchState::PanUncached) {
                    /* Sweep across entire 3.0x document bounds, explicitly leaving cached region */
                    const double dur = 2500.0;
                    const double t = std::clamp(elapsed / dur, 0.0, 1.0);
                    const double x = t * st->panBaseMaxX;
                    const double y = std::fmod(t * 3.0, 1.0) * st->panBaseMaxY;
                    pdf->scrollToAbs(x, y);
                    /* Periodically allow uncached tile generation so uploads are PROVEN */
                    if ((st->step++ % 4) == 0) pdf->forceZoomSettleNow();
                    if (elapsed >= dur) {
                        st->endPhase(st->mPanUncached, pdf);
                        st->beginPhase(BenchState::CombinedZoomPan, pdf);
                    }
                } else if (st->phase == BenchState::CombinedZoomPan) {
                    const double dur = 2000.0;
                    const double t = std::clamp(elapsed / dur, 0.0, 1.0);
                    const float z = static_cast<float>(1.5 + 2.5 * (0.5 + 0.5 * std::sin(t * 6.28318)));
                    pdf->zoomByAt(z / std::max(0.01f, pdf->zoom()), pdf->width() * 0.5, pdf->height() * 0.5);
                    double mx = 0.0, my = 0.0;
                    pdf->getScrollBounds(&mx, &my);
                    pdf->scrollToAbs(mx * (0.5 + 0.5 * std::cos(t * 6.28318)),
                                     my * (0.5 + 0.5 * std::sin(t * 4.0)));
                    if (elapsed >= dur) {
                        st->endPhase(st->mCombined, pdf);
                        st->beginPhase(BenchState::RandomNav, pdf);
                    }
                } else if (st->phase == BenchState::RandomNav) {
                    const double dur = 2000.0;
                    if ((st->step++ % 10) == 0) {
                        std::uniform_real_distribution<float> zDist(0.5f, 6.0f);
                        std::uniform_real_distribution<double> uDist(0.0, 1.0);
                        pdf->setZoomImmediate(zDist(st->rng), pdf->width() * 0.5, pdf->height() * 0.5);
                        double mx = 0.0, my = 0.0;
                        pdf->getScrollBounds(&mx, &my);
                        pdf->scrollToAbs(mx * uDist(st->rng), my * uDist(st->rng));
                    } else {
                        pdf->panBy(12.0, 8.0);
                    }
                    if (elapsed >= dur) {
                        st->endPhase(st->mRandom, pdf);
                        st->beginPhase(BenchState::FinalSettle, pdf);
                        pdf->forceZoomSettleNow();
                    }
                } else if (st->phase == BenchState::FinalSettle) {
                    if (pdf->isCurrentViewSharp() || elapsed > initTimeout) {
                        st->finalSettleMs = elapsed;
                        st->finalOverdraw = pdf->lastOverdrawRatio();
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
                if (auto *pm = st->activeMetrics()) {
                    if (!st->firstInteractRecorded && st->phase == BenchState::Zoom100To800) {
                        st->interactLatencyMs = st->phaseTimer.nsecsElapsed() / 1e6;
                        st->firstInteractRecorded = true;
                    }
                    pm->recordFrame(dt, pdf->lastCameraMs(), pdf->lastFrameMs(),
                                    pdf->sharpCoveragePct(), pdf->lastOverdrawRatio());
                    st->allNavFrameMs.push_back(dt);
                    advanceStep();
                }
            });

            QObject::connect(driver, &QTimer::timeout, win, [st, advanceStep]() {
                if (st->phase == BenchState::WaitInit ||
                    st->phase == BenchState::PanUncachedSetup ||
                    st->phase == BenchState::FinalSettle) {
                    advanceStep();
                }
            });
            driver->start();
        },
        Qt::QueuedConnection);

    engine.load(url);
    return app.exec();
}
