#include "VideoBackgroundWidget.h"
#include "RenderProbe.h"
#include <QElapsedTimer>
#include <QAudioOutput>
#include <QDateTime>
#include <QDebug>
#include <QMetaObject>
#include <QPainter>
#include <QRandomGenerator>
#include <QThread>
#include <QQuickItem>
#include <QQuickWidget>
#include <QSGImageNode>
#ifdef RM_HAS_RHI_WIDGET
#include <QRhiWidget>
#endif
#include <utility>
#include <QUrl>
#include <chrono>
#ifdef RM_HAS_WEBENGINE
#include <QWebEngineView>
#endif

namespace RM {
namespace {

qint64 runtimeMonoUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}

qint64 runtimeMonoMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

QString runtimeLogFields() {
  const QDateTime now = QDateTime::currentDateTimeUtc();
  return QStringLiteral("wall_ms=%1 wall_time=%2 mono_ms=%3")
      .arg(now.toMSecsSinceEpoch())
      .arg(now.toString(Qt::ISODateWithMs))
      .arg(runtimeMonoMs());
}

} // namespace

// QQuickWidget renders on the GUI thread. Consume the mailbox at scene
// synchronization, and count a new image only after the render pass.
class VideoSurface final : public QQuickItem {
public:
  VideoSurface(VideoBackgroundWidget *owner, QQuickWindow *win)
      : QQuickItem(win->contentItem()), m_owner(owner) {
    setFlag(ItemHasContents);
    connect(win, &QQuickWindow::sceneGraphInvalidated, this,
            [this] { m_probe.reset(); }, Qt::DirectConnection);
    connect(win, &QQuickWindow::afterRendering, this, [this, win] {
      if (std::exchange(m_countAfterRender, false)) {
        m_owner->finishPaint(m_timer.nsecsElapsed());
        m_probe.quick(win, "video");
      }
    }, Qt::DirectConnection);
  }

protected:
  QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) override {
    m_timer.start();
    m_countAfterRender = false;
    m_owner->adoptLatestFrame();
    const auto &frame = m_owner->m_currentFrame;
    if (!m_owner->m_isPlaying || frame.isNull()) {
      delete oldNode;
      return nullptr;
    }
    auto *node = static_cast<QSGImageNode *>(oldNode);
    if (!node || m_owner->m_framePending || m_textureKey != frame.cacheKey()) {
      auto *texture = window()->createTextureFromImage(frame, QQuickWindow::TextureIsOpaque);
      if (!texture) {
        QMetaObject::invokeMethod(m_owner, &VideoBackgroundWidget::fallbackToRaster,
                                  Qt::QueuedConnection);
        return node;
      }
      if (!node) {
        node = window()->createImageNode();
        node->setOwnsTexture(true);
        node->setFiltering(QSGTexture::Linear);
      }
      node->setTexture(texture);
      m_textureKey = frame.cacheKey();
      m_countAfterRender = m_owner->m_framePending;
    }
    node->setRect(boundingRect());
    return node;
  }

private:
  VideoBackgroundWidget *m_owner;
  RenderProbe m_probe;
  QElapsedTimer m_timer;
  qint64 m_textureKey = 0;
  bool m_countAfterRender = false;
};

#ifdef RM_HAS_RHI_WIDGET
// Keep one texture at source resolution. The window compositor scales it
// directly, without a second Qt Quick scene or a per-frame texture allocation.
class UploadSurface final : public QRhiWidget {
public:
  explicit UploadSurface(VideoBackgroundWidget *owner) : QRhiWidget(owner), m_owner(owner) {
    setApi(Api::Direct3D11);
    setAutoRenderTarget(false);
    setFixedColorBufferSize(1, 1);
    connect(this, &QRhiWidget::frameSubmitted, this, [this] {
      if (std::exchange(m_countAfterSubmit, false)) {
        m_owner->finishPaint(m_timer.nsecsElapsed());
        m_probe.record(rhi(), "video", "rhi");
      }
    });
    connect(this, &QRhiWidget::renderFailed, owner, &VideoBackgroundWidget::fallbackToRaster,
            Qt::QueuedConnection);
  }

