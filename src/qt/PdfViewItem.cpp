#include "PdfViewItem.h"

#include <QClipboard>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHoverEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSGSimpleRectNode>
#include <QSGSimpleTextureNode>
#include <QSGTransformNode>
#include <QUrl>
#include <QVariantMap>
#include <QSet>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unistd.h>

static constexpr double kPageGap = 14.0;
static constexpr double kPagePad = 24.0;
static constexpr int kMinPyramidLevel = -6;  /* 0.125x */
static constexpr int kMaxPyramidLevel = 10;  /* 32.0x  */
static constexpr int kFastBaseWidth = 512;
static constexpr int kHiBaseWidth = 1280;
static constexpr int kMaxRefinementPerMotionFrame = 2;

namespace {

/* Persistent Scene Graph node per visible page.
 * Layer order (bottom -> top) inside QSGTransformNode (page-point -> viewport px):
 *   1. shadow & paper background
 *   2. baseNode      (ALWAYS-AVAILABLE permanent GPU-resident base representation)
 *   3. fallbackLayer (coarsest -> finest cached sqrt(2) pyramid levels)
 *   4. exactLayer    (target pyramid level tiles)
 *   5. searchLayer   (search highlights)
 * Textures are owned by PdfViewItem::m_basePool / m_gpuPool (setOwnsTexture(false)),
 * so detaching or rebuilding a node never destroys resident GPU textures. */
struct PageNodes {
    QSGTransformNode *root = nullptr;
    QSGSimpleRectNode *shadow = nullptr;
    QSGSimpleRectNode *paper = nullptr;
    QSGSimpleTextureNode *baseNode = nullptr;
    QSGNode *fallbackLayer = nullptr;
    QSGNode *exactLayer = nullptr;
    QSGNode *searchLayer = nullptr;
    uint64_t lastNodeKey = 0;
    bool lastAllExact = false;
    bool lastMotion = false;
    bool nodesValid = false;
    bool lastSharp = false;
    bool lastHasBase = false;
    float lastZoom = -1.0f;
    bool lastDark = false;
    QVector<PdfViewItem::TileKey> pinnedKeys;
};

struct SceneRoot : public QSGNode {
    QSGSimpleRectNode *bg = nullptr;
    QSGNode *pagesGroup = nullptr;
    QHash<int, PageNodes> pages;

    SceneRoot() {
        bg = new QSGSimpleRectNode(QRectF(0, 0, 1, 1), QColor(42, 46, 54));
        appendChildNode(bg);
        pagesGroup = new QSGNode();
        appendChildNode(pagesGroup);
    }

    static void clearChildren(QSGNode *parent) {
        if (!parent) return;
        while (QSGNode *ch = parent->firstChild()) {
            parent->removeChildNode(ch);
            delete ch;
        }
    }

    PageNodes &ensurePage(int page) {
        auto it = pages.find(page);
        if (it != pages.end()) return it.value();

        PageNodes pn;
        pn.root = new QSGTransformNode();
        pn.shadow = new QSGSimpleRectNode(QRectF(0, 0, 1, 1), QColor(0, 0, 0, 72));
        pn.paper = new QSGSimpleRectNode(QRectF(0, 0, 1, 1), QColor(255, 255, 255));
        pn.fallbackLayer = new QSGNode();
        pn.exactLayer = new QSGNode();
        pn.searchLayer = new QSGNode();
        pn.root->appendChildNode(pn.shadow);
        pn.root->appendChildNode(pn.paper);
        /* baseNode is inserted right after paper once a base texture is GPU-ready */
        pn.root->appendChildNode(pn.fallbackLayer);
        pn.root->appendChildNode(pn.exactLayer);
        pn.root->appendChildNode(pn.searchLayer);
        pagesGroup->appendChildNode(pn.root);
        return pages.insert(page, pn).value();
    }

    void setBaseTexture(PageNodes &pn, QSGTexture *tex, double ptW, double ptH) {
        if (!tex) {
            if (pn.baseNode) {
                pn.root->removeChildNode(pn.baseNode);
                delete pn.baseNode;
                pn.baseNode = nullptr;
            }
            return;
        }
        if (!pn.baseNode) {
            pn.baseNode = new QSGSimpleTextureNode();
            pn.baseNode->setOwnsTexture(false);
            pn.baseNode->setFiltering(QSGTexture::Linear);
            pn.root->insertChildNodeAfter(pn.baseNode, pn.paper);
        }
        if (pn.baseNode->texture() != tex) {
            pn.baseNode->setTexture(tex);
        }
        pn.baseNode->setRect(QRectF(0.0, 0.0, ptW, ptH));
    }

    void removePagesNotIn(const QVector<int> &keep) {
        for (auto it = pages.begin(); it != pages.end(); ) {
            if (!keep.contains(it.key())) {
                pagesGroup->removeChildNode(it.value().root);
                delete it.value().root;
                it = pages.erase(it);
            } else {
                ++it;
            }
        }
    }

    void clearAllPages() {
        for (auto &pn : pages) {
            pagesGroup->removeChildNode(pn.root);
            delete pn.root;
        }
        pages.clear();
    }
};

static inline int quantizeScale(float scale) {
    return std::max(1, static_cast<int>(std::lround(scale * 1000.0f)));
}

static inline uint64_t hashSubmitState(int firstP, int lastP, int zoomQ, int rot, uint64_t contentRev,
                                       int tx0, int ty0, int tx1, int ty1) {
    uint64_t h = 1469598103934665603ULL;
    auto mix = [&](uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    mix(static_cast<uint64_t>(firstP));
    mix(static_cast<uint64_t>(lastP));
    mix(static_cast<uint64_t>(zoomQ));
    mix(static_cast<uint64_t>(rot));
    mix(contentRev);
    mix(static_cast<uint64_t>(tx0));
    mix(static_cast<uint64_t>(ty0));
    mix(static_cast<uint64_t>(tx1));
    mix(static_cast<uint64_t>(ty1));
    return h;
}

} // namespace

/* Sparse sqrt(2) pyramid level selection with hysteresis to avoid thrashing */
float PdfViewItem::pyramidScaleForLevel(int level) {
    return static_cast<float>(std::pow(2.0, static_cast<double>(level) * 0.5));
}

int PdfViewItem::choosePyramidLevel(float zoom, int prevLevel) {
    const float z = std::max(0.05f, zoom);
    /* log_{sqrt(2)}(z) = 2 * log2(z) */
    const double exactLvl = 2.0 * std::log2(static_cast<double>(z));
    /* Use ceil-biased target so scaled pyramid tiles are never noticeably softer than screen,
     * with +/-0.12 hysteresis band around switching thresholds. */
    const double prevD = static_cast<double>(std::clamp(prevLevel, kMinPyramidLevel, kMaxPyramidLevel));
    if (exactLvl >= prevD - 0.12 && exactLvl <= prevD + 0.12) {
        return std::clamp(prevLevel, kMinPyramidLevel, kMaxPyramidLevel);
    }
    return std::clamp(static_cast<int>(std::ceil(exactLvl - 0.08)), kMinPyramidLevel, kMaxPyramidLevel);
}

PdfViewItem::PdfViewItem(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents, true);
    setAcceptedMouseButtons(Qt::LeftButton | Qt::MiddleButton);
    setAcceptHoverEvents(true);
    setClip(true);

    const long physPages = sysconf(_SC_PHYS_PAGES);
    const long pageSz = sysconf(_SC_PAGE_SIZE);
    const double ramMB = (physPages > 0 && pageSz > 0)
                             ? (static_cast<double>(physPages) * static_cast<double>(pageSz) / (1024.0 * 1024.0))
                             : 8192.0;
    if (ramMB <= 4608.0) m_gpuBudgetMB = 96;
    else if (ramMB <= 9216.0) m_gpuBudgetMB = 160;
    else m_gpuBudgetMB = 256;

    bool okEnv = false;
    const int envBudget = qEnvironmentVariableIntValue("FOLVO_GPU_BUDGET_MB", &okEnv);
    if (okEnv && envBudget >= 16 && envBudget <= 4096) {
        m_gpuBudgetMB = envBudget;
    }

    m_zoomTimer.setSingleShot(true);
    m_zoomTimer.setInterval(110);
    connect(&m_zoomTimer, &QTimer::timeout, this, &PdfViewItem::onZoomSettled);

    m_perfTimer.setInterval(250);
    connect(&m_perfTimer, &QTimer::timeout, this, &PdfViewItem::updatePerfHud);

    connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow *win) {
        if (win) {
            connect(win, &QQuickWindow::sceneGraphInvalidated,
                    this, &PdfViewItem::onSceneGraphInvalidated, Qt::DirectConnection);
        }
    });
}

PdfViewItem::~PdfViewItem() {
    closeDocument();
    clearGpuPoolImmediate();
}

void PdfViewItem::onSceneGraphInvalidated() {
    clearGpuPoolImmediate();
}

void PdfViewItem::releaseResources() {
    clearGpuPoolImmediate();
}

void PdfViewItem::clearGpuPoolImmediate() {
    for (auto &entry : m_gpuPool) {
        delete entry.texture;
        entry.texture = nullptr;
    }
    m_gpuPool.clear();
    m_pageLevels.clear();
    m_levelTiles.clear();
    m_gpuUsedBytes.store(0);
    m_gpuTileCount.store(0);

    for (auto &entry : m_basePool) {
        delete entry.texture;
        entry.texture = nullptr;
    }
    m_basePool.clear();
    m_baseUsedBytes.store(0);
    m_baseReady.store(false);
}

void PdfViewItem::scheduleGpuClear() {
    m_clearGpuPending.store(true);
}

void PdfViewItem::setGpuBudgetMB(int mb) {
    mb = std::clamp(mb, 16, 4096);
    if (m_gpuBudgetMB == mb) return;
    m_gpuBudgetMB = mb;
    emit gpuBudgetChanged();
    update();
}

void PdfViewItem::resetUploadCounters() {
    m_uploadBytesTotal.store(0);
    m_uploadCountTotal.store(0);
    m_gpuHitsTotal.store(0);
    m_evictionsTotal.store(0);
    m_frameCount.store(0);
}

