#pragma once

#include "folvo.h"

#include <QColor>
#include <QHash>
#include <QImage>
#include <QMatrix4x4>
#include <QMutex>
#include <QPointF>
#include <QQuickItem>
#include <QSGTexture>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

#include <atomic>
#include <cstdint>

class QSGNode;
class QSGSimpleRectNode;
class QSGSimpleTextureNode;
class QSGTransformNode;

class PdfViewItem : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QString filePath READ filePath NOTIFY documentChanged)
    Q_PROPERTY(QString fileName READ fileName NOTIFY documentChanged)
    Q_PROPERTY(int pageCount READ pageCount NOTIFY documentChanged)
    Q_PROPERTY(int currentPage READ currentPage WRITE setCurrentPage NOTIFY currentPageChanged)
    Q_PROPERTY(float zoom READ zoom NOTIFY zoomChanged)
    Q_PROPERTY(int pageRotation READ pageRotation NOTIFY rotationChanged)
    Q_PROPERTY(bool darkMode READ darkMode WRITE setDarkMode NOTIFY darkModeChanged)
    Q_PROPERTY(bool showPerf READ showPerf WRITE setShowPerf NOTIFY showPerfChanged)
    Q_PROPERTY(int gpuBudgetMB READ gpuBudgetMB WRITE setGpuBudgetMB NOTIFY gpuBudgetChanged)
    Q_PROPERTY(qint64 gpuUsedBytes READ gpuUsedBytes NOTIFY perfTextChanged)
    Q_PROPERTY(qint64 uploadBytesTotal READ uploadBytesTotal NOTIFY perfTextChanged)
    Q_PROPERTY(qint64 uploadCountTotal READ uploadCountTotal NOTIFY perfTextChanged)
    Q_PROPERTY(QString activeBackend READ activeBackend NOTIFY perfTextChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusTextChanged)
    Q_PROPERTY(QString perfText READ perfText NOTIFY perfTextChanged)
    Q_PROPERTY(QVariantList outlineModel READ outlineModel NOTIFY documentChanged)
    Q_PROPERTY(QVariantList layerModel READ layerModel NOTIFY layersChanged)
    Q_PROPERTY(QVariantList annotModel READ annotModel NOTIFY annotsChanged)
    Q_PROPERTY(QString searchStatus READ searchStatus NOTIFY searchChanged)
    Q_PROPERTY(bool hasDocument READ hasDocument NOTIFY documentChanged)