  void requestFrame() {
    QSize size = m_owner->m_currentFrame.size();
    {
      QMutexLocker lock(&m_owner->m_inboxMutex);
      if (!m_owner->m_inbox.image.isNull())
        size = m_owner->m_inbox.image.size();
    }
    if (size.isEmpty())
      size = QSize(1, 1);
    if (size != fixedColorBufferSize())
      setFixedColorBufferSize(size);
    update();
  }

protected:
  void initialize(QRhiCommandBuffer *) override {
    m_uploaded = false;
    m_probe.reset();
  }

  void render(QRhiCommandBuffer *cb) override {
    m_timer.start();
    m_countAfterSubmit = false;
    m_owner->adoptLatestFrame();
    QImage image = m_owner->m_currentFrame;
    const bool black = image.isNull() || !m_owner->m_isPlaying;
    const qint64 key = black ? 0 : image.cacheKey();
    if (m_uploaded && !m_owner->m_framePending && m_key == key &&
        m_rotate == m_owner->m_rotateVideo180)
      return;
    if (black) {
      image = QImage(1, 1, QImage::Format_RGBA8888);
      image.fill(Qt::black);
    }
    if (image.size() != colorTexture()->pixelSize()) {
      // An expose or resolution change can race the queued GUI wakeup.
      QMetaObject::invokeMethod(this, &UploadSurface::requestFrame, Qt::QueuedConnection);
      return;
    }
    if (image.format() != QImage::Format_RGBA8888 && image.format() != QImage::Format_RGBX8888)
      image = image.convertToFormat(QImage::Format_RGBA8888);
    if (m_owner->m_rotateVideo180)
      image = image.mirrored(true, true);
    auto *batch = rhi()->nextResourceUpdateBatch();
    batch->uploadTexture(colorTexture(), image);
    cb->resourceUpdate(batch);
    m_uploaded = true;
    m_key = key;
    m_rotate = m_owner->m_rotateVideo180;
    m_countAfterSubmit = !black && m_owner->m_framePending;
  }

private:
  VideoBackgroundWidget *m_owner;
  RenderProbe m_probe;
  QElapsedTimer m_timer;
  bool m_countAfterSubmit = false;
  qint64 m_key = 0;
  bool m_uploaded = false, m_rotate = false;
};
#endif

void VideoBackgroundWidget::enableTextureRendering() {
  if (m_textureView || qEnvironmentVariable("RM_VIDEO_RENDERER") == "raster" ||
      QQuickWindow::graphicsApi() == QSGRendererInterface::Software) {
    qInfo() << "[VideoRender] renderer=raster";
    return;
  }
#ifdef RM_HAS_RHI_WIDGET
  if (QQuickWindow::graphicsApi() == QSGRendererInterface::Direct3D11 &&
      qEnvironmentVariable("RM_VIDEO_RENDERER") != "quick") {
    m_textureView = new UploadSurface(this);
    m_textureView->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_textureView->setFocusPolicy(Qt::NoFocus);
    m_textureView->setGeometry(rect());
    refreshRenderer();
    qInfo() << "[VideoRender] renderer=texture path=rhi";
    return;
  }
#endif
  auto *quick = new QQuickWidget(this);
  m_textureView = quick;
  m_textureView->setAttribute(Qt::WA_TransparentForMouseEvents);
  m_textureView->setFocusPolicy(Qt::NoFocus);
  quick->setClearColor(Qt::black);
  m_textureView->setGeometry(rect());
  auto *win = quick->quickWindow();
  m_surface = new VideoSurface(this, win);
  m_surface->setSize(size());
  connect(quick, &QQuickWidget::sceneGraphError, this,
          [this](auto, const QString &error) {
            qWarning() << "[VideoRender]" << error;
            fallbackToRaster();
          }, Qt::QueuedConnection);
  refreshRenderer();
  qInfo() << "[VideoRender] renderer=texture path=quick";
}