void PdfViewItem::forceZoomSettleNow() {
    m_zoomTimer.stop();
    m_zoomSettling = false;
    if (m_doc) fv_render_set_nav_mode(m_doc, false);
    update();
}

void PdfViewItem::setHighResSuspended(bool suspended) {
    m_highResSuspended.store(suspended);
    update();
}

int PdfViewItem::pendingQueueDepth() const {
    if (!m_doc) return 0;
    fv_perf_stats ps{};
    fv_get_perf_stats(m_doc, &ps);
    return static_cast<int>(ps.queue_depth);
}

void PdfViewItem::getDocStats(fv_perf_stats *out) const {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    if (m_doc) fv_get_perf_stats(m_doc, out);
}

void PdfViewItem::getWorkerCaps(int *outMax, int *outNav, int *outCur) const {
    fv_render_get_worker_caps(m_doc, outMax, outNav, outCur);
}

void PdfViewItem::getEfficiencyStats(uint64_t *usefulUs, uint64_t *wastedUs, uint64_t *skippedStale) const {
    fv_render_get_efficiency_stats(m_doc, usefulUs, wastedUs, skippedStale);
}

void PdfViewItem::getPerfCounters(fv_render_perf_counters *out) const {
    fv_render_get_perf_counters(m_doc, out);
}

void PdfViewItem::getTileAuditStats(fv_tile_audit_stats *out) const {
    fv_render_get_tile_audit_stats(m_doc, out);
}

static uint64_t steadyNowNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static QString queryVulkanDeviceName() {
    FILE *fp = popen("vulkaninfo --summary 2>/dev/null", "r");
    if (!fp) return QStringLiteral("Vulkan RHI (vulkaninfo unavailable)");
    char buf[512];
    QString found;
    while (fgets(buf, sizeof(buf), fp)) {
        const QString line = QString::fromUtf8(buf).trimmed();
        if (line.startsWith(QStringLiteral("deviceName"))) {
            const int eq = line.indexOf('=');
            if (eq >= 0) {
                found = line.mid(eq + 1).trimmed();
                if (!found.isEmpty()) break;
            }
        }
    }
    pclose(fp);
    return found.isEmpty() ? QStringLiteral("Vulkan RHI (deviceName unavailable)") : found;
}

void PdfViewItem::markTileDisplayed(GpuTileEntry &e, int viewLevel, uint64_t nowNs) {
    const bool firstDisp = !e.everDisplayed;
    const bool becomingReused2 = (!firstDisp && e.displayCount == 1);
    const bool becomingCrossLevel = (!firstDisp && !e.everReusedCrossLevel &&
                                     e.firstDisplayedLevel != -999 && e.firstDisplayedLevel != viewLevel);
    if (firstDisp || becomingReused2 || becomingCrossLevel) {
        QMutexLocker lk(&m_statsMu);
        if (firstDisp) {
            e.everDisplayed = true;
            e.firstDisplayNs = nowNs;
            e.firstDisplayedLevel = viewLevel;
            m_lifetime.uniqueDisplayed++;
            if (e.wasStaleAtUpload) m_lifetime.staleDisplayed++;
            const uint64_t refNs = (e.renderCompletedNs > 0) ? e.renderCompletedNs : e.uploadTimeNs;
            if (refNs > 0 && nowNs >= refNs) {
                m_lifetime.sumCompleteToDisplayMs += (nowNs - refNs) / 1e6;
                m_lifetime.completeToDisplaySamples++;
            }
        } else {
            if (becomingReused2) m_lifetime.uniqueReused2Plus++;
            if (becomingCrossLevel) {
                e.everReusedCrossLevel = true;
                if (e.wasStaleAtUpload) m_lifetime.staleReusedCrossLevel++;
            }
        }
    }
    e.displayCount++;
}

PdfViewItem::TileLifetimeStats PdfViewItem::getTileLifetimeStats() const {
    QMutexLocker lk(&m_statsMu);
    TileLifetimeStats s = m_lifetime;
    /* Include currently resident never-displayed tiles in the snapshot */
    for (auto it = m_gpuPool.constBegin(); it != m_gpuPool.constEnd(); ++it) {
        if (!it.value().everDisplayed) {
            s.uniqueNeverDisplayed++;
            if (it.value().wasStaleAtUpload) s.staleNeverDisplayed++;
        }
    }
    return s;
}

PdfViewItem::ResQualityStats PdfViewItem::getResQualityStats() const {
    QMutexLocker lk(&m_statsMu);
    return m_resQuality;
}

void PdfViewItem::resetResQualityStats() {
    QMutexLocker lk(&m_statsMu);
    m_resQuality = ResQualityStats{};
    m_lastFocalEffRatio = 0.0;
    m_lastFocalEffScale = 0.0;
    m_lastFocalLevel = -999;
}

void PdfViewItem::setNavMode(bool navigating) {
    if (m_doc) fv_render_set_nav_mode(m_doc, navigating);
}

void PdfViewItem::getScrollBounds(double *outMaxX, double *outMaxY) const {
    const double vw = width() > 10 ? width() : 900.0;
    const double vh = height() > 10 ? height() : 680.0;
    const double contentW = std::max(vw, m_maxW + kPagePad * 2.0);
    if (outMaxX) *outMaxX = std::max(0.0, contentW - vw);
    if (outMaxY) *outMaxY = std::max(0.0, m_totalH - vh);
}

void PdfViewItem::scrollToAbs(double x, double y) {
    QElapsedTimer t;
    t.start();
    m_velX = x - m_scrollX;
    m_velY = y - m_scrollY;
    m_scrollX = x;
    m_scrollY = y;
    clampScroll();
    m_lastCameraMs.store(t.nsecsElapsed() / 1e6);
    update();
}

void PdfViewItem::getPageSizePt(int page, double *outW, double *outH) const {
    if (page < 0 || page >= m_pagePtW.size()) {
        if (outW) *outW = 0.0;
        if (outH) *outH = 0.0;
        return;
    }
    if (outW) *outW = m_pagePtW[page];
    if (outH) *outH = m_pagePtH[page];
}

void PdfViewItem::getPageCenterPt(int page, double *outCx, double *outCy) const {
    double pw = 0.0, ph = 0.0;
    getPageSizePt(page, &pw, &ph);
    if (outCx) *outCx = pw * 0.5;
    if (outCy) *outCy = ph * 0.5;
}

void PdfViewItem::setZoomAnchoredToPagePoint(int page, float newZoom, double ptX, double ptY) {
    if (!m_doc || page < 0 || page >= m_pageY.size()) return;
    QElapsedTimer t;
    t.start();
    newZoom = std::clamp(newZoom, 0.05f, 32.0f);
    m_zoomSettling = true;
    m_zoomTimer.start();
    fv_render_set_nav_mode(m_doc, true);
    m_zoom = newZoom;
    m_pyramidLevel = choosePyramidLevel(m_zoom, m_pyramidLevel);
    rebuildLayout();

    const double vw = width() > 10 ? width() : 900.0;
    const double vh = height() > 10 ? height() : 680.0;
    const double contentW = std::max(vw, m_maxW + kPagePad * 2.0);
    const double pageLeft = (contentW - m_pageW[page]) * 0.5;
    const double docX = pageLeft + ptX * m_zoom;
    const double docY = m_pageY[page] + ptY * m_zoom;
    m_scrollX = docX - vw * 0.5;
    m_scrollY = docY - vh * 0.5;
    clampScroll();
    m_lastCameraMs.store(t.nsecsElapsed() / 1e6);
    emit zoomChanged();
    update();
}

double PdfViewItem::measureAnchorDriftPx(int page, double ptX, double ptY) const {
    if (!m_doc || page < 0 || page >= m_pageY.size()) return 0.0;
    const double vw = width() > 10 ? width() : 900.0;
    const double vh = height() > 10 ? height() : 680.0;
    const double screenX = pageXOrigin(page, vw) + ptX * m_zoom;
    const double screenY = (m_pageY[page] - m_scrollY) + ptY * m_zoom;
    const double dx = screenX - vw * 0.5;
    const double dy = screenY - vh * 0.5;
    return std::sqrt(dx * dx + dy * dy);
}

QString PdfViewItem::backendNameFromWindow(QQuickWindow *win) {
    if (!win || !win->rendererInterface()) return QStringLiteral("unknown");
    switch (win->rendererInterface()->graphicsApi()) {
        case QSGRendererInterface::Vulkan:     return QStringLiteral("Vulkan");
        case QSGRendererInterface::OpenGL:     return QStringLiteral("OpenGL");
        case QSGRendererInterface::Software:   return QStringLiteral("Software");
        case QSGRendererInterface::Direct3D11: return QStringLiteral("D3D11");
        case QSGRendererInterface::Metal:      return QStringLiteral("Metal");
        case QSGRendererInterface::Null:       return QStringLiteral("Null");
        default:                               return QStringLiteral("Unknown");
    }
}

void PdfViewItem::onTileReadyStatic(fv_doc *, int, void *ud) {
    auto *self = static_cast<PdfViewItem *>(ud);
    bool expected = false;
    if (self->m_redrawPending.compare_exchange_strong(expected, true)) {
        QMetaObject::invokeMethod(self, [self]() {
            self->m_redrawPending.store(false);
            self->update();
        }, Qt::QueuedConnection);
    }
}

void PdfViewItem::setStatus(const QString &msg) {
    if (m_statusText != msg) {
        m_statusText = msg;
        emit statusTextChanged();
    }
}

