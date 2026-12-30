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
#include <cstdio>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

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

            /* Automated deterministic benchmark state machine */
            struct BenchState {
                enum Phase { WaitInitSharp, ZoomInteract, PanSweep, WaitSettleSharp, Done } phase = WaitInitSharp;
                QElapsedTimer totalTimer;
                QElapsedTimer phaseTimer;
                QElapsedTimer frameTimer;
                struct rusage ruStart{};
                std::vector<double> zoomFrameMs;
                std::vector<double> panFrameMs;
                std::vector<double> allFrameMs;
                double initialSharpMs = 0.0;
                double zoomSettleSharpMs = 0.0;
                double interactLatencyMs = 0.0;
                qint64 upInit = 0;
                qint64 upZoomInteract = 0;
                qint64 upPan = 0;
                qint64 upSettle = 0;
                int step = 0;
                int phaseStartUploads = 0;
                bool firstInteractFrame = false;
                double overdrawInit = 0.0;
                double overdrawZoom = 0.0;
                double overdrawPan = 0.0;
                double overdrawFinal = 0.0;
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
            driver->setInterval(10);

            auto advanceStep = [st, win, pdf, driver, startupFile, screenHz]() {
                const double timeoutMs = 25000.0;
                if (st->phase == BenchState::WaitInitSharp) {
                    if (pdf->hasDocument() && (pdf->isCurrentViewSharp() || st->phaseTimer.elapsed() > timeoutMs)) {
                        st->initialSharpMs = st->phaseTimer.nsecsElapsed() / 1e6;
                        st->upInit = pdf->uploadBytesTotal();
                        st->overdrawInit = pdf->lastOverdrawRatio();
                        st->phase = BenchState::ZoomInteract;
                        st->step = 0;
                        st->firstInteractFrame = false;
                        st->phaseTimer.restart();
                        pdf->resetUploadCounters();
                        pdf->zoomByAt(1.06, pdf->width() * 0.5, pdf->height() * 0.5);
                        st->step++;
                    } else {
                        pdf->update();
                    }
                } else if (st->phase == BenchState::ZoomInteract) {
                    if (st->step < 24) {
                        pdf->zoomByAt(1.045, pdf->width() * 0.5, pdf->height() * 0.5);
                        st->step++;
                    } else {
                        st->upZoomInteract = pdf->uploadBytesTotal();
                        st->overdrawZoom = pdf->lastOverdrawRatio();
                        st->phase = BenchState::PanSweep;
                        st->step = 0;
                        pdf->resetUploadCounters();
                        pdf->panBy(24.0, 18.0);
                        st->step++;
                    }
                } else if (st->phase == BenchState::PanSweep) {
                    if (st->step < 32) {
                        const double dx = (st->step < 16) ? 24.0 : -24.0;
                        const double dy = (st->step < 16) ? 18.0 : -18.0;
                        pdf->panBy(dx, dy);
                        st->step++;
                    } else {
                        st->upPan = pdf->uploadBytesTotal();
                        st->overdrawPan = pdf->lastOverdrawRatio();
                        st->phase = BenchState::WaitSettleSharp;
                        st->phaseTimer.restart();
                        pdf->resetUploadCounters();
                        pdf->forceZoomSettleNow();
                    }
                } else if (st->phase == BenchState::WaitSettleSharp) {
                    if (pdf->isCurrentViewSharp() || st->phaseTimer.elapsed() > timeoutMs) {
                        st->zoomSettleSharpMs = st->phaseTimer.nsecsElapsed() / 1e6;
                        st->upSettle = pdf->uploadBytesTotal();
                        st->overdrawFinal = pdf->lastOverdrawRatio();
                        st->phase = BenchState::Done;
                        driver->stop();

                        struct rusage ruEnd{};
                        getrusage(RUSAGE_SELF, &ruEnd);
                        const double wallMs = st->totalTimer.nsecsElapsed() / 1e6;
                        const double userMs = rusageToMs(ruEnd.ru_utime) - rusageToMs(st->ruStart.ru_utime);
                        const double sysMs  = rusageToMs(ruEnd.ru_stime) - rusageToMs(st->ruStart.ru_stime);
                        const double cpuPct = wallMs > 0.0 ? (100.0 * (userMs + sysMs) / wallMs) : 0.0;

                        const double zoomMed = percentile(st->zoomFrameMs, 0.50);
                        const double panMed  = percentile(st->panFrameMs, 0.50);
                        const double zoomHz  = zoomMed > 0.0 ? (1000.0 / zoomMed) : 0.0;
                        const double panHz   = panMed > 0.0 ? (1000.0 / panMed) : 0.0;

                        fv_perf_stats ps{};
                        pdf->getDocStats(&ps);
                        const QString api = apiToString(win->rendererInterface()
                                                            ? win->rendererInterface()->graphicsApi()
                                                            : QSGRendererInterface::Unknown);

                        std::printf(
                            "{\n"
                            "  \"backend\": \"%s\",\n"
                            "  \"file\": \"%s\",\n"
                            "  \"screen_hz\": %.1f,\n"
                            "  \"target_frame_ms\": %.2f,\n"
                            "  \"zoom_achieved_hz\": %.1f,\n"
                            "  \"pan_achieved_hz\": %.1f,\n"
                            "  \"gpu_budget_mb\": %d,\n"
                            "  \"gpu_used_mb\": %.2f,\n"
                            "  \"gpu_tiles\": %llu,\n"
                            "  \"evictions\": %llu,\n"
                            "  \"wall_ms\": %.1f,\n"
                            "  \"cpu_user_ms\": %.1f,\n"
                            "  \"cpu_sys_ms\": %.1f,\n"
                            "  \"cpu_util_pct_1core\": %.1f,\n"
                            "  \"initial_sharp_ms\": %.1f,\n"
                            "  \"interact_latency_ms\": %.2f,\n"
                            "  \"zoom_settle_sharp_ms\": %.1f,\n"
                            "  \"upload_mb_initial\": %.2f,\n"
                            "  \"upload_mb_zoom_interact\": %.2f,\n"
                            "  \"upload_mb_pan\": %.2f,\n"
                            "  \"upload_mb_settle\": %.2f,\n"
                            "  \"frame_count\": %zu,\n"
                            "  \"frame_ms_median\": %.2f,\n"
                            "  \"frame_ms_p95\": %.2f,\n"
                            "  \"frame_ms_max\": %.2f,\n"
                            "  \"zoom_frame_ms_median\": %.2f,\n"
                            "  \"pan_frame_ms_median\": %.2f,\n"
                            "  \"overdraw_init\": %.3f,\n"
                            "  \"overdraw_zoom\": %.3f,\n"
                            "  \"overdraw_pan\": %.3f,\n"
                            "  \"overdraw_final\": %.3f,\n"
                            "  \"rss_mb\": %.1f,\n"
                            "  \"sharp_final\": %s,\n"
                            "  \"gpu_util\": \"unavailable (no hardware GPU perf counters in sandbox)\"\n"
                            "}\n",
                            api.toUtf8().constData(),
                            startupFile.toUtf8().constData(),
                            screenHz, 1000.0 / screenHz, zoomHz, panHz,
                            pdf->gpuBudgetMB(),
                            pdf->gpuUsedBytes() / (1024.0 * 1024.0),
                            static_cast<unsigned long long>(pdf->gpuTileCount()),
                            static_cast<unsigned long long>(pdf->evictionsTotal()),
                            wallMs, userMs, sysMs, cpuPct,
                            st->initialSharpMs, st->interactLatencyMs, st->zoomSettleSharpMs,
                            st->upInit / (1024.0 * 1024.0),
                            st->upZoomInteract / (1024.0 * 1024.0),
                            st->upPan / (1024.0 * 1024.0),
                            st->upSettle / (1024.0 * 1024.0),
                            st->allFrameMs.size(),
                            percentile(st->allFrameMs, 0.50),
                            percentile(st->allFrameMs, 0.95),
                            percentile(st->allFrameMs, 1.00),
                            zoomMed, panMed,
                            st->overdrawInit, st->overdrawZoom, st->overdrawPan, st->overdrawFinal,
                            ps.rss_bytes / (1024.0 * 1024.0),
                            pdf->isCurrentViewSharp() ? "true" : "false");
                        std::fflush(stdout);
                        QCoreApplication::exit(0);
                    } else {
                        pdf->update();
                    }
                }
            };

            QObject::connect(win, &QQuickWindow::frameSwapped, pdf, [st, advanceStep]() {
                const double dt = st->frameTimer.nsecsElapsed() / 1e6;
                st->frameTimer.restart();
                st->allFrameMs.push_back(dt);
                if (st->phase == BenchState::ZoomInteract) {
                    if (!st->firstInteractFrame) {
                        st->interactLatencyMs = st->phaseTimer.nsecsElapsed() / 1e6;
                        st->firstInteractFrame = true;
                    }
                    st->zoomFrameMs.push_back(dt);
                    advanceStep();
                } else if (st->phase == BenchState::PanSweep) {
                    st->panFrameMs.push_back(dt);
                    advanceStep();
                }
            });

            QObject::connect(driver, &QTimer::timeout, win, [st, advanceStep]() {
                if (st->phase == BenchState::WaitInitSharp || st->phase == BenchState::WaitSettleSharp) {
                    advanceStep();
                }
            });
            driver->start();
        },
        Qt::QueuedConnection);

    engine.load(url);
    return app.exec();
}