void VideoBackgroundWidget::fallbackToRaster() {
  if (!m_textureView)
    return;
  qWarning() << "[VideoRender] texture unavailable, renderer=raster";
  m_textureView->hide();
  m_textureView->deleteLater();
  m_textureView = nullptr;
  m_surface = nullptr;
  update();
}

void VideoBackgroundWidget::requestTextureFrame() {
  if (m_surface)
    m_surface->update();
#ifdef RM_HAS_RHI_WIDGET
  else
    static_cast<UploadSurface *>(m_textureView)->requestFrame();
#endif
}

void VideoBackgroundWidget::refreshRenderer() {
  if (m_textureView) {
    // The optional interference overlays are painted by the raster path.
    m_textureView->setVisible(m_noiseLevel <= 0 && m_signalQuality >= 20);
    if (m_surface)
      m_surface->setRotation(m_rotateVideo180 ? 180 : 0);
    if (!m_textureView->isHidden())
      requestTextureFrame();
  }
  update();
}

VideoBackgroundWidget::VideoBackgroundWidget(QWidget *parent)
    : QWidget(parent), m_updateTimer(nullptr), m_videoThread(new QThread(this)),
      m_videoReceiver(new VideoReceiver(this)), m_noiseLevel(0),
      m_signalQuality(100), m_interferenceEnabled(false), m_isPlaying(false),
      m_rotateVideo180(false), m_frameCount(0), m_scanLinePos(0),
      m_targetFps(60),
      m_lastReceivedFrameMs(0),
      m_lastPresentedFrameMs(0), m_lastRenderCompleteMs(0),
      m_lastRenderStallLogMs(0),
      m_pendingAssembledFrameMs(0), m_pendingPacketMs(0),
      m_pendingFirstPacketMs(0), m_pendingLastPacketMs(0),
      m_pendingAssembleStartMs(0), m_pendingDecodeStartMs(0),
      m_pendingDecodeDoneMs(0),
      m_lastPresentStatsMs(0), m_presentedFramesInLastSecond(0),
      m_lastPresentedFps(0.0), m_presentedFrameCount(0), m_droppedFrameCount(0),
      m_paintFrameCount(0), m_framePending(false), m_pendingFrameId(0),
      m_lastReceiveToPresentMs(0.0),
      m_totalReceiveToPresentMs(0.0), m_receiveToPresentSamples(0),
      m_lastAssembledToPresentMs(0.0), m_totalAssembledToPresentMs(0.0),
      m_assembledToPresentSamples(0), m_lastPacketToPresentMs(0.0),
      m_totalPacketToPresentMs(0.0), m_packetToPresentSamples(0) {

  // 视频控件优先走不透明、无系统背景重绘路径，减少额外擦除和合成
  setAttribute(Qt::WA_OpaquePaintEvent, true);
  setAttribute(Qt::WA_NoSystemBackground, true);

#ifdef RM_HAS_WEBENGINE
  m_webView = nullptr;
#endif

  m_updateTimer = new QTimer(this);
  m_updateTimer->setSingleShot(true);
  connect(m_updateTimer, &QTimer::timeout, this, [this]() { update(); });

  m_videoReceiver->setParent(nullptr);
  m_videoThread->setObjectName(QStringLiteral("rm26-video-udp"));
  m_videoReceiver->moveToThread(m_videoThread);
  connect(m_videoThread, &QThread::finished, m_videoReceiver,
          &QObject::deleteLater);
  // 直接回调只写线程安全的收件区，绝不在视频线程调用 QWidget 绘制接口。
  connect(m_videoReceiver, &VideoReceiver::imageReceivedTimed, this,
          &VideoBackgroundWidget::onTimedImageReceived, Qt::DirectConnection);
  m_videoThread->start(QThread::HighPriority);

  generateNoise();
  m_lastPresentStatsMs = QDateTime::currentMSecsSinceEpoch();
}

VideoBackgroundWidget::~VideoBackgroundWidget() {
  stopVideo();
  delete m_textureView;
  if (m_videoThread) {
    m_videoThread->quit();
    if (!m_videoThread->wait(1500)) {
      qWarning() << "VideoBackgroundWidget: video thread did not stop in time";
      m_videoThread->wait();
    }
  }
}