QSGTexture *PdfViewItem::uploadTileToGpu(fv_tile_buf *buf, bool dark,
                                         size_t *outBytes, int *outW, int *outH) {
    if (!buf || !window()) return nullptr;
    const int w = fv_tile_width(buf);
    const int h = fv_tile_height(buf);
    const int stride = fv_tile_stride(buf);
    if (w <= 0 || h <= 0) return nullptr;

    QSGTexture *tex = nullptr;
    if (dark) {
        QImage inv(w, h, QImage::Format_RGBA8888);
        for (int y = 0; y < h; ++y) {
            std::memcpy(inv.scanLine(y),
                        fv_tile_pixels(buf) + static_cast<size_t>(y) * stride,
                        static_cast<size_t>(w) * 4u);
        }
        fv_invert_rgba_buf(inv.bits(), w, h, static_cast<int>(inv.bytesPerLine()));
        tex = window()->createTextureFromImage(inv, QQuickWindow::TextureIsOpaque);
    } else {
        const QImage view(fv_tile_pixels(buf), w, h, stride, QImage::Format_RGBA8888);
        tex = window()->createTextureFromImage(view, QQuickWindow::TextureIsOpaque);
    }

    if (tex) {
        tex->setHorizontalWrapMode(QSGTexture::ClampToEdge);
        tex->setVerticalWrapMode(QSGTexture::ClampToEdge);
        const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        m_uploadBytesTotal.fetch_add(bytes);
        m_uploadCountTotal.fetch_add(1);
        if (outBytes) *outBytes = bytes;
        if (outW) *outW = w;
        if (outH) *outH = h;
    }
    return tex;
}

void PdfViewItem::evictGpuPoolIfNeeded(size_t budgetBytes) {
    uint64_t used = m_gpuUsedBytes.load();
    if (used <= budgetBytes) return;

    struct Cand {
        TileKey key;
        uint64_t lastUsed;
    };
    QVector<Cand> cands;
    cands.reserve(m_gpuPool.size());
    for (auto it = m_gpuPool.constBegin(); it != m_gpuPool.constEnd(); ++it) {
        if (!it.value().usedThisFrame) {
            cands.push_back({it.key(), it.value().lastUsedTick});
        }
    }
    std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) {
        return a.lastUsed < b.lastUsed;
    });

    for (const auto &c : cands) {
        if (used <= budgetBytes) break;
        auto it = m_gpuPool.find(c.key);
        if (it == m_gpuPool.end()) continue;
        if (!it.value().everDisplayed) {
            QMutexLocker lk(&m_statsMu);
            m_lifetime.evictedUnused++;
            if (it.value().wasStaleAtUpload) m_lifetime.staleNeverDisplayed++;
        }
        used -= std::min<uint64_t>(used, it.value().gpuBytes);
        {
            const uint64_t lkey = (static_cast<uint64_t>(static_cast<uint32_t>(it.value().page)) << 32) |
                                  static_cast<uint32_t>(it.value().level + 16);
            auto lt = m_levelTiles.find(lkey);
            if (lt != m_levelTiles.end()) {
                lt.value().removeOne(QPoint(it.value().tx, it.value().ty));
                if (lt.value().isEmpty()) m_levelTiles.erase(lt);
            }
        }
        delete it.value().texture;
        m_gpuPool.erase(it);
        m_evictionsTotal.fetch_add(1);
    }
    m_gpuUsedBytes.store(used);
    m_gpuTileCount.store(static_cast<uint64_t>(m_gpuPool.size()));
}

bool PdfViewItem::openFile(const QString &pathOrUrl, const QString &password) {
    QString local = pathOrUrl;
    if (local.startsWith(QStringLiteral("file://"))) {
        local = QUrl(local).toLocalFile();
    }
    if (local.isEmpty()) return false;

    closeDocument();

    m_cfg = fv_default_config();
    m_cfg.skip_initial_probe = true;
    m_cfg.on_tile_ready = &PdfViewItem::onTileReadyStatic;
    m_cfg.on_tile_ready_ud = this;

    fv_doc *doc = nullptr;
    const QByteArray pBytes = local.toUtf8();
    const QByteArray pwBytes = password.toUtf8();
    const fv_status st = fv_open(pBytes.constData(), password.isEmpty() ? nullptr : pwBytes.constData(), &m_cfg, &doc);
    if (st != FV_OK || !doc) {
        setStatus(QStringLiteral("Open failed: %1").arg(QString::fromUtf8(fv_status_str(st))));
        return false;
    }

    m_doc = doc;
    m_filePath = local;
    m_fileName = QFileInfo(local).fileName();
    m_pageCount = fv_page_count(m_doc);
    m_layerRev = 0;
    m_lastSubmitKey = 0;
    m_currentViewSharp.store(false);
    m_hasAnyVisibleContent.store(false);
    m_baseReady.store(false);
    m_highResSuspended.store(false);

    int savedPage = 0, savedRot = 0;
    float savedZoom = 1.0f;
    bool savedDark = false;
    const bool hasSavedState = fv_state_load(pBytes.constData(), &savedPage, &savedZoom, &savedRot, &savedDark);
    if (hasSavedState) {
        m_currentPage = std::clamp(savedPage, 0, std::max(0, m_pageCount - 1));
        m_zoom = std::clamp(savedZoom, 0.05f, 32.0f);
        m_rotation = savedRot;
        m_darkMode = savedDark;
        emit darkModeChanged();
    } else {
        m_currentPage = 0;
        m_rotation = 0;
        m_zoom = 1.0f;
    }
    m_pyramidLevel = choosePyramidLevel(m_zoom, 0);

    rebuildLayout();
    if (!hasSavedState && m_pageCount > 0 && width() > 100) {
        fitPage();
    } else {
        goToPage(m_currentPage);
    }

    /* Start fast 512px base preview immediately before outline/layers/annots parsing */
    if (m_pageCount > 0) {
        fv_tile_buf *warm = fv_preview_get_or_queue(m_doc, m_currentPage, kFastBaseWidth, m_rotation, m_viewGen);
        if (warm) fv_tile_unref(warm);
    }

    const bool deferMeta = (qEnvironmentVariableIntValue("FOLVO_DEFER_METADATA") != 0 ||
                            !qEnvironmentVariableIsSet("FOLVO_DEFER_METADATA"));
    if (deferMeta) {
        const QString openedPath = m_filePath;
        QTimer::singleShot(0, this, [this, openedPath]() {
            if (!m_doc || m_filePath != openedPath) return;
            refreshOutline();
            refreshLayers();
            refreshAnnots();
            emit documentChanged();
        });
    } else {
        refreshOutline();
        refreshLayers();
        refreshAnnots();
    }
    emit documentChanged();
    emit currentPageChanged();
    emit zoomChanged();
    emit rotationChanged();
    setStatus(QStringLiteral("Opened %1 (%2 pages)").arg(m_fileName).arg(m_pageCount));
    update();
    return true;
}

void PdfViewItem::closeDocument() {
    m_zoomTimer.stop();
    m_zoomSettling = false;
    scheduleGpuClear();
    clearSearch();
    if (m_doc) {
        fv_state_save(m_filePath.toUtf8().constData(), m_currentPage, m_zoom, m_rotation, m_darkMode);
        fv_render_begin_frame(m_doc);
        fv_close(m_doc);
        m_doc = nullptr;
    }
    m_filePath.clear();
    m_fileName.clear();
    m_pageCount = 0;
    m_currentPage = 0;
    m_layerRev = 0;
    m_lastSubmitKey = 0;
    m_geomValid = false;
    m_geomRotation = -1;
    m_currentViewSharp.store(false);
    m_hasAnyVisibleContent.store(false);
    m_baseReady.store(false);
    m_pageY.clear(); m_pageY.squeeze();
    m_pageW.clear(); m_pageW.squeeze();
    m_pageH.clear(); m_pageH.squeeze();
    m_pagePtW.clear(); m_pagePtW.squeeze();
    m_pagePtH.clear(); m_pagePtH.squeeze();
    m_outline.clear();
    m_layers.clear();
    m_annots.clear();
    emit documentChanged();
    emit layersChanged();
    emit annotsChanged();
    update();
}

void PdfViewItem::rebuildLayout() {
    m_totalH = kPagePad * 2.0;
    m_maxW = 100.0;
    if (!m_doc || m_pageCount <= 0) {
        m_pageY.clear();
        m_pageW.clear();
        m_pageH.clear();
        m_pagePtW.clear();
        m_pagePtH.clear();
        m_geomValid = false;
        m_geomRotation = -1;
        return;
    }

    const bool needGeomFetch = (!m_geomValid || m_geomRotation != m_rotation || m_pagePtW.size() != m_pageCount);
    if (needGeomFetch) {
        m_pageY.resize(m_pageCount);
        m_pageW.resize(m_pageCount);
        m_pageH.resize(m_pageCount);
        m_pagePtW.resize(m_pageCount);
        m_pagePtH.resize(m_pageCount);
        const bool swap = (m_rotation == 90 || m_rotation == 270);
        for (int i = 0; i < m_pageCount; ++i) {
            fv_page_geom g{};
            fv_page_geom_get(m_doc, i, &g);
            m_pagePtW[i] = swap ? g.height : g.width;
            m_pagePtH[i] = swap ? g.width : g.height;
        }
        m_geomValid = true;
        m_geomRotation = m_rotation;
    }

    double y = kPagePad;
    for (int i = 0; i < m_pageCount; ++i) {
        const double pw = m_pagePtW[i] * m_zoom;
        const double ph = m_pagePtH[i] * m_zoom;
        m_pageY[i] = y;
        m_pageW[i] = pw;
        m_pageH[i] = ph;
        if (pw > m_maxW) m_maxW = pw;
        y += ph + kPageGap;
    }
    m_totalH = y - kPageGap + kPagePad;
    clampScroll();
}

void PdfViewItem::clampScroll() {
    const double vw = width() > 10 ? width() : 900.0;
    const double vh = height() > 10 ? height() : 680.0;
    const double contentW = std::max(vw, m_maxW + kPagePad * 2.0);
    const double maxX = std::max(0.0, contentW - vw);
    const double maxY = std::max(0.0, m_totalH - vh);
    m_scrollX = std::clamp(m_scrollX, 0.0, maxX);
    m_scrollY = std::clamp(m_scrollY, 0.0, maxY);
}

double PdfViewItem::pageXOrigin(int page, double viewW) const {
    const double contentW = std::max(viewW, m_maxW + kPagePad * 2.0);
    return (contentW - m_pageW[page]) * 0.5 - m_scrollX;
}