public:
    struct TileKey {
        int page = -1;
        int rotation = 0;
        int scaleQ = 0; /* quantized sqrt(2) pyramid level scale * 1000 */
        int tx = 0;
        int ty = 0;
        uint64_t contentRev = 0;
        bool dark = false;

        bool operator==(const TileKey &o) const {
            return page == o.page && rotation == o.rotation && scaleQ == o.scaleQ &&
                   tx == o.tx && ty == o.ty && contentRev == o.contentRev && dark == o.dark;
        }
    };

    struct BaseKey {
        int page = -1;
        int rotation = 0;
        bool dark = false;

        bool operator==(const BaseKey &o) const {
            return page == o.page && rotation == o.rotation && dark == o.dark;
        }
    };

    explicit PdfViewItem(QQuickItem *parent = nullptr);
    ~PdfViewItem() override;

    QString filePath() const { return m_filePath; }
    QString fileName() const { return m_fileName; }
    int pageCount() const { return m_pageCount; }
    int currentPage() const { return m_currentPage; }
    float zoom() const { return m_zoom; }
    int pageRotation() const { return m_rotation; }
    bool darkMode() const { return m_darkMode; }
    bool showPerf() const { return m_showPerf; }
    int gpuBudgetMB() const { return m_gpuBudgetMB; }
    qint64 gpuUsedBytes() const { return static_cast<qint64>(m_gpuUsedBytes.load()); }
    qint64 baseUsedBytes() const { return static_cast<qint64>(m_baseUsedBytes.load()); }
    qint64 uploadBytesTotal() const { return static_cast<qint64>(m_uploadBytesTotal.load()); }
    qint64 uploadCountTotal() const { return static_cast<qint64>(m_uploadCountTotal.load()); }
    QString activeBackend() const { return m_activeBackend; }
    QString statusText() const { return m_statusText; }
    QString perfText() const { return m_perfText; }
    QVariantList outlineModel() const { return m_outline; }
    QVariantList layerModel() const { return m_layers; }
    QVariantList annotModel() const { return m_annots; }
    QString searchStatus() const { return m_searchStatus; }
    bool hasDocument() const { return m_doc != nullptr; }

    void setCurrentPage(int page);
    void setDarkMode(bool dark);
    void setShowPerf(bool show);
    void setGpuBudgetMB(int mb);

    Q_INVOKABLE bool openFile(const QString &pathOrUrl, const QString &password = QString());
    Q_INVOKABLE void closeDocument();
    Q_INVOKABLE void saveIncremental();
    Q_INVOKABLE void goToPage(int page0Based);
    Q_INVOKABLE void nextPage();
    Q_INVOKABLE void prevPage();
    Q_INVOKABLE void zoomByAt(double factor, double anchorX, double anchorY);
    Q_INVOKABLE void zoomIn();
    Q_INVOKABLE void zoomOut();
    Q_INVOKABLE void fitWidth();
    Q_INVOKABLE void fitPage();
    Q_INVOKABLE void rotateCW();
    Q_INVOKABLE void rotateCCW();
    Q_INVOKABLE void toggleLayer(int layerId, bool enabled);
    Q_INVOKABLE void deleteAnnot(int annotIndex);
    Q_INVOKABLE void runSearch(const QString &query, bool backward = false);
    Q_INVOKABLE void clearSearch();
    Q_INVOKABLE void panBy(double dx, double dy);
    Q_INVOKABLE void ocrCurrentPage();
    Q_INVOKABLE void deleteCurrentPage();
    Q_INVOKABLE void duplicateCurrentPage();
    Q_INVOKABLE void insertBlankPage();

    /* Benchmark / validation helpers */
    bool isCurrentViewSharp() const { return m_currentViewSharp.load(); }
    bool isAnyContentVisible() const { return m_hasAnyVisibleContent.load(); }
    bool isBaseReady() const { return m_baseReady.load(); }
    double validCoveragePct() const { return m_lastValidCoveragePct.load(); }
    double nativeCoveragePct() const { return m_lastSharpCoveragePct.load(); }
    double fallbackCoveragePct() const { return m_lastFallbackCoveragePct.load(); }
    double lastCameraMs() const { return m_lastCameraMs.load(); }
    int tileSize() const { return m_tileSize; }
    int activePyramidLevel() const { return m_pyramidLevel; }
    int pendingQueueDepth() const;
    double lastFrameMs() const { return m_lastFrameMs.load(); }
    double lastOverdrawRatio() const { return m_lastOverdrawRatio.load(); }
    uint64_t evictionsTotal() const { return m_evictionsTotal.load(); }
    uint64_t gpuTileCount() const { return m_gpuTileCount.load(); }
    uint64_t frameCount() const { return m_frameCount.load(); }
    uint64_t cacheHitsTotal() const { return m_gpuHitsTotal.load(); }
    QString gpuDevice() const { return m_gpuDevice; }
    struct TileLifetimeStats {
        uint64_t uniqueUploaded = 0;
        uint64_t uniqueDisplayed = 0;
        uint64_t uniqueNeverDisplayed = 0;
        uint64_t uniqueReused2Plus = 0;
        uint64_t evictedUnused = 0;
        uint64_t staleUploaded = 0;
        uint64_t staleDisplayed = 0;
        uint64_t staleReusedCrossLevel = 0;
        uint64_t staleNeverDisplayed = 0;
        double sumCompleteToDisplayMs = 0.0;
        uint64_t completeToDisplaySamples = 0;
    };

    struct ResQualityStats {
        uint64_t samples = 0;
        uint64_t vp100Plus = 0;
        uint64_t vp75_100 = 0;
        uint64_t vp50_75 = 0;
        uint64_t vp25_50 = 0;
        uint64_t vpBelow25 = 0;
        uint64_t focal100Plus = 0;
        uint64_t focal75_100 = 0;
        uint64_t focal50_75 = 0;
        uint64_t focal25_50 = 0;
        uint64_t focalBelow25 = 0;
        uint64_t focalRegressions = 0;
        uint64_t focalTrueRegressions = 0;
        uint64_t focalNaturalZoomDrops = 0;
    };

    void getWorkerCaps(int *outMax, int *outNav, int *outCur) const;
    void getEfficiencyStats(uint64_t *usefulUs, uint64_t *wastedUs, uint64_t *skippedStale) const;
    void getPerfCounters(fv_render_perf_counters *out) const;
    void getTileAuditStats(fv_tile_audit_stats *out) const;
    uint64_t lastFallbackLookups() const { return m_lastFallbackLookups.load(); }
    uint64_t lastFrameUploads() const { return m_lastFrameUploads.load(); }
    double lastFrameUpdateMs() const { return m_lastFrameMs.load(); }
    TileLifetimeStats getTileLifetimeStats() const;
    ResQualityStats getResQualityStats() const;
    void resetResQualityStats();
    size_t mupdfStoreBudgetBytes() const { return m_cfg.mupdf_store_bytes; }
    void setNavMode(bool navigating);
    void setHighResSuspended(bool suspended);
    bool isHighResSuspended() const { return m_highResSuspended.load(); }
    void getScrollBounds(double *outMaxX, double *outMaxY) const;
    void scrollToAbs(double x, double y);
    void getPageSizePt(int page, double *outW, double *outH) const;
    void getPageCenterPt(int page, double *outCx, double *outCy) const;
    void setZoomAnchoredToPagePoint(int page, float newZoom, double ptX, double ptY);
    double measureAnchorDriftPx(int page, double ptX, double ptY) const;
    void resetUploadCounters();
    void forceZoomSettleNow();
    void setZoomImmediate(float newZoom, double anchorX, double anchorY);
    void getDocStats(fv_perf_stats *out) const;