void VideoBackgroundWidget::setNoiseLevel(int level) {
  m_noiseLevel = level;
  refreshRenderer();
}

void VideoBackgroundWidget::setSignalQuality(int quality) {
  m_signalQuality = quality;
  refreshRenderer();
}

void VideoBackgroundWidget::setInterference(bool enabled) {
  m_interferenceEnabled = enabled;
}

void VideoBackgroundWidget::setTargetFps(int fps) {
  // 限制范围，避免异常值导致间隔计算错误
  m_targetFps = qBound(1, fps, 240);
}

bool VideoBackgroundWidget::shouldRotateVideo180ForRobotId(int robotId) {
  const int normalizedRobotId = robotId >= 100 ? (robotId - 100) : robotId;
  return normalizedRobotId == 6;
}

void VideoBackgroundWidget::setCurrentRobotId(int robotId) {
  const bool shouldRotate = shouldRotateVideo180ForRobotId(robotId);
  bool changed = false;
  {
    QMutexLocker locker(&m_imageMutex);
    if (m_rotateVideo180 == shouldRotate) {
      return;
    }
    m_rotateVideo180 = shouldRotate;
    changed = true;
  }

  if (changed) {
    refreshRenderer();
  }
}

void VideoBackgroundWidget::playUrl(const QString &url) {
  if (m_isPlaying)
    stopVideo();
#ifdef RM_HAS_WEBENGINE
  if (m_webView) {
    m_webView->setVisible(false);
  }
#endif

  // 默认监听 3334；UDP URL 显式指定端口时以 URL 为准。
  quint16 port = 3334;
  QUrl qUrl(url);
  if (qUrl.scheme() == "udp" && qUrl.port() != -1) {
    port = qUrl.port();
  }

  qDebug() << "Starting video receiver on port" << port;
  bool started = false;
  if (m_videoReceiver && m_videoThread && m_videoThread->isRunning()) {
    QMetaObject::invokeMethod(
        m_videoReceiver,
        [this, port, &started]() {
          started = m_videoReceiver->startListening(port);
        },
        Qt::BlockingQueuedConnection);
  }
  if (started) {
    m_isPlaying = true;
  } else {
    qDebug() << "Failed to start video receiver";
  }
}

void VideoBackgroundWidget::stopVideo() {
  if (m_videoReceiver && m_videoThread && m_videoThread->isRunning()) {
    if (QThread::currentThread() == m_videoReceiver->thread()) {
      m_videoReceiver->stopListening();
    } else {
      QMetaObject::invokeMethod(m_videoReceiver,
                                [this]() { m_videoReceiver->stopListening(); },
                                Qt::BlockingQueuedConnection);
    }
  }
  m_isPlaying = false;
  {
    QMutexLocker lock(&m_inboxMutex);
    m_inbox = {};
    m_updateRequested = false;
    m_previousPaintMonoMs = 0;
    // 已排队的通知不携带图片，留给它自己复位 m_wakeQueued。
  }
  {
    QMutexLocker locker(&m_imageMutex);
    m_currentFrame = QImage(); // 清空当前帧
    m_lastPresentedFps = 0;
    m_lastPresentedFrameMs = 0;
    m_framePending = false;
    m_pendingFrameId = 0;
    m_pendingFirstPacketMs = 0;
    m_pendingLastPacketMs = 0;
    m_pendingAssembleStartMs = 0;
    m_pendingAssembledFrameMs = 0;
    m_pendingPacketMs = 0;
    m_pendingDecodeStartMs = 0;
    m_pendingDecodeDoneMs = 0;
    m_lastRenderStallLogMs = 0;
  }
  refreshRenderer();
}