int PdfViewItem::findPageAtY(double docY) const {
    if (m_pageY.isEmpty()) return -1;
    int lo = 0, hi = static_cast<int>(m_pageY.size()) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (docY < m_pageY[mid]) hi = mid - 1;
        else if (docY > m_pageY[mid] + m_pageH[mid] + kPageGap) lo = mid + 1;
        else return mid;
    }
    return std::clamp(lo, 0, static_cast<int>(m_pageY.size()) - 1);
}

void PdfViewItem::setCurrentPage(int page) {
    goToPage(page);
}

void PdfViewItem::goToPage(int page0Based) {
    if (!m_doc || m_pageCount <= 0) return;
    page0Based = std::clamp(page0Based, 0, m_pageCount - 1);
    m_currentPage = page0Based;
    m_scrollY = m_pageY[page0Based] - kPagePad * 0.5;
    clampScroll();
    emit currentPageChanged();
    refreshAnnots();
    update();
}

void PdfViewItem::nextPage() { goToPage(m_currentPage + 1); }
void PdfViewItem::prevPage() { goToPage(m_currentPage - 1); }

void PdfViewItem::setZoomAt(float newZoom, double anchorX, double anchorY) {
    newZoom = std::clamp(newZoom, 0.05f, 32.0f);
    if (!m_doc || m_pageY.isEmpty()) {
        m_zoom = newZoom;
        emit zoomChanged();
        return;
    }
    const double vw = width() > 10 ? width() : 900.0;
    const double vh = height() > 10 ? height() : 680.0;
    anchorX = std::clamp(anchorX, 0.0, vw);
    anchorY = std::clamp(anchorY, 0.0, vh);

    const float oldZoom = m_zoom > 0.001f ? m_zoom : 1.0f;
    const double oldDocY = m_scrollY + anchorY;
    const int p = std::clamp(findPageAtY(oldDocY), 0, static_cast<int>(m_pageY.size()) - 1);
    const double oldPx = pageXOrigin(p, vw);
    const double u = (anchorX - oldPx) / oldZoom;
    const double v = (oldDocY - m_pageY[p]) / oldZoom;

    m_zoom = newZoom;
    m_pyramidLevel = choosePyramidLevel(m_zoom, m_pyramidLevel);
    rebuildLayout();

    const double newDocY = m_pageY[p] + v * newZoom;
    const double contentW = std::max(vw, m_maxW + kPagePad * 2.0);
    const double newPageLeft = (contentW - m_pageW[p]) * 0.5;
    const double newDocX = newPageLeft + u * newZoom;
    m_scrollY = newDocY - anchorY;
    m_scrollX = newDocX - anchorX;
    clampScroll();
    emit zoomChanged();
    update();
}

void PdfViewItem::setZoomImmediate(float newZoom, double anchorX, double anchorY) {
    QElapsedTimer t;
    t.start();
    m_zoomSettling = false;
    m_zoomTimer.stop();
    if (m_doc) fv_render_set_nav_mode(m_doc, false);
    setZoomAt(newZoom, anchorX, anchorY);
    m_lastCameraMs.store(t.nsecsElapsed() / 1e6);
}

void PdfViewItem::zoomByAt(double factor, double anchorX, double anchorY) {
    QElapsedTimer t;
    t.start();
    m_zoomSettling = true;
    m_zoomTimer.start();
    if (m_doc) fv_render_set_nav_mode(m_doc, true);
    setZoomAt(static_cast<float>(m_zoom * factor), anchorX, anchorY);
    m_lastCameraMs.store(t.nsecsElapsed() / 1e6);
}

void PdfViewItem::onZoomSettled() {
    m_zoomSettling = false;
    if (m_doc) fv_render_set_nav_mode(m_doc, false);
    update();
}

void PdfViewItem::zoomIn() { zoomByAt(1.18, width() * 0.5, height() * 0.5); }
void PdfViewItem::zoomOut() { zoomByAt(1.0 / 1.18, width() * 0.5, height() * 0.5); }

void PdfViewItem::fitWidth() {
    if (!m_doc || m_pageCount <= 0) return;
    fv_page_geom g{};
    fv_page_geom_get(m_doc, m_currentPage, &g);
    const float pw = (m_rotation == 90 || m_rotation == 270) ? g.height : g.width;
    if (pw > 1.0f) setZoomImmediate(static_cast<float>((width() - kPagePad * 2.5) / pw), width() * 0.5, height() * 0.5);
}

void PdfViewItem::fitPage() {
    if (!m_doc || m_pageCount <= 0) return;
    fv_page_geom g{};
    fv_page_geom_get(m_doc, m_currentPage, &g);
    const bool sw = (m_rotation == 90 || m_rotation == 270);
    const float pw = sw ? g.height : g.width;
    const float ph = sw ? g.width : g.height;
    const float zx = static_cast<float>((width() - kPagePad * 2.5) / pw);
    const float zy = static_cast<float>((height() - kPagePad * 2.0) / ph);
    setZoomImmediate(std::min(zx, zy), width() * 0.5, height() * 0.5);
}

void PdfViewItem::rotateCW() {
    m_rotation = (m_rotation + 90) % 360;
    ++m_layerRev;
    scheduleGpuClear();
    rebuildLayout();
    emit rotationChanged();
    update();
}

void PdfViewItem::rotateCCW() {
    m_rotation = (m_rotation + 270) % 360;
    ++m_layerRev;
    scheduleGpuClear();
    rebuildLayout();
    emit rotationChanged();
    update();
}

void PdfViewItem::setDarkMode(bool dark) {
    if (m_darkMode == dark) return;
    m_darkMode = dark;
    emit darkModeChanged();
    update();
}

void PdfViewItem::setShowPerf(bool show) {
    if (m_showPerf == show) return;
    m_showPerf = show;
    if (show) { updatePerfHud(); m_perfTimer.start(); }
    else { m_perfTimer.stop(); m_perfText.clear(); emit perfTextChanged(); }
    emit showPerfChanged();
}

void PdfViewItem::updatePerfHud() {
    if (!m_doc || !m_showPerf) return;
    fv_perf_stats ps{};
    fv_get_perf_stats(m_doc, &ps);
    const double gpuMB = m_gpuUsedBytes.load() / (1024.0 * 1024.0);
    const double baseMB = m_baseUsedBytes.load() / (1024.0 * 1024.0);
    m_perfText = QStringLiteral("%1 | L%2 | base %3MB | tiles %4/%5MB (%6t) | cov %7% (nat %8%) | %9ms | q=%10")
                     .arg(m_activeBackend)
                     .arg(m_pyramidLevel)
                     .arg(baseMB, 0, 'f', 1)
                     .arg(gpuMB, 0, 'f', 1)
                     .arg(m_gpuBudgetMB)
                     .arg(m_gpuTileCount.load())
                     .arg(m_lastValidCoveragePct.load(), 0, 'f', 0)
                     .arg(m_lastSharpCoveragePct.load(), 0, 'f', 0)
                     .arg(m_lastFrameMs.load(), 0, 'f', 2)
                     .arg(ps.queue_depth);
    emit perfTextChanged();
}

void PdfViewItem::saveIncremental() {
    if (!m_doc) return;
    double ms = 0.0;
    const fv_status st = fv_can_save_incremental(m_doc)
        ? fv_save_incremental(m_doc, &ms)
        : fv_save_as(m_doc, m_filePath.toUtf8().constData(), false, false, &ms);
    if (st == FV_OK) setStatus(QStringLiteral("Saved in %1 ms").arg(ms, 0, 'f', 1));
    else setStatus(QStringLiteral("Save failed: %1").arg(QString::fromUtf8(fv_last_error(m_doc))));
}

static void collectOutline(const fv_outline_item *items, int count, int depth, QVariantList &out) {
    for (int i = 0; i < count; ++i) {
        QVariantMap m;
        m[QStringLiteral("title")] = QString::fromUtf8(items[i].title ? items[i].title : "");
        m[QStringLiteral("page")] = items[i].page_index;
        m[QStringLiteral("depth")] = depth;
        out.append(m);
        if (items[i].children && items[i].child_count > 0) {
            collectOutline(items[i].children, items[i].child_count, depth + 1, out);
        }
    }
}

void PdfViewItem::refreshOutline() {
    m_outline.clear();
    if (!m_doc) return;
    fv_outline_item *ol = nullptr;
    int n = 0;
    if (fv_get_outline(m_doc, &ol, &n) == FV_OK && n > 0) {
        collectOutline(ol, n, 0, m_outline);
        fv_free_outline(ol, n);
    }
}

void PdfViewItem::refreshLayers() {
    m_layers.clear();
    if (!m_doc) { emit layersChanged(); return; }
    fv_layer_info *list = nullptr;
    int n = 0;
    if (fv_get_layers(m_doc, &list, &n) == FV_OK && n > 0) {
        for (int i = 0; i < n; ++i) {
            QVariantMap m;
            m[QStringLiteral("id")] = list[i].id;
            m[QStringLiteral("name")] = QString::fromUtf8(list[i].name ? list[i].name : "(unnamed)");
            m[QStringLiteral("enabled")] = list[i].enabled;
            m_layers.append(m);
        }
        fv_free_layers(list, n);
    }
    emit layersChanged();
}

void PdfViewItem::toggleLayer(int layerId, bool enabled) {
    if (!m_doc) return;
    uint64_t rev = 0, hash = 0;
    if (fv_layer_set_enabled(m_doc, layerId, enabled, &rev, &hash) == FV_OK) {
        /* Content invalidation: bump m_layerRev, DO NOT blank out existing base textures
         * until replacements for the new revision are GPU-ready! */
        m_layerRev = rev;
        for (auto &v : m_layers) {
            auto m = v.toMap();
            if (m[QStringLiteral("id")].toInt() == layerId) {
                m[QStringLiteral("enabled")] = enabled;
                v = m;
                break;
            }
        }
        emit layersChanged();
        setStatus(QStringLiteral("Layer #%1 %2 (rev %3)").arg(layerId).arg(enabled ? "ON" : "OFF").arg(rev));
        update();
    }
}