signals:
    void documentChanged();
    void currentPageChanged();
    void zoomChanged();
    void rotationChanged();
    void darkModeChanged();
    void showPerfChanged();
    void gpuBudgetChanged();
    void statusTextChanged();
    void perfTextChanged();
    void layersChanged();
    void annotsChanged();
    void searchChanged();

protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *data) override;
    void releaseResources() override;
    void geometryChange(const QRectF &newGeo, const QRectF &oldGeo) override;
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void hoverMoveEvent(QHoverEvent *event) override;

private slots:
    void onZoomSettled();
    void updatePerfHud();
    void onSceneGraphInvalidated();

private:
    struct GpuTileEntry {
        QSGTexture *texture = nullptr;
        size_t gpuBytes = 0;
        int width = 0;
        int height = 0;
        float scale = 1.0f;
        int level = 0;
        int page = -1;
        int rotation = 0;
        int tx = 0;
        int ty = 0;
        uint64_t contentRev = 0;
        bool dark = false;
        uint64_t lastUsedTick = 0;
        bool usedThisFrame = false;
        uint64_t uploadTimeNs = 0;
        uint64_t renderCompletedNs = 0;
        uint64_t firstDisplayNs = 0;
        uint64_t displayCount = 0;
        int firstDisplayedLevel = -999;
        bool wasStaleAtUpload = false;
        bool everDisplayed = false;
        bool everReusedCrossLevel = false;
    };

    struct BaseEntry {
        QSGTexture *texture = nullptr;
        size_t gpuBytes = 0;
        int targetW = 0;
        int width = 0;
        int height = 0;
        uint64_t contentRev = 0;
        bool dark = false;
    };

    void rebuildLayout();
    void clampScroll();
    double pageXOrigin(int page, double viewW) const;
    int findPageAtY(double docY) const;
    void refreshOutline();
    void refreshLayers();
    void refreshAnnots();
    void scheduleGpuClear();
    void setStatus(const QString &msg);
    void setZoomAt(float newZoom, double anchorX, double anchorY);
    static void onTileReadyStatic(fv_doc *doc, int page, void *ud);
    static QString backendNameFromWindow(QQuickWindow *win);
    static int choosePyramidLevel(float zoom, int prevLevel);
    static float pyramidScaleForLevel(int level);

    QSGTexture *uploadTileToGpu(fv_tile_buf *buf, bool dark, size_t *outBytes, int *outW, int *outH);
    void evictGpuPoolIfNeeded(size_t budgetBytes);
    void clearGpuPoolImmediate();

    fv_doc *m_doc = nullptr;
    fv_config m_cfg{};
    QString m_filePath;
    QString m_fileName;
    int m_pageCount = 0;
    int m_currentPage = 0;
    float m_zoom = 1.0f;
    int m_pyramidLevel = 0;
    int m_rotation = 0;
    bool m_darkMode = false;
    bool m_showPerf = false;
    int m_tileSize = 512;
    uint64_t m_layerRev = 0;

    QVector<double> m_pageY;
    QVector<double> m_pageW;
    QVector<double> m_pageH;
    QVector<double> m_pagePtW;
    QVector<double> m_pagePtH;
    bool m_geomValid = false;
    int m_geomRotation = -1;
    double m_totalH = 0.0;
    double m_maxW = 0.0;
    double m_scrollX = 0.0;
    double m_scrollY = 0.0;
    double m_velX = 0.0;
    double m_velY = 0.0;

    QPointF m_lastMouse{0, 0};
    bool m_panning = false;
    QPointF m_panStart{0, 0};
    double m_panStartScrollX = 0.0;
    double m_panStartScrollY = 0.0;

    /* Protected permanent base representation pool (NOT evicted by ordinary LRU) */
    QHash<BaseKey, BaseEntry> m_basePool;
    /* High-resolution LRU tile pyramid pool (strictly bounded by m_gpuBudgetMB) */
    QHash<TileKey, GpuTileEntry> m_gpuPool;
    /* Fast per-page index of resident pyramid levels (avoids scanning full m_gpuPool) */
    QHash<int, QVector<int>> m_pageLevels;
    /* Fast per-(page, level) index of actually resident tile coords (avoids empty-grid scans) */
    QHash<uint64_t, QVector<QPoint>> m_levelTiles;
    int m_gpuBudgetMB = 256;
    std::atomic<bool> m_clearGpuPending{false};
    std::atomic<bool> m_highResSuspended{false};
    uint64_t m_tick = 0;

    /* Telemetry counters */
    std::atomic<uint64_t> m_gpuUsedBytes{0};
    std::atomic<uint64_t> m_baseUsedBytes{0};
    std::atomic<uint64_t> m_gpuTileCount{0};
    std::atomic<uint64_t> m_uploadBytesTotal{0};
    std::atomic<uint64_t> m_uploadCountTotal{0};
    std::atomic<uint64_t> m_gpuHitsTotal{0};
    std::atomic<uint64_t> m_evictionsTotal{0};
    std::atomic<uint64_t> m_frameCount{0};
    std::atomic<double> m_lastFrameMs{0.0};
    std::atomic<double> m_lastOverdrawRatio{0.0};
    std::atomic<double> m_lastValidCoveragePct{0.0};
    std::atomic<double> m_lastSharpCoveragePct{0.0};
    std::atomic<double> m_lastFallbackCoveragePct{0.0};
    std::atomic<double> m_lastCameraMs{0.0};
    std::atomic<uint64_t> m_lastFallbackLookups{0};
    std::atomic<uint64_t> m_lastFrameUploads{0};
    std::atomic<bool> m_currentViewSharp{false};
    std::atomic<bool> m_hasAnyVisibleContent{false};
    std::atomic<bool> m_baseReady{false};
    QString m_activeBackend = QStringLiteral("auto");
    QString m_gpuDevice = QStringLiteral("unknown");

    mutable QMutex m_statsMu;
    TileLifetimeStats m_lifetime;
    ResQualityStats m_resQuality;
    double m_lastFocalEffRatio = 0.0;
    double m_lastFocalEffScale = 0.0;
    int m_lastFocalLevel = -999;
    void markTileDisplayed(GpuTileEntry &e, int viewLevel, uint64_t nowNs);

    uint64_t m_viewGen = 0;
    uint64_t m_lastSubmitKey = 0;
    std::atomic<bool> m_redrawPending{false};

    bool m_zoomSettling = false;
    QTimer m_zoomTimer;
    QTimer m_perfTimer;

    QString m_statusText = QStringLiteral("Open a PDF (Ctrl+O)");
    QString m_perfText;
    QVariantList m_outline;
    QVariantList m_layers;
    QVariantList m_annots;

    QString m_lastSearch;
    QVector<fv_search_hit> m_searchHits;
    int m_searchIdx = -1;
    QString m_searchStatus;
};

inline size_t qHash(const PdfViewItem::TileKey &k, size_t seed = 0) {
    size_t h = qHash(k.page, seed);
    h ^= qHash(k.rotation, seed + 1) * 0x9e3779b97f4a7c15ULL;
    h ^= qHash(k.scaleQ, seed + 2) * 0xbf58476d1ce4e5b9ULL;
    h ^= qHash(k.tx, seed + 3) * 0x94d049bb133111ebULL;
    h ^= qHash(k.ty, seed + 4) * 0x2545f4914f6cdd1dULL;
    h ^= qHash(k.contentRev, seed + 5);
    h ^= (k.dark ? 1u : 0u);
    return h;
}

inline size_t qHash(const PdfViewItem::BaseKey &k, size_t seed = 0) {
    size_t h = qHash(k.page, seed);
    h ^= qHash(k.rotation, seed + 1) * 0x9e3779b97f4a7c15ULL;
    h ^= (k.dark ? 1u : 0u);
    return h;
}