void VideoBackgroundWidget::onImageReceived(const QImage &image) {
  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  qint64 assembledFrameMs = 0;
  qint64 packetMs = 0;
  if (m_videoReceiver) {
    assembledFrameMs = m_videoReceiver->lastAssembledFrameMs();
    packetMs = m_videoReceiver->lastPacketMs();
  }
  onTimedImageReceived(0, image, packetMs, packetMs, assembledFrameMs,
                       assembledFrameMs, nowMs, nowMs);
}

void VideoBackgroundWidget::onTimedImageReceived(
    quint16 frameId, const QImage &image, qint64 firstPacketMs,
    qint64 lastPacketMs, qint64 assembleStartMs, qint64 assembleDoneMs,
    qint64 decodeStartMs, qint64 decodeDoneMs, qint64 firstPacketUs) {
  if (image.isNull())
    return;
  {
    QMutexLocker lock(&m_inboxMutex);
    if (!m_inbox.image.isNull()) {
      ++m_droppedFrameCount;
      m_videoReceiver->recordVideoDrop();
    }
    m_inbox = {frameId, image, firstPacketUs, QDateTime::currentMSecsSinceEpoch(),
               firstPacketMs, lastPacketMs, assembleStartMs, assembleDoneMs,
               decodeStartMs, decodeDoneMs};
    if (m_wakeQueued || m_updateRequested)
      return;
    m_wakeQueued = true;
    m_requestStartUs = runtimeMonoUs();
  }
  // 一个无图片的通知唤醒 GUI。即使通知已处理，绘制前到达的新帧仍可替换旧帧。
  QMetaObject::invokeMethod(this, [this]() {
    const bool texture = m_textureView && !m_textureView->isHidden();
    {
      QMutexLocker lock(&m_inboxMutex);
      m_wakeQueued = false;
      if (m_inbox.image.isNull())
        return;
      m_updateRequested = true;
      m_guiWakeUs = runtimeMonoUs();
    }
    if (texture)
      requestTextureFrame();
    else
      update();
  }, Qt::QueuedConnection);
}

void VideoBackgroundWidget::adoptLatestFrame() {
  IncomingFrame next;
  {
    QMutexLocker lock(&m_inboxMutex);
    // The first actual paint consumes the request, even if the widget was hidden.
    if (m_inbox.image.isNull())
      return;
    const auto adoptUs = runtimeMonoUs();
    m_lastWakeDelayUs = m_updateRequested && m_guiWakeUs >= m_requestStartUs
                            ? m_guiWakeUs - m_requestStartUs : -1;
    m_lastSyncDelayUs = m_updateRequested ? adoptUs - m_guiWakeUs : -1;
    m_updateRequested = false;
    next = std::move(m_inbox);
    m_inbox = {};
  }
  QMutexLocker lock(&m_imageMutex);
  if (m_framePending) {
    ++m_droppedFrameCount;
    m_videoReceiver->recordVideoDrop();
  }
  m_currentFrame = std::move(next.image);
  m_framePending = true;
  m_lastReceivedFrameMs = next.received;
  m_pendingFrameId = next.id;
  m_pendingAssembledFrameMs = next.assembleDone;
  m_pendingPacketMs = next.last;
  m_pendingFirstPacketUs = next.firstUs;
  m_pendingFirstPacketMs = next.first;
  m_pendingLastPacketMs = next.last;
  m_pendingAssembleStartMs = next.assembleStart;
  m_pendingDecodeStartMs = next.decodeStart;
  m_pendingDecodeDoneMs = next.decodeDone;
  const auto dropped = m_droppedFrameCount.load();
  if (dropped != m_lastLoggedDrops && next.received - m_lastRenderStallLogMs >= 1000) {
    m_lastLoggedDrops = dropped;
    m_lastRenderStallLogMs = next.received;
    qWarning().noquote() << QStringLiteral(
        "RM26_VIDEO_STALL %1 stage=render_backlog frame_id=%2 dropped_frames=%3")
        .arg(runtimeLogFields()).arg(next.id).arg(dropped);
  }
}