void PdfViewItem::refreshAnnots() {
    m_annots.clear();
    if (!m_doc) { emit annotsChanged(); return; }
    fv_annot_info *list = nullptr;
    int n = 0;
    if (fv_get_annots(m_doc, m_currentPage, &list, &n) == FV_OK && n > 0) {
        for (int i = 0; i < n; ++i) {
            QVariantMap m;
            m[QStringLiteral("index")] = list[i].index;
            m[QStringLiteral("contents")] = QString::fromUtf8(list[i].contents ? list[i].contents : "(no text)");
            m_annots.append(m);
        }
        fv_free_annots(list, n);
    }
    emit annotsChanged();
}

void PdfViewItem::deleteAnnot(int annotIndex) {
    if (!m_doc) return;
    fv_annot_delete(m_doc, m_currentPage, annotIndex);
    ++m_layerRev;
    refreshAnnots();
    update();
}

void PdfViewItem::runSearch(const QString &query, bool backward) {
    if (!m_doc) return;
    if (query.isEmpty()) { clearSearch(); return; }
    if (query == m_lastSearch && !m_searchHits.isEmpty()) {
        m_searchIdx = backward
            ? (m_searchIdx - 1 + m_searchHits.size()) % m_searchHits.size()
            : (m_searchIdx + 1) % m_searchHits.size();
        m_searchStatus = QStringLiteral("%1 / %2").arg(m_searchIdx + 1).arg(m_searchHits.size());
        emit searchChanged();
        goToPage(m_searchHits[m_searchIdx].page);
        return;
    }
    clearSearch();
    m_lastSearch = query;
    fv_search_results res{};
    fv_search_all(m_doc, query.toUtf8().constData(), false, 1000, &res);
    for (int i = 0; i < res.count; ++i) m_searchHits.push_back(res.hits[i]);
    fv_free_search_results(&res);
    if (!m_searchHits.isEmpty()) {
        m_searchIdx = 0;
        m_searchStatus = QStringLiteral("1 / %1").arg(m_searchHits.size());
        goToPage(m_searchHits[0].page);
    } else {
        m_searchStatus = QStringLiteral("0 hits");
    }
    emit searchChanged();
    update();
}

void PdfViewItem::clearSearch() {
    m_searchHits.clear();
    m_searchIdx = -1;
    m_lastSearch.clear();
    m_searchStatus.clear();
    emit searchChanged();
    update();
}

void PdfViewItem::panBy(double dx, double dy) {
    QElapsedTimer t;
    t.start();
    m_velX = dx;
    m_velY = dy;
    m_scrollX += dx;
    m_scrollY += dy;
    clampScroll();
    m_lastCameraMs.store(t.nsecsElapsed() / 1e6);
    update();
}

void PdfViewItem::ocrCurrentPage() {
    if (!m_doc) return;
    char *txt = nullptr;
    size_t len = 0;
    if (fv_ocr_page(m_doc, m_currentPage, 250, "eng", &txt, &len) == FV_OK && txt) {
        if (auto *cb = QGuiApplication::clipboard()) cb->setText(QString::fromUtf8(txt, static_cast<int>(len)));
        setStatus(QStringLiteral("OCR copied page %1 (%2 chars)").arg(m_currentPage + 1).arg(len));
        std::free(txt);
    } else {
        setStatus(QStringLiteral("OCR failed on page %1").arg(m_currentPage + 1));
    }
}

void PdfViewItem::deleteCurrentPage() {
    if (!m_doc) return;
    if (fv_edit_delete_page(m_doc, m_currentPage) == FV_OK) {
        m_pageCount = fv_page_count(m_doc);
        m_currentPage = std::clamp(m_currentPage, 0, std::max(0, m_pageCount - 1));
        ++m_layerRev;
        scheduleGpuClear();
        rebuildLayout();
        emit documentChanged();
        emit currentPageChanged();
        update();
    }
}

void PdfViewItem::duplicateCurrentPage() {
    if (!m_doc) return;
    if (fv_edit_duplicate_page(m_doc, m_currentPage, nullptr) == FV_OK) {
        m_pageCount = fv_page_count(m_doc);
        ++m_layerRev;
        scheduleGpuClear();
        rebuildLayout();
        emit documentChanged();
        update();
    }
}

void PdfViewItem::insertBlankPage() {
    if (!m_doc) return;
    if (fv_edit_insert_blank(m_doc, m_currentPage + 1, 612, 792) == FV_OK) {
        m_pageCount = fv_page_count(m_doc);
        ++m_layerRev;
        scheduleGpuClear();
        rebuildLayout();
        emit documentChanged();
        update();
    }
}

void PdfViewItem::geometryChange(const QRectF &newGeo, const QRectF &oldGeo) {
    QQuickItem::geometryChange(newGeo, oldGeo);
    if (m_doc && newGeo.size() != oldGeo.size()) {
        clampScroll();
        update();
    }
}

void PdfViewItem::hoverMoveEvent(QHoverEvent *event) {
    m_lastMouse = event->position();
}

void PdfViewItem::wheelEvent(QWheelEvent *event) {
    const double dy = event->angleDelta().y() / 120.0;
    const double dx = event->angleDelta().x() / 120.0;
    if (event->modifiers() & Qt::ControlModifier) {
        const double factor = std::clamp(std::pow(1.14, dy), 0.7, 1.45);
        zoomByAt(factor, event->position().x(), event->position().y());
    } else {
        panBy(-dx * 64.0, -dy * 72.0);
    }
    event->accept();
}

void PdfViewItem::mousePressEvent(QMouseEvent *event) {
    m_lastMouse = event->position();
    if (event->button() == Qt::LeftButton || event->button() == Qt::MiddleButton) {
        m_panning = true;
        m_panStart = event->position();
        m_panStartScrollX = m_scrollX;
        m_panStartScrollY = m_scrollY;
        if (m_doc) fv_render_set_nav_mode(m_doc, true);
        event->accept();
    }
}

void PdfViewItem::mouseMoveEvent(QMouseEvent *event) {
    m_lastMouse = event->position();
    if (m_panning) {
        const QPointF delta = event->position() - m_panStart;
        const double nx = m_panStartScrollX - delta.x();
        const double ny = m_panStartScrollY - delta.y();
        m_velX = nx - m_scrollX;
        m_velY = ny - m_scrollY;
        m_scrollX = nx;
        m_scrollY = ny;
        clampScroll();
        update();
        event->accept();
    }
}

void PdfViewItem::mouseReleaseEvent(QMouseEvent *event) {
    m_panning = false;
    m_velX = 0.0;
    m_velY = 0.0;
    if (m_doc) fv_render_set_nav_mode(m_doc, false);
    event->accept();
}