void VideoBackgroundWidget::resizeEvent(QResizeEvent *event) {
  QWidget::resizeEvent(event);
  if (m_textureView) {
    m_textureView->setGeometry(rect());
    if (m_surface) {
      m_surface->setSize(size());
      m_surface->update();
    }
  }
#ifdef RM_HAS_WEBENGINE
  if (m_webView) {
    m_webView->resize(size());
  }
#endif
  // 重新生成噪点图
  generateNoise();
}

void VideoBackgroundWidget::paintEvent(QPaintEvent *event) {
  Q_UNUSED(event);
  if (m_textureView && !m_textureView->isHidden()) {
    QPainter(this).fillRect(rect(), Qt::black);
    return;
  }
  adoptLatestFrame();
  QPainter painter(this);
  QElapsedTimer drawTimer;

  const QImage presentedFrame = m_currentFrame;
  const bool rotate = m_rotateVideo180;
  // 1. 播放状态下绘制视频帧
  if (m_isPlaying && !presentedFrame.isNull()) {
    // 直接绘制到目标矩形，避免每帧生成缩放或翻转后的整张临时图片。
    drawTimer.start();
    if (rotate) {
      painter.save();
      painter.translate(width(), height());
      painter.scale(-1, -1);
    }
    if (presentedFrame.size() == size())
      painter.drawImage(0, 0, presentedFrame);
    else
      painter.drawImage(rect(), presentedFrame);
    if (rotate)
      painter.restore();
  } else {
    // 没有视频帧时填充黑色背景
    painter.fillRect(rect(), Qt::black);
  }

  // 2. 叠加噪点
  if (m_noiseLevel > 0) {
    painter.setOpacity(m_noiseLevel / 255.0); // 按噪点等级调整透明度
    // 平铺噪点图像
    painter.drawTiledPixmap(rect(), QPixmap::fromImage(m_noiseImage));
    painter.setOpacity(1.0);
    // 网格和干扰条纹在正式模式下保持禁用，只保留噪点叠加。
  }

  // 5. 绘制信号丢失效果 (如果信号质量很低)
  if (m_signalQuality < 20) {
    painter.fillRect(rect(), QColor(0, 0, 0, 255 - m_signalQuality * 10));
    painter.setPen(Qt::white);
    painter.setFont(QFont("Arial", 24));
    painter.drawText(rect(), Qt::AlignCenter, "SIGNAL LOST");
  }
  if (painter.end() && drawTimer.isValid())
    finishPaint(drawTimer.nsecsElapsed());
}

void VideoBackgroundWidget::finishPaint(qint64 elapsedNs) {
  const auto doneUs = videoMonoUs();
  qint64 firstUs = -1;
  // Keep the existing per-frame report usable without enabling UDP and decode traces.
  static const bool logRenderTiming =
      qEnvironmentVariableIntValue("RM_VIDEO_RENDER_LOG") == 1 ||
      qEnvironmentVariableIntValue("RM_VERBOSE_VIDEO_LOG") == 1;
  QImage presentedFrame;
  bool hadPendingFrame = false;
  quint16 frameId = 0;
  qint64 receivedFrameMs = 0;
  qint64 firstPacketMs = 0;
  qint64 lastPacketMs = 0;
  qint64 assembleStartMs = 0;
  qint64 assembleDoneMs = 0;
  qint64 decodeStartMs = 0;
  qint64 decodeDoneMs = 0;
  {
    QMutexLocker locker(&m_imageMutex);
    presentedFrame = m_currentFrame;
    hadPendingFrame = m_framePending && !presentedFrame.isNull();
    if (hadPendingFrame) {
      frameId = m_pendingFrameId;
      receivedFrameMs = m_lastReceivedFrameMs;
      firstUs = m_pendingFirstPacketUs;
      firstPacketMs = m_pendingFirstPacketMs;
      lastPacketMs = m_pendingLastPacketMs;
      assembleStartMs = m_pendingAssembleStartMs;
      assembleDoneMs = m_pendingAssembledFrameMs;
      decodeStartMs = m_pendingDecodeStartMs;
      decodeDoneMs = m_pendingDecodeDoneMs;
      m_framePending = false;
    }
  }

  bool shouldEmitFrame = false;
  QString renderTimingLog;
  const qint64 paintDoneMs = QDateTime::currentMSecsSinceEpoch();
  if (hadPendingFrame) {
    QMutexLocker locker(&m_imageMutex);
    const auto nowMono = doneUs / 1000;
    const qint64 latencyUs = firstUs >= 0 && doneUs >= firstUs ? doneUs - firstUs : -1;
    m_videoReceiver->recordVideoPresentation(firstUs, doneUs);
    const auto gap = m_previousPaintMonoMs ? nowMono - m_previousPaintMonoMs : 0;
    m_previousPaintMonoMs = nowMono;
    m_videoReceiver->recordPaint(elapsedNs, m_droppedFrameCount.load(), gap);
    ++m_paintFrameCount;
    m_lastRenderCompleteMs = paintDoneMs;
    if (!m_lastPresentedFrameMs || paintDoneMs - m_lastPresentedFrameMs > 1000) {
      m_lastPresentStatsMs = paintDoneMs;
      m_presentedFramesInLastSecond = 0;
      m_lastPresentedFps = 0;
    } else {
      ++m_presentedFramesInLastSecond;
    }
    m_lastPresentedFrameMs = paintDoneMs;
    ++m_presentedFrameCount;
    if (m_lastPresentStatsMs > 0 &&
        (paintDoneMs - m_lastPresentStatsMs) >= 1000) {
      m_lastPresentedFps = m_presentedFramesInLastSecond * 1000.0 /
                           (paintDoneMs - m_lastPresentStatsMs);
      m_lastPresentStatsMs = paintDoneMs;
      m_presentedFramesInLastSecond = 0;
    }
    if (receivedFrameMs > 0) {
      m_lastReceiveToPresentMs = paintDoneMs - receivedFrameMs;
      m_totalReceiveToPresentMs += m_lastReceiveToPresentMs;
      ++m_receiveToPresentSamples;
    }
    if (assembleDoneMs > 0) {
      m_lastAssembledToPresentMs = paintDoneMs - assembleDoneMs;
      m_totalAssembledToPresentMs += m_lastAssembledToPresentMs;
      ++m_assembledToPresentSamples;
    }
    if (lastPacketMs > 0) {
      m_lastPacketToPresentMs = paintDoneMs - lastPacketMs;
      m_totalPacketToPresentMs += m_lastPacketToPresentMs;
      ++m_packetToPresentSamples;
    }
    shouldEmitFrame = !presentedFrame.isNull();
    if (logRenderTiming)
      renderTimingLog =
        QStringLiteral(
            "RM26_VIDEO_FRAME_TIMING %1 event_version=3 stage=render "
            "frame_id=%2 first_packet_ms=%3 last_packet_ms=%4 "
            "assemble_start_ms=%5 assemble_done_ms=%6 decode_start_ms=%7 "
            "decode_done_ms=%8 render_done_ms=%9 receive_span_ms=%10 "
            "last_packet_to_assemble_ms=%11 "
            "assemble_to_decode_start_ms=%12 decode_to_render_ms=%13 "
            "first_packet_to_render_ms=%14 last_packet_to_render_ms=%15 "
            "paint_count=%16 dropped_frames=%17 assemble_to_render_ms=%18 "
            "render_presented=1 wake_us=%19 sync_us=%20 draw_us=%21 "
            "first_packet_mono_us=%22 render_done_mono_us=%23 first_packet_to_render_us=%24")
            .arg(runtimeLogFields())
            .arg(frameId)
            .arg(firstPacketMs)
            .arg(lastPacketMs)
            .arg(assembleStartMs)
            .arg(assembleDoneMs)
            .arg(decodeStartMs)
            .arg(decodeDoneMs)
            .arg(paintDoneMs)
            .arg(firstPacketMs > 0 && lastPacketMs > 0
                     ? lastPacketMs - firstPacketMs
                     : -1)
            .arg(lastPacketMs > 0 ? assembleDoneMs - lastPacketMs : -1)
            .arg(assembleDoneMs > 0 ? decodeStartMs - assembleDoneMs : -1)
            .arg(decodeDoneMs > 0 ? paintDoneMs - decodeDoneMs : -1)
            .arg(latencyUs >= 0 ? latencyUs / 1000 : -1)
            .arg(lastPacketMs > 0 ? paintDoneMs - lastPacketMs : -1)
            .arg(m_paintFrameCount)
            .arg(m_droppedFrameCount.load())
            .arg(assembleDoneMs > 0 ? paintDoneMs - assembleDoneMs : -1)
            .arg(m_lastWakeDelayUs).arg(m_lastSyncDelayUs).arg(elapsedNs / 1000)
            .arg(firstUs).arg(doneUs).arg(latencyUs);
  }
  if (!renderTimingLog.isEmpty()) {
    qInfo().noquote() << renderTimingLog;
  }
  if (shouldEmitFrame) {
    emit frameUpdated(presentedFrame);
  }
}