/* ── Seamless Image-Viewer GPU Scene Graph Renderer ─────────────── */
QSGNode *PdfViewItem::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) {
    QElapsedTimer frameTimer;
    frameTimer.start();

    auto *root = oldNode ? static_cast<SceneRoot *>(oldNode) : new SceneRoot();
    if (window()) {
        m_activeBackend = backendNameFromWindow(window());
        if (m_gpuDevice == QStringLiteral("unknown")) {
            if (m_activeBackend == QStringLiteral("OpenGL")) {
                if (auto *ctx = QOpenGLContext::currentContext()) {
                    if (auto *fn = ctx->functions()) {
                        const auto *ren = reinterpret_cast<const char *>(fn->glGetString(GL_RENDERER));
                        const auto *ven = reinterpret_cast<const char *>(fn->glGetString(GL_VENDOR));
                        if (ren && *ren) {
                            m_gpuDevice = (ven && *ven)
                                ? QStringLiteral("%1 (%2)").arg(QString::fromUtf8(ren), QString::fromUtf8(ven))
                                : QString::fromUtf8(ren);
                        }
                    }
                }
            } else if (m_activeBackend == QStringLiteral("Vulkan")) {
                m_gpuDevice = queryVulkanDeviceName();
            } else if (m_activeBackend == QStringLiteral("Software")) {
                m_gpuDevice = QStringLiteral("Qt Quick 2D Software Renderer");
            }
        }
    }

    if (m_clearGpuPending.exchange(false)) {
        root->clearAllPages();
        clearGpuPoolImmediate();
    }

    const double vw = width();
    const double vh = height();
    if (vw <= 1.0 || vh <= 1.0) return root;

    root->bg->setRect(QRectF(0, 0, vw, vh));
    root->bg->setColor(m_darkMode ? QColor(20, 23, 28) : QColor(42, 46, 54));

    if (!m_doc || m_pageY.isEmpty() || !window()) {
        root->clearAllPages();
        m_currentViewSharp.store(false);
        m_hasAnyVisibleContent.store(false);
        m_lastValidCoveragePct.store(0.0);
        m_lastSharpCoveragePct.store(0.0);
        m_lastFallbackCoveragePct.store(0.0);
        return root;
    }

    for (auto &entry : m_gpuPool) entry.usedThisFrame = false;
    const uint64_t tick = ++m_tick;

    const double vy0 = m_scrollY;
    const double vy1 = vy0 + vh;
    const int firstP = std::clamp(findPageAtY(vy0 - 40.0), 0, static_cast<int>(m_pageY.size()) - 1);
    const int lastP = std::clamp(findPageAtY(vy1 + 40.0), 0, static_cast<int>(m_pageY.size()) - 1);

    const int centerP = findPageAtY(vy0 + vh * 0.4);
    if (centerP >= 0 && centerP != m_currentPage) {
        m_currentPage = centerP;
        emit currentPageChanged();
        refreshAnnots();
    }

    const int ts = m_tileSize;
    const int pyrLevel = choosePyramidLevel(m_zoom, m_pyramidLevel);
    m_pyramidLevel = pyrLevel;
    const float pyrScale = pyramidScaleForLevel(pyrLevel);
    const int pyrScaleQ = quantizeScale(pyrScale);
    const bool suspended = m_highResSuspended.load();
    const bool inMotion = m_zoomSettling || m_panning;

    /* Separate content invalidation (m_layerRev) from camera generation (m_viewGen) */
    if (!suspended) {
        const uint64_t submitKey = hashSubmitState(firstP, lastP, pyrScaleQ, m_rotation, m_layerRev,
                                                   static_cast<int>(m_scrollX / 256.0),
                                                   static_cast<int>(m_scrollY / 256.0),
                                                   inMotion ? 1 : 0, 0);
        if (submitKey != m_lastSubmitKey) {
            m_viewGen = fv_render_begin_frame(m_doc);
            m_lastSubmitKey = submitKey;
        }
    }

    QVector<int> visiblePages;
    visiblePages.reserve(lastP - firstP + 1);
    bool allVisibleSharp = true;
    bool allVisibleBaseReady = true;
    double visiblePageArea = 0.0;
    double validCoveredArea = 0.0;
    double nativeCoveredArea = 0.0;
    double texturedArea = 0.0;

    for (int p = firstP; p <= lastP; ++p) {
        visiblePages.push_back(p);
        PageNodes &pn = root->ensurePage(p);

        const double px = pageXOrigin(p, vw);
        const double pyDoc = m_pageY[p];
        const double py = pyDoc - vy0;
        const double ptW = m_pagePtW[p];
        const double ptH = m_pagePtH[p];

        /* Pure GPU Scene Graph Transform: page-point space -> viewport pixels */
        QMatrix4x4 mat;
        mat.translate(static_cast<float>(px), static_cast<float>(py), 0.0f);
        mat.scale(m_zoom, m_zoom, 1.0f);
        pn.root->setMatrix(mat);

        if (pn.lastZoom != m_zoom || pn.lastDark != m_darkMode) {
            const double shadowOff = 3.5 / std::max(0.05f, m_zoom);
            pn.shadow->setRect(QRectF(shadowOff, shadowOff, ptW, ptH));
            pn.paper->setRect(QRectF(0.0, 0.0, ptW, ptH));
            pn.paper->setColor(m_darkMode ? QColor(22, 25, 31) : QColor(255, 255, 255));
            pn.lastZoom = m_zoom;
            pn.lastDark = m_darkMode;
        }

        /* Visible PDF page rectangle in page-point coordinates (EXCLUDES area outside page) */
        const double vx0Pt = std::max(0.0, (0.0 - px) / m_zoom);
        const double vx1Pt = std::min(ptW, (vw - px) / m_zoom);
        const double vy0Pt = std::max(0.0, (vy0 - pyDoc) / m_zoom);
        const double vy1Pt = std::min(ptH, (vy1 - pyDoc) / m_zoom);
        const double pageVisA = (vx1Pt > vx0Pt && vy1Pt > vy0Pt) ? (vx1Pt - vx0Pt) * (vy1Pt - vy0Pt) : 0.0;
        visiblePageArea += pageVisA;

        /* ── PHASE 1: Permanent GPU-resident base representation ─────────────
         * Always present underneath higher-resolution pyramid layers.
         * Progressive upgrade: fast 512px -> sharp 1280px.
         * Never deleted before replacement for new m_layerRev is GPU-ready! */
        BaseKey bkey{p, m_rotation, m_darkMode};
        auto bit = m_basePool.find(bkey);
        const bool needFast = (bit == m_basePool.end() || !bit.value().texture || bit.value().contentRev != m_layerRev);
        static const bool s_reuseBaseAsSharp =
            (!qEnvironmentVariableIsSet("FOLVO_REUSE_BASE_AS_SHARP") ||
             qEnvironmentVariableIntValue("FOLVO_REUSE_BASE_AS_SHARP") != 0);
        const bool needHi = (bit != m_basePool.end() && bit.value().texture &&
                             (bit.value().contentRev != m_layerRev ||
                              (bit.value().targetW < kHiBaseWidth &&
                               (!s_reuseBaseAsSharp || ptW * m_zoom > kFastBaseWidth * 1.08))));

        if (needFast) {
            fv_tile_buf *prev = fv_preview_get_or_queue(m_doc, p, kFastBaseWidth, m_rotation, m_viewGen);
            if (prev) {
                size_t bytes = 0;
                int w = 0, h = 0;
                QSGTexture *tex = uploadTileToGpu(prev, m_darkMode, &bytes, &w, &h);
                fv_tile_unref(prev);
                if (tex) {
                    uint64_t bUsed = m_baseUsedBytes.load();
                    if (bit != m_basePool.end() && bit.value().texture) {
                        bUsed -= std::min<uint64_t>(bUsed, bit.value().gpuBytes);
                        delete bit.value().texture;
                    }
                    BaseEntry be{tex, bytes, kFastBaseWidth, w, h, m_layerRev, m_darkMode};
                    bit = m_basePool.insert(bkey, be);
                    m_baseUsedBytes.store(bUsed + bytes);
                }
            }
        }
        if (!suspended && needHi && bit != m_basePool.end() && bit.value().texture) {
            fv_tile_buf *prevHi = fv_preview_get_or_queue(m_doc, p, kHiBaseWidth, m_rotation, m_viewGen);
            if (prevHi) {
                size_t bytes = 0;
                int w = 0, h = 0;
                QSGTexture *tex = uploadTileToGpu(prevHi, m_darkMode, &bytes, &w, &h);
                fv_tile_unref(prevHi);
                if (tex) {
                    uint64_t bUsed = m_baseUsedBytes.load();
                    if (bit.value().texture) {
                        bUsed -= std::min<uint64_t>(bUsed, bit.value().gpuBytes);
                        delete bit.value().texture;
                    }
                    bit.value() = BaseEntry{tex, bytes, kHiBaseWidth, w, h, m_layerRev, m_darkMode};
                    m_baseUsedBytes.store(bUsed + bytes);
                }
            }
        }

        const bool hasBase = (bit != m_basePool.end() && bit.value().texture != nullptr);
        root->setBaseTexture(pn, hasBase ? bit.value().texture : nullptr, ptW, ptH);
        if (!hasBase) allVisibleBaseReady = false;
        if (hasBase) texturedArea += pageVisA;

        /* Tile bounds at the active sqrt(2) pyramid level */
        const double pyrPw = ptW * pyrScale;
        const double pyrPh = ptH * pyrScale;
        const int txN = std::max(1, static_cast<int>(std::ceil(pyrPw / ts)));
        const int tyN = std::max(1, static_cast<int>(std::ceil(pyrPh / ts)));
        const int vtx0 = std::clamp(static_cast<int>(std::floor(vx0Pt * pyrScale / ts)), 0, txN - 1);
        const int vtx1 = std::clamp(static_cast<int>(std::floor((vx1Pt - 0.001) * pyrScale / ts)), 0, txN - 1);
        const int vty0 = std::clamp(static_cast<int>(std::floor(vy0Pt * pyrScale / ts)), 0, tyN - 1);
        const int vty1 = std::clamp(static_cast<int>(std::floor((vy1Pt - 0.001) * pyrScale / ts)), 0, tyN - 1);

        /* Zero-churn transform fast path for 180Hz+ pan/zoom */
        const uint64_t nodeKey = hashSubmitState(
            p, m_searchIdx, pyrScaleQ, m_rotation,
            m_layerRev ^ (m_darkMode ? 0x9e3779b9ULL : 0ULL) ^
                static_cast<uint64_t>(m_searchHits.size()) ^ (suspended ? 0x55aaULL : 0ULL),
            vtx0, vty0, vtx1, vty1);
        if (pn.nodesValid && pn.lastNodeKey == nodeKey && pn.lastHasBase == hasBase &&
            (pn.lastAllExact || suspended)) {
        const uint64_t nowNs = steadyNowNs();
            bool allStillResident = true;
            for (const auto &pk : pn.pinnedKeys) {
                auto pit = m_gpuPool.find(pk);
                if (pit != m_gpuPool.end()) {
                    pit.value().usedThisFrame = true;
                    pit.value().lastUsedTick = tick;
                    m_gpuHitsTotal.fetch_add(1);
                    markTileDisplayed(pit.value(), pyrLevel, nowNs);
                } else {
                    allStillResident = false;
                    break;
                }
            }
            if (allStillResident) {
                if (hasBase) validCoveredArea += pageVisA;
                if (pn.lastSharp) nativeCoveredArea += pageVisA;
                else allVisibleSharp = false;
                continue;
            }
        }

        SceneRoot::clearChildren(pn.exactLayer);
        SceneRoot::clearChildren(pn.fallbackLayer);
        pn.pinnedKeys.clear();

        /* ── BUILD 6: Per-region multi-level hierarchical fallback (ZERO extra renders) ──
         * Uses cached m_pageLevels[p] instead of scanning full m_gpuPool every frame.
         * Sorted order: closest higher-res levels first (crisp downscale), then finest lower-res. */
        const double baseEffScale = (hasBase && bit.value().width > 0 && ptW > 1.0)
                                        ? (static_cast<double>(bit.value().width) / ptW)
                                        : 0.0;
        QVector<int> fbLevels;
        const auto lit = m_pageLevels.constFind(p);
        if (lit != m_pageLevels.constEnd()) {
            QVector<int> hiLvls, loLvls;
            for (int lv : lit.value()) {
                if (lv > pyrLevel) hiLvls.push_back(lv);
                else if (lv < pyrLevel) loLvls.push_back(lv);
            }
            std::sort(hiLvls.begin(), hiLvls.end());                                      /* ascending: closest higher-res first */
            std::sort(loLvls.begin(), loLvls.end(), std::greater<int>());                 /* descending: finest lower-res first */
            fbLevels = hiLvls;
            fbLevels += loLvls;
        }
        const uint64_t fbNowNs = steadyNowNs();

        /* ── PHASE 3: Target pyramid level tiles + continuous refinement in motion ── */
        const double focusXPt = (m_lastMouse.x() > 1.0 && m_lastMouse.x() < vw)
                                    ? ((m_lastMouse.x() - px) / m_zoom)
                                    : ((vx0Pt + vx1Pt) * 0.5);
        const double focusYPt = (m_lastMouse.y() > 1.0 && m_lastMouse.y() < vh)
                                    ? ((m_lastMouse.y() - py) / m_zoom)
                                    : ((vy0Pt + vy1Pt) * 0.5);
        const double predXPt = focusXPt + (m_velX / std::max(0.05f, m_zoom)) * 0.5;
        const double predYPt = focusYPt + (m_velY / std::max(0.05f, m_zoom)) * 0.5;
        const int focusTx = static_cast<int>(std::floor(predXPt * pyrScale / ts));
        const int focusTy = static_cast<int>(std::floor(predYPt * pyrScale / ts));

        /* Central 40% focal rect in page-point space */
        const double focW = (vx1Pt - vx0Pt) * 0.40;
        const double focH = (vy1Pt - vy0Pt) * 0.40;
        const double focX0 = (vx0Pt + vx1Pt - focW) * 0.5;
        const double focX1 = focX0 + focW;
        const double focY0 = (vy0Pt + vy1Pt - focH) * 0.5;
        const double focY1 = focY0 + focH;

        const bool useExactFilter = (!inMotion && std::fabs(pyrScale - m_zoom) / std::max(0.01f, m_zoom) < 0.02f);
        int submittedThisFrame = 0;
        uint64_t fallbackLookupsThisFrame = 0;
        uint64_t uploadsThisFrame = 0;
        bool anyMissing = false;
        double pageNativeA = 0.0;
        double vpWeightedScale = 0.0;
        double vpWeightedArea = 0.0;
        double focWeightedScale = 0.0;
        double focWeightedArea = 0.0;
        QSet<TileKey> appendedFallbacks;

        int wMaxCap = 2, wNavCap = 1, wCurCap = 1;
        getWorkerCaps(&wMaxCap, &wNavCap, &wCurCap);
        const int curQueueDepth = inMotion ? pendingQueueDepth() : 0;
        const int motionQueueLimit = std::max(2, wMaxCap * 2);

        auto findBestFallbackForCell = [&](double rx0, double ry0, double rx1, double ry1,
                                           double *outCellScale, bool appendNodes) {
            double bestCellS = baseEffScale;
            bool foundAny = false;
            for (int fl : fbLevels) {
                const float fScale = pyramidScaleForLevel(fl);
                const int fScaleQ = quantizeScale(fScale);
                const int ftxN = std::max(1, static_cast<int>(std::ceil(ptW * fScale / ts)));
                const int ftyN = std::max(1, static_cast<int>(std::ceil(ptH * fScale / ts)));
                const int fx0 = std::clamp(static_cast<int>(std::floor(rx0 * fScale / ts)), 0, ftxN - 1);
                const int fx1 = std::clamp(static_cast<int>(std::floor((rx1 - 0.001) * fScale / ts)), 0, ftxN - 1);
                const int fy0 = std::clamp(static_cast<int>(std::floor(ry0 * fScale / ts)), 0, ftyN - 1);
                const int fy1 = std::clamp(static_cast<int>(std::floor((ry1 - 0.001) * fScale / ts)), 0, ftyN - 1);
                const int64_t totalNeeded = static_cast<int64_t>(fx1 - fx0 + 1) * static_cast<int64_t>(fy1 - fy0 + 1);
                int hitCount = 0;

                auto handleFallbackTile = [&](int ftx, int fty) {
                    fallbackLookupsThisFrame++;
                    TileKey fkey{p, m_rotation, fScaleQ, ftx, fty, m_layerRev, m_darkMode};
                    auto fit = m_gpuPool.find(fkey);
                    if (fit == m_gpuPool.end() || !fit.value().texture) return;
                    hitCount++;
                    auto &fe = fit.value();
                    if (!foundAny || fe.scale > bestCellS) bestCellS = fe.scale;
                    foundAny = true;
                    if (appendNodes) {
                        fe.usedThisFrame = true;
                        fe.lastUsedTick = tick;
                        markTileDisplayed(fe, pyrLevel, fbNowNs);
                        if (!appendedFallbacks.contains(fkey)) {
                            appendedFallbacks.insert(fkey);
                            const double dxPt = (ftx * ts) / static_cast<double>(fe.scale);
                            const double dyPt = (fty * ts) / static_cast<double>(fe.scale);
                            const double dwPt = fe.width / static_cast<double>(fe.scale);
                            const double dhPt = fe.height / static_cast<double>(fe.scale);
                            auto *node = new QSGSimpleTextureNode();
                            node->setTexture(fe.texture);
                            node->setOwnsTexture(false);
                            node->setFiltering(QSGTexture::Linear);
                            node->setRect(QRectF(dxPt, dyPt, dwPt, dhPt));
                            pn.fallbackLayer->appendChildNode(node);
                            pn.pinnedKeys.push_back(fkey);
                            const double ix0 = std::max(vx0Pt, dxPt);
                            const double ix1 = std::min(vx1Pt, dxPt + dwPt);
                            const double iy0 = std::max(vy0Pt, dyPt);
                            const double iy1 = std::min(vy1Pt, dyPt + dhPt);
                            if (ix1 > ix0 && iy1 > iy0) texturedArea += (ix1 - ix0) * (iy1 - iy0);
                        }
                    }
                };

                const uint64_t lkey = (static_cast<uint64_t>(static_cast<uint32_t>(p)) << 32) |
                                      static_cast<uint32_t>(fl + 16);
                const auto ltit = m_levelTiles.constFind(lkey);
                if (ltit != m_levelTiles.constEnd() && totalNeeded > 16 &&
                    static_cast<int64_t>(ltit.value().size()) < totalNeeded) {
                    /* Sparse resident-tile scan: O(cached tiles at level) instead of empty L10 grid! */
                    for (const QPoint &pt : ltit.value()) {
                        const int ftx = pt.x();
                        const int fty = pt.y();
                        if (ftx < fx0 || ftx > fx1 || fty < fy0 || fty > fy1) continue;
                        handleFallbackTile(ftx, fty);
                    }
                } else {
                    for (int fty = fy0; fty <= fy1; ++fty) {
                        for (int ftx = fx0; ftx <= fx1; ++ftx) {
                            handleFallbackTile(ftx, fty);
                        }
                    }
                }
                /* If this level fully covers the missing cell, stop walking coarser levels */
                if (totalNeeded > 0 && static_cast<int64_t>(hitCount) == totalNeeded) break;
            }
            if (outCellScale) *outCellScale = bestCellS;
        };

        static const bool s_skipCoveredTiles =
            (!qEnvironmentVariableIsSet("FOLVO_SKIP_COVERED_TILES") ||
             qEnvironmentVariableIntValue("FOLVO_SKIP_COVERED_TILES") != 0);

        /* Sequence A: If GPU-ready base already meets or exceeds viewport resolution (e.g. fit-page
         * on ordinary documents), reuse it as both base AND sharp representation — avoiding 2-3x
         * redundant full-page rasterization on open. */
        if (s_reuseBaseAsSharp && hasBase && bit.value().contentRev == m_layerRev &&
            baseEffScale >= m_zoom * 0.96 && !m_panning) {
            validCoveredArea += pageVisA;
            nativeCoveredArea += pageVisA;
            m_lastFallbackLookups.store(0);
            m_lastFrameUploads.store(0);
            SceneRoot::clearChildren(pn.searchLayer);
            for (int i = 0; i < m_searchHits.size(); ++i) {
                if (m_searchHits[i].page != p) continue;
                const fv_rect r = m_searchHits[i].rect;
                const QColor col = (i == m_searchIdx) ? QColor(255, 122, 20, 120) : QColor(255, 224, 38, 95);
                pn.searchLayer->appendChildNode(new QSGSimpleRectNode(
                    QRectF(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0), col));
            }
            pn.lastNodeKey = nodeKey;
            pn.lastAllExact = true;
            pn.lastMotion = inMotion;
            pn.lastSharp = true;
            pn.lastHasBase = hasBase;
            pn.nodesValid = true;
            continue;
        }

        for (int ty = vty0; ty <= vty1; ++ty) {
            for (int tx = vtx0; tx <= vtx1; ++tx) {
                const double cellX0 = (tx * ts) / static_cast<double>(pyrScale);
                const double cellY0 = (ty * ts) / static_cast<double>(pyrScale);
                const double cellX1 = std::min(ptW, ((tx + 1) * ts) / static_cast<double>(pyrScale));
                const double cellY1 = std::min(ptH, ((ty + 1) * ts) / static_cast<double>(pyrScale));
                const double visIx0 = std::max(vx0Pt, cellX0);
                const double visIx1 = std::min(vx1Pt, cellX1);
                const double visIy0 = std::max(vy0Pt, cellY0);
                const double visIy1 = std::min(vy1Pt, cellY1);
                const double visCellA = (visIx1 > visIx0 && visIy1 > visIy0) ? (visIx1 - visIx0) * (visIy1 - visIy0) : 0.0;
                const double focIx0 = std::max(focX0, cellX0);
                const double focIx1 = std::min(focX1, cellX1);
                const double focIy0 = std::max(focY0, cellY0);
                const double focIy1 = std::min(focY1, cellY1);
                const double focCellA = (focIx1 > focIx0 && focIy1 > focIy0) ? (focIx1 - focIx0) * (focIy1 - focIy0) : 0.0;

                TileKey key{p, m_rotation, pyrScaleQ, tx, ty, m_layerRev, m_darkMode};
                auto it = m_gpuPool.find(key);
                double cellFbScale = baseEffScale;

                if (it != m_gpuPool.end()) {
                    it.value().usedThisFrame = true;
                    it.value().lastUsedTick = tick;
                    m_gpuHitsTotal.fetch_add(1);
                } else {
                    /* Compute best cached fallback covering this exact missing cell */
                    findBestFallbackForCell(cellX0, cellY0, cellX1, cellY1, &cellFbScale, true);

                    /* Sequence B: During motion, skip queueing redundant lower-res tile if a valid
                     * higher-res cached tile already covers the cell at >= target resolution. */
                    const bool coveredByHigherRes = (inMotion && s_skipCoveredTiles && cellFbScale >= pyrScale * 0.99);

                    if (!suspended && !coveredByHigherRes) {
                        const double cellFbRatio = (m_zoom > 0.001f) ? (cellFbScale / m_zoom) : 0.0;
                        const bool severelyDegraded = (cellFbRatio < 0.35);
                        const bool nearNativeFb = (cellFbRatio >= 0.70);
                        /* During fast motion, apply queue backpressure so workers execute CURRENT camera tiles */
                        const bool backpressureOk = !inMotion || (curQueueDepth + submittedThisFrame < motionQueueLimit);
                        const bool canQueue = !inMotion ||
                                              (backpressureOk &&
                                               submittedThisFrame < kMaxRefinementPerMotionFrame &&
                                               (!nearNativeFb || submittedThisFrame == 0));
                        if (canQueue) {
                            const int deficitPenalty = severelyDegraded ? 0 : (nearNativeFb ? 10 : 4);
                            const int prio = 2 + deficitPenalty + std::abs(tx - focusTx) + std::abs(ty - focusTy);
                            fv_tile_buf *buf = fv_tile_get_or_queue(m_doc, p, pyrScale, m_rotation, tx, ty, prio, m_viewGen);
                            submittedThisFrame++;
                            if (buf) {
                                const uint64_t createdNs = fv_tile_created_ns(buf);
                                size_t bytes = 0;
                                int w = 0, h = 0;
                                QSGTexture *tex = uploadTileToGpu(buf, m_darkMode, &bytes, &w, &h);
                                fv_tile_unref(buf);
                                if (tex) {
                                    uploadsThisFrame++;
                                    const uint64_t upNs = steadyNowNs();
                                    const bool staleUp = (std::fabs(pyrScale - m_zoom) / std::max(0.01f, m_zoom) > 0.15f);
                                    GpuTileEntry e;
                                    e.texture = tex;
                                    e.gpuBytes = bytes;
                                    e.width = w;
                                    e.height = h;
                                    e.scale = pyrScale;
                                    e.level = pyrLevel;
                                    e.page = p;
                                    e.rotation = m_rotation;
                                    e.tx = tx;
                                    e.ty = ty;
                                    e.contentRev = m_layerRev;
                                    e.dark = m_darkMode;
                                    e.lastUsedTick = tick;
                                    e.usedThisFrame = true;
                                    e.uploadTimeNs = upNs;
                                    e.renderCompletedNs = createdNs;
                                    e.wasStaleAtUpload = staleUp;
                                    it = m_gpuPool.insert(key, e);
                                    auto &lvlList = m_pageLevels[p];
                                    if (!lvlList.contains(pyrLevel)) lvlList.push_back(pyrLevel);
                                    const uint64_t lkey = (static_cast<uint64_t>(static_cast<uint32_t>(p)) << 32) |
                                                          static_cast<uint32_t>(pyrLevel + 16);
                                    auto &tileCoords = m_levelTiles[lkey];
                                    const QPoint coord(tx, ty);
                                    if (!tileCoords.contains(coord)) tileCoords.push_back(coord);
                                    {
                                        QMutexLocker lk(&m_statsMu);
                                        m_lifetime.uniqueUploaded++;
                                        if (staleUp) m_lifetime.staleUploaded++;
                                    }
                                    m_gpuUsedBytes.fetch_add(bytes);
                                    m_gpuTileCount.store(static_cast<uint64_t>(m_gpuPool.size()));
                                }
                            }
                        }
                    }
                }

                if (it != m_gpuPool.end() && it.value().texture) {
                    GpuTileEntry &e = it.value();
                    markTileDisplayed(e, pyrLevel, steadyNowNs());
                    const double dxPt = (tx * ts) / static_cast<double>(e.scale);
                    const double dyPt = (ty * ts) / static_cast<double>(e.scale);
                    const double dwPt = e.width / static_cast<double>(e.scale);
                    const double dhPt = e.height / static_cast<double>(e.scale);

                    auto *node = new QSGSimpleTextureNode();
                    node->setTexture(e.texture);
                    node->setOwnsTexture(false);
                    node->setFiltering(useExactFilter ? QSGTexture::Nearest : QSGTexture::Linear);
                    node->setRect(QRectF(dxPt, dyPt, dwPt, dhPt));
                    pn.exactLayer->appendChildNode(node);
                    pn.pinnedKeys.push_back(key);

                    const double ix0 = std::max(vx0Pt, dxPt);
                    const double ix1 = std::min(vx1Pt, dxPt + dwPt);
                    const double iy0 = std::max(vy0Pt, dyPt);
                    const double iy1 = std::min(vy1Pt, dyPt + dhPt);
                    if (ix1 > ix0 && iy1 > iy0) {
                        const double a = (ix1 - ix0) * (iy1 - iy0);
                        texturedArea += a;
                        pageNativeA += a;
                    }
                    if (visCellA > 0.0) { vpWeightedScale += e.scale * visCellA; vpWeightedArea += visCellA; }
                    if (focCellA > 0.0) { focWeightedScale += e.scale * focCellA; focWeightedArea += focCellA; }
                } else {
                    anyMissing = true;
                    allVisibleSharp = false;
                    if (visCellA > 0.0) { vpWeightedScale += cellFbScale * visCellA; vpWeightedArea += visCellA; }
                    if (focCellA > 0.0) { focWeightedScale += cellFbScale * focCellA; focWeightedArea += focCellA; }
                }
            }
        }

        /* Priority 2: Omit fully-occluded baseNode draw when 100% of visible page has GPU-ready exact tiles.
         * m_basePool remains resident and protected; baseNode reattaches instantly if any tile is missing. */
        if (hasBase && !anyMissing && pageNativeA >= pageVisA * 0.999) {
            root->setBaseTexture(pn, nullptr, ptW, ptH);
            texturedArea = std::max(0.0, texturedArea - pageVisA);
        }

        m_lastFallbackLookups.store(fallbackLookupsThisFrame);
        m_lastFrameUploads.store(uploadsThisFrame);

        nativeCoveredArea += std::min(pageVisA, pageNativeA);
        if (hasBase) {
            validCoveredArea += pageVisA;
        } else {
            validCoveredArea += std::min(pageVisA, pageNativeA);
        }

        /* Accurate area-weighted effective resolution ratio bands (whole viewport + central 40% focal region) */
        if (vpWeightedArea > 1.0 && m_zoom > 0.001f) {
            const double vpRatio = (vpWeightedScale / vpWeightedArea) / m_zoom;
            const double fScale = (focWeightedArea > 1.0) ? (focWeightedScale / focWeightedArea) : (vpWeightedScale / vpWeightedArea);
            const double fRatio = fScale / m_zoom;
            auto bumpBand = [](double r, uint64_t &b100, uint64_t &b75, uint64_t &b50, uint64_t &b25, uint64_t &bLo) {
                if (r >= 0.99) b100++;
                else if (r >= 0.75) b75++;
                else if (r >= 0.50) b50++;
                else if (r >= 0.25) b25++;
                else bLo++;
            };
            QMutexLocker lk(&m_statsMu);
            m_resQuality.samples++;
            bumpBand(vpRatio, m_resQuality.vp100Plus, m_resQuality.vp75_100,
                     m_resQuality.vp50_75, m_resQuality.vp25_50, m_resQuality.vpBelow25);
            bumpBand(fRatio, m_resQuality.focal100Plus, m_resQuality.focal75_100,
                     m_resQuality.focal50_75, m_resQuality.focal25_50, m_resQuality.focalBelow25);
            if (m_lastFocalLevel == pyrLevel && m_lastFocalEffRatio > 0.0 && fRatio + 0.05 < m_lastFocalEffRatio) {
                m_resQuality.focalRegressions++;
                if (fScale < m_lastFocalEffScale * 0.97) {
                    m_resQuality.focalTrueRegressions++;
                } else {
                    m_resQuality.focalNaturalZoomDrops++;
                }
            }
            m_lastFocalEffRatio = fRatio;
            m_lastFocalEffScale = fScale;
            m_lastFocalLevel = pyrLevel;
        }

        /* Search highlight overlays */
        SceneRoot::clearChildren(pn.searchLayer);
        for (int i = 0; i < m_searchHits.size(); ++i) {
            if (m_searchHits[i].page != p) continue;
            const fv_rect r = m_searchHits[i].rect;
            const QColor col = (i == m_searchIdx) ? QColor(255, 122, 20, 120) : QColor(255, 224, 38, 95);
            pn.searchLayer->appendChildNode(new QSGSimpleRectNode(
                QRectF(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0), col));
        }

        pn.lastNodeKey = nodeKey;
        pn.lastAllExact = !anyMissing;
        pn.lastMotion = inMotion;
        pn.lastSharp = !anyMissing;
        pn.lastHasBase = hasBase;
        pn.nodesValid = true;
    }

    root->removePagesNotIn(visiblePages);

    /* LRU-evict ONLY high-res pyramid tiles; m_basePool is ALWAYS protected! */
    const size_t budgetBytes = static_cast<size_t>(m_gpuBudgetMB) * 1024u * 1024u;
    evictGpuPoolIfNeeded(budgetBytes);

    const double validPct = visiblePageArea > 1.0 ? std::min(100.0, 100.0 * validCoveredArea / visiblePageArea) : 0.0;
    const double nativePct = visiblePageArea > 1.0 ? std::min(100.0, 100.0 * nativeCoveredArea / visiblePageArea) : 0.0;
    const double fallbackPct = std::max(0.0, validPct - nativePct);

    m_baseReady.store(allVisibleBaseReady && visiblePageArea > 1.0);
    m_currentViewSharp.store(allVisibleSharp);
    m_hasAnyVisibleContent.store(validCoveredArea > 1.0);
    m_lastValidCoveragePct.store(validPct);
    m_lastSharpCoveragePct.store(nativePct);
    m_lastFallbackCoveragePct.store(fallbackPct);
    m_lastOverdrawRatio.store(visiblePageArea > 1.0 ? (texturedArea / visiblePageArea) : 0.0);
    m_frameCount.fetch_add(1);
    m_lastFrameMs.store(frameTimer.nsecsElapsed() / 1e6);

    return root;
}