void VideoBackgroundWidget::onUpdateTimer() {
}

void VideoBackgroundWidget::generateNoise() {
  if (width() <= 0 || height() <= 0)
    return;

  // 降低分辨率以提高性能
  int w = width();
  int h = height();

  if (m_noiseImage.width() != w || m_noiseImage.height() != h) {
    m_noiseImage = QImage(w, h, QImage::Format_ARGB32_Premultiplied);
  }

  // 填充透明背景
  m_noiseImage.fill(Qt::transparent);

  QPainter p(&m_noiseImage);

  // 绘制规则的点阵网格 (模拟图传背景)
  int gridSize = 40; // 网格间距
  p.setPen(QColor(255, 255, 255, 30));

  for (int y = 0; y < h; y += gridSize) {
    for (int x = 0; x < w; x += gridSize) {
      // 绘制小十字或点
      if ((x + y) % (gridSize * 2) == 0) {
        p.drawPoint(x, y);
      } else {
        p.fillRect(x - 1, y - 1, 2, 2, QColor(255, 255, 255, 20));
      }
    }
  }

  // 添加随机噪点
  if (m_noiseLevel > 0) {
    for (int i = 0; i < (w * h * m_noiseLevel / 5000); ++i) {
      int x = QRandomGenerator::global()->bounded(w);
      int y = QRandomGenerator::global()->bounded(h);
      int alpha = QRandomGenerator::global()->bounded(100) + 50;
      p.setPen(QColor(255, 255, 255, alpha));
      p.drawPoint(x, y);
    }
  }
}

void VideoBackgroundWidget::drawGrid(QPainter &painter) {
  painter.setPen(QPen(QColor(255, 255, 255, 30), 1));

  // 绘制十字准线
  int centerX = width() / 2;
  int centerY = height() / 2;

  painter.drawLine(centerX, 0, centerX, height());
  painter.drawLine(0, centerY, width(), centerY);

  // 绘制三分线
  int w3 = width() / 3;
  int h3 = height() / 3;

  painter.drawLine(w3, 0, w3, height());
  painter.drawLine(w3 * 2, 0, w3 * 2, height());
  painter.drawLine(0, h3, width(), h3);
  painter.drawLine(0, h3 * 2, width(), h3 * 2);
}

void VideoBackgroundWidget::drawInterference(QPainter &painter) {
  // 模拟扫描线干扰
  painter.setPen(Qt::NoPen);
  QLinearGradient gradient(0, m_scanLinePos, 0, m_scanLinePos + 50);
  gradient.setColorAt(0, QColor(0, 255, 255, 0));
  gradient.setColorAt(0.5, QColor(0, 255, 255, 20));
  gradient.setColorAt(1, QColor(0, 255, 255, 0));

  painter.setBrush(gradient);
  painter.drawRect(0, m_scanLinePos, width(), 50);

  // 随机水平干扰条
  if (QRandomGenerator::global()->bounded(100) < 5) {
    int y = QRandomGenerator::global()->bounded(height());
    int h = QRandomGenerator::global()->bounded(20) + 5;
    painter.fillRect(0, y, width(), h, QColor(255, 255, 255, 30));
  }
}

} // namespace RM
