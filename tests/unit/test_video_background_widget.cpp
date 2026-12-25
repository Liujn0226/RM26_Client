#include "widgets/VideoBackgroundWidget.h"
#include "core/GameData.h"
#include "network/HevcDecoder.h"
#include "ui/MainWindow.h"
#include <memory>
#include "network/NetworkManager.h"
#include <QTcpServer>
#include <QTcpSocket>
#include <QProcess>
#include <QQuickWidget>
#if defined(Q_OS_WIN) && QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
#include <QRhiWidget>
#endif
#include <QQuickItem>
#include <QtTest>
#include <chrono>
#include <thread>
#include <QNetworkProxy>
#include <QScopeGuard>
#include <QDataStream>
#include <QUdpSocket>

static QByteArray datagram(quint16 frame, quint16 slice, quint32 bytes, const QByteArray &body) {
  QByteArray out;
  QDataStream stream(&out, QIODevice::WriteOnly);
  stream.setByteOrder(QDataStream::BigEndian);
  stream << frame << slice << bytes;
  return out + body;
}

static bool sendLocal(QUdpSocket &tx, const RM::VideoReceiver &rx, const QByteArray &data) {
  return tx.writeDatagram(data, QHostAddress::LocalHost, rx.listeningPort()) == data.size();
}


class TestVideoBackgroundWidget : public QObject {
  Q_OBJECT

private slots:
  void datagramLoggingOverride() {
    const auto originalDir = qgetenv("RM_LOG_DIR");
    const auto originalFlag = qgetenv("RM_VIDEO_DATAGRAM_LOG");
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    auto restore = qScopeGuard([&] {
      const auto reset = [](const char *key, const QByteArray &value) {
        if (value.isNull())
          qunsetenv(key);
        else
          qputenv(key, value);
      };
      reset("RM_LOG_DIR", originalDir);
      reset("RM_VIDEO_DATAGRAM_LOG", originalFlag);
    });
    QVERIFY(qputenv("RM_LOG_DIR", dir.path().toLocal8Bit()));
    RM::VideoReceiver rx;
    for (const auto &flag : {QByteArray("0"), QByteArray("1")}) {
      QVERIFY(qputenv("RM_VIDEO_DATAGRAM_LOG", flag));
      QVERIFY(rx.startListening(0));
      QUdpSocket tx;
      QVERIFY(sendLocal(tx, rx, datagram(0, 0, 10, "x")));
      QTRY_VERIFY(rx.lastPacketMs() > 0);
      rx.stopListening();
      auto files = QDir(dir.path()).entryList({"*_video_rx.log"}, QDir::Files);
      if (flag == "0") {
        QVERIFY(files.isEmpty());
      } else {
        QCOMPARE(files.size(), 1);
        QFile log(dir.filePath(files.first()));
        QVERIFY(log.open(QIODevice::ReadOnly));
        QVERIFY(log.readAll().contains("000000000000000a"));
      }
    }
  }

  void testUdpDuringDecoderStall() {
    QSemaphore entered, resume;
    RM::VideoReceiver rx;
    QVERIFY(rx.startListening(0));
    QVERIFY(rx.decoder()->thread() != rx.thread());
    auto unblock = qScopeGuard([&] { resume.release(); });
    QVERIFY(QMetaObject::invokeMethod(rx.decoder(), [&] {
      entered.release();
      resume.acquire();
    }, Qt::QueuedConnection));
    QVERIFY(entered.tryAcquire(1, 5000));
    QUdpSocket tx;
    for (int id = 0; id < 20; ++id)
      QVERIFY(sendLocal(tx, rx, datagram(id, 0, 1, "x")));
    QTRY_COMPARE(rx.totalFramesAssembled(), 20u);
    QCOMPARE(rx.decodeQueueDrops(), 20ull);
    QVERIFY(rx.waitingForKeyframeRecovery());
    resume.release();
    unblock.dismiss();
    rx.stopListening();
    QVERIFY(rx.startListening(0));
    QVERIFY(sendLocal(tx, rx, datagram(0, 0, 1, "x")));
    QTRY_COMPARE(rx.totalFramesAssembled(), 21u);
    QCOMPARE(rx.totalGapEvents(), 0u);
  }

  void queuedKeyframeSurvivesOverflow() {
    if (!qEnvironmentVariableIsSet("RM_HEVC_SAMPLE"))
      QSKIP("Requires the 1080p HEVC sample");
    QFile file(qEnvironmentVariable("RM_HEVC_SAMPLE"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const auto data = file.readAll();
    const auto aud = QByteArray::fromHex("000000014601");
    const auto end = data.indexOf(aud, aud.size());
    QVERIFY(end > 0);
    QSemaphore entered, resume;
    RM::VideoReceiver rx;
    QVERIFY(rx.startListening(0));
    auto unblock = qScopeGuard([&] { resume.release(); });
    QVERIFY(QMetaObject::invokeMethod(rx.decoder(), [&] {
      entered.release();
      resume.acquire();
    }, Qt::QueuedConnection));
    QVERIFY(entered.tryAcquire(1, 5000));
    QSignalSpy images(&rx, &RM::VideoReceiver::imageReceived);
    QUdpSocket tx;
    for (int id = 0; id < 8; ++id)
      QVERIFY(sendLocal(tx, rx, datagram(id, 0, 1, "x")));
    for (int off = 0; off < end; off += 1392)
      QVERIFY(sendLocal(tx, rx, datagram(8, off / 1392, end, data.left(end).mid(off, 1392))));
    QTRY_COMPARE(rx.totalFramesAssembled(), 9u);
    QCOMPARE(rx.decodeQueueDrops(), 8ull);
    resume.release();
    unblock.dismiss();
    QTRY_COMPARE(images.size(), 1);
    QVERIFY(!rx.waitingForKeyframeRecovery());
  }

  void testDrawScaledAndRotated() {
    RM::VideoBackgroundWidget widget;
    widget.resize(80, 40);
    widget.playUrl("udp://127.0.0.1:0");
    QImage image(2, 1, QImage::Format_RGB32);
    image.setPixelColor(0, 0, Qt::red);
    image.setPixelColor(1, 0, Qt::blue);
    emit widget.getVideoReceiver()->imageReceivedTimed(1, image, 0, 0, 0, 0, 0, 0);
    QImage canvas(widget.size(), QImage::Format_RGB32);
    widget.render(&canvas);
    QCOMPARE(canvas.pixelColor(5, 5), QColor(Qt::red));
    widget.setCurrentRobotId(6);
    widget.render(&canvas);
    QCOMPARE(canvas.pixelColor(5, 5), QColor(Qt::blue));
    QCOMPARE(canvas.pixelColor(75, 35), QColor(Qt::red));
    QCOMPARE(widget.presentedFrameCount(), 1ull);
  }

  void texturePresentation_data() {
    QTest::addColumn<QByteArray>("renderer");
    QTest::newRow("default") << QByteArray("texture");
    QTest::newRow("quick") << QByteArray("quick");
  }

  void texturePresentation() {
#ifndef Q_OS_WIN
    QSKIP("The texture path is enabled on Windows");
#else
    if (QGuiApplication::platformName() != "windows" ||
        QQuickWindow::graphicsApi() == QSGRendererInterface::Software ||
        qEnvironmentVariable("RM_VIDEO_RENDERER") == "raster")
      QSKIP("Requires a window with Qt Quick hardware rendering");
    QFETCH(QByteArray, renderer);
    const auto old = qgetenv("RM_VIDEO_RENDERER");
    auto restore = qScopeGuard([&] {
      if (old.isNull())
        qunsetenv("RM_VIDEO_RENDERER");
      else
        qputenv("RM_VIDEO_RENDERER", old);
    });
    qputenv("RM_VIDEO_RENDERER", renderer);
    RM::VideoBackgroundWidget widget;
    widget.resize(160, 90);
    widget.enableTextureRendering();
    widget.playUrl("udp://127.0.0.1:0");
    widget.show();
    QVERIFY(QTest::qWaitForWindowExposed(&widget));
    QPointer<QQuickWidget> quick = widget.findChild<QQuickWidget *>();
    QPointer<QWidget> view = quick.data();
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
    QPointer<QRhiWidget> rhi = widget.findChild<QRhiWidget *>();
    if (rhi)
      view = rhi.data();
#endif
    QVERIFY(view);
    if (renderer == "quick")
      QVERIFY(quick);
    QSignalSpy shown(&widget, &RM::VideoBackgroundWidget::frameUpdated);
    auto send = [&](int id, QColor topLeft, QColor bottomRight) {
      QImage frame(8, 8, QImage::Format_RGB32);
      frame.fill(Qt::green);
      QPainter painter(&frame);
      painter.fillRect(0, 0, 4, 4, topLeft);
      painter.fillRect(4, 4, 4, 4, bottomRight);
      painter.end();
      emit widget.getVideoReceiver()->imageReceivedTimed(id, frame, 0, 0, 0, 0, 0, 0);
    };
    auto corner = [&]() {
      QImage image;
      if (quick)
        image = quick->grabFramebuffer();
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
      else if (rhi)
        image = rhi->grabFramebuffer();
#endif
      return image.isNull() ? QColor() : image.pixelColor(image.width()/8, image.height()/8);
    };
    send(1, Qt::red, Qt::blue);
    QTRY_COMPARE(shown.size(), 1);
    QCOMPARE(corner(), QColor(Qt::red));
    widget.setCurrentRobotId(106);
    QTRY_COMPARE(corner(), QColor(Qt::blue));
    widget.resize(320, 180);
    QTRY_COMPARE(view->size(), widget.size());
    QCOMPARE(corner(), QColor(Qt::blue));
    QCOMPARE(shown.size(), 1);
    send(2, Qt::blue, Qt::yellow);
    send(3, Qt::red, Qt::white);
    QTRY_COMPARE(shown.size(), 2);
    QCOMPARE(corner(), QColor(Qt::white));
    QCOMPARE(widget.droppedFrameCount(), 1ull);
    widget.stopVideo();
    QTRY_COMPARE(corner(), QColor(Qt::black));
    QCOMPARE(widget.presentedFrameCount(), 2ull);
    widget.playUrl("udp://127.0.0.1:0");
    send(4, Qt::red, Qt::yellow);
    QTRY_COMPARE(shown.size(), 3);
    QCOMPARE(corner(), QColor(Qt::yellow));
    QImage changed(32, 16, QImage::Format_RGBX8888);
    changed.fill(QColor(18, 69, 211));
    emit widget.getVideoReceiver()->imageReceivedTimed(5, changed, 0, 0, 0, 0, 0, 0);
    QTRY_COMPARE(shown.size(), 4);
    QCOMPARE(corner(), QColor(18, 69, 211));
    QCOMPARE(widget.presentedFrameCount(), 4ull);
    // A frame consumed by the interference overlay must also be visible
    // when the texture returns, without counting another presentation.
    widget.setSignalQuality(10);
    QTRY_VERIFY(view->isHidden());
    send(6, Qt::red, Qt::cyan);
    QTRY_COMPARE(shown.size(), 5);
    widget.setSignalQuality(100);
    QTRY_VERIFY(view->isVisible());
    QTRY_COMPARE(corner(), QColor(Qt::cyan));
    QCOMPARE(widget.presentedFrameCount(), 5ull);
#endif
  }

  void pacedUdpVideo() {
    const int seconds = qEnvironmentVariableIntValue("RM_VIDEO_BENCH_SECONDS");
    if (seconds <= 0)
      QSKIP("Set RM_VIDEO_BENCH_SECONDS and RM_HEVC_SAMPLE for the UDP benchmark");
    QVERIFY(seconds <= 600);
    QFile file(qEnvironmentVariable("RM_HEVC_SAMPLE"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const auto data = file.readAll();
    const QByteArray aud = QByteArray::fromHex("000000014601");
    QList<QByteArray> units;
    for (qsizetype pos = data.indexOf(aud); pos >= 0;) {
      const auto next = data.indexOf(aud, pos + aud.size());
      units.append(data.mid(pos, next < 0 ? -1 : next - pos));
      pos = next;
    }
    QCOMPARE(units.size(), 120);
    // 可选启用主窗口和本地独立 MQTT，视频走随机 UDP 端口。
    const bool hud = qEnvironmentVariableIntValue("RM_VIDEO_BENCH_HUD") == 1;
    const bool services = hud && qEnvironmentVariableIntValue("RM_VIDEO_BENCH_SERVICES") == 1;
    const auto oldHost = qgetenv("RM_MQTT_BROKER");
    const auto oldPort = qgetenv("RM_MQTT_PORT");
    const auto oldUrl = qgetenv("RM_VIDEO_STREAM_URL");
    auto restoreEnv = qScopeGuard([&] {
      if (!services)
        return;
      const auto restore = [](const char *name, const QByteArray &old) {
        if (old.isNull())
          qunsetenv(name);
        else
          qputenv(name, old);
      };
      restore("RM_MQTT_BROKER", oldHost);
      restore("RM_MQTT_PORT", oldPort);
      restore("RM_VIDEO_STREAM_URL", oldUrl);
    });
    QProcess broker;
    auto stopBroker = qScopeGuard([&] {
      if (broker.state() != QProcess::NotRunning) {
        broker.kill();
        broker.waitForFinished();
      }
    });
    if (services) {
      QTcpServer probe;
      QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
      const auto tcpPort = probe.serverPort();
      probe.close();
      const auto exe = qEnvironmentVariable("RM_MOSQUITTO_EXE", "C:/Program Files/mosquitto/mosquitto.exe");
      broker.start(exe, {"-p", QString::number(tcpPort)});
      QVERIFY(broker.waitForStarted(3000));
      QTcpSocket check;
      check.connectToHost(QHostAddress::LocalHost, tcpPort);
      QVERIFY(check.waitForConnected(3000));
      QVERIFY(broker.state() == QProcess::Running);
      qputenv("RM_MQTT_BROKER", "127.0.0.1");
      qputenv("RM_MQTT_PORT", QByteArray::number(tcpPort));
      qputenv("RM_VIDEO_STREAM_URL", "udp://127.0.0.1:0");
    }
    std::unique_ptr<QWidget> window;
    if (hud) {
      Q_INIT_RESOURCE(qml);
      Q_INIT_RESOURCE(resources);
      window = std::make_unique<RM::MainWindow>(nullptr, services);
    } else {
      window = std::make_unique<RM::VideoBackgroundWidget>();
    }
    auto *video = hud ? window->findChild<RM::VideoBackgroundWidget *>()
                      : qobject_cast<RM::VideoBackgroundWidget *>(window.get());
    QVERIFY(video);
    auto &widget = *video;
    window->resize(1920, 1080);
    if (services)
      window->showFullScreen();
    else
      window->show();
    if (hud) {
      QTest::qWait(150);
      const auto panels = window->findChildren<QQuickWidget *>();
      QVERIFY(!panels.isEmpty());
      for (auto *panel : panels)
        QVERIFY2(panel->status() != QQuickWidget::Error, qPrintable(panel->source().toString()));
      QTest::keyClick(window.get(), Qt::Key_T, Qt::ControlModifier);
      QTest::qWait(150);
      QVERIFY(!static_cast<RM::MainWindow *>(window.get())->tacticalLargeMapMode());
    }
    QVERIFY(widget.isVisible());
    auto *rx = widget.getVideoReceiver();
    if (services) {
      auto *network = window->findChild<RM::NetworkManager *>();
      QVERIFY(network);
      QTRY_VERIFY_WITH_TIMEOUT(network->isMqttConnected(), 5000);
    } else {
      widget.playUrl("udp://127.0.0.1:0");
    }
    QTRY_VERIFY(rx->isListening());
    QSignalSpy performance(rx, &RM::VideoReceiver::performanceUpdated);
    // Optional live HUD load, isolated from any running client and broker.
    const auto python = qEnvironmentVariable("RM_VIDEO_BENCH_PYTHON");
    QProcess publisher;
    QTimer stepTimer;
    auto stopPublisher = qScopeGuard([&] {
      if (publisher.state() == QProcess::NotRunning)
        return;
      publisher.write("quit\n");
      if (!publisher.waitForFinished(2000)) {
        publisher.kill();
        publisher.waitForFinished();
      }
    });
    auto *game = window->findChild<GameData *>();
    const auto demoFresh = [&] {
      return game && game->gameStatusFreshness() == TelemetryTiming::Fresh &&
             game->robotPositionFreshness() == TelemetryTiming::Fresh &&
             game->robotHealthFreshness() == TelemetryTiming::Fresh &&
             game->radarFreshness() == TelemetryTiming::Fresh;
    };
    if (!python.isEmpty()) {
      QVERIFY(services);
      publisher.setProcessChannelMode(QProcess::ForwardedErrorChannel);
      publisher.setStandardOutputFile(QProcess::nullDevice());
      publisher.start(python, {qEnvironmentVariable("RM_VIDEO_BENCH_SCRIPT", "sim/manual_freshness.py"), "--port",
                               qEnvironmentVariable("RM_MQTT_PORT"), "--robot", "3"});
      QVERIFY(publisher.waitForStarted(3000));
      QTRY_VERIFY_WITH_TIMEOUT(demoFresh(), 5000);
      // Exercise changes to HUD values and marker positions, not just freshness.
      connect(&stepTimer, &QTimer::timeout, &publisher, [&publisher] {
        if (publisher.state() == QProcess::Running)
          publisher.write("step\n");
      });
      stepTimer.start(200);
    }
    if (services)
      QVERIFY(rx->listeningPort() != RM::VIDEO_UDP_PORT);
    const auto port = rx->listeningPort();
    QVERIFY(QMetaObject::invokeMethod(rx->decoder(), [] {}, Qt::BlockingQueuedConnection));
    QVERIFY(rx->decoder()->isInitialized());
    QCoreApplication::processEvents();
    using Clock = std::chrono::steady_clock;
    const int count = seconds * 60;
    int errors = 0;
    const auto start = Clock::now();
    std::thread sender([&] {
      QUdpSocket tx;
      tx.setProxy(QNetworkProxy::NoProxy);
      for (int id = 0; id < count; ++id) {
        std::this_thread::sleep_until(start + std::chrono::nanoseconds(id * 1000000000LL / 60));
        const auto &unit = units.at(id % units.size());
        for (int off = 0; off < unit.size(); off += 1392) {
          const auto packet = datagram(id, off / 1392, unit.size(), unit.mid(off, 1392));
          if (tx.writeDatagram(packet, QHostAddress::LocalHost, port) != packet.size())
            ++errors;
        }
      }
    });
    QEventLoop loop;
    QTimer::singleShot(seconds * 1000, Qt::PreciseTimer, &loop, &QEventLoop::quit);
    loop.exec();
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    stepTimer.stop();
    const auto painted = widget.presentedFrameCount();
    const auto uiDrops = widget.droppedFrameCount();
    const auto queueDrops = rx->decodeQueueDrops();
    const auto decoded = rx->decoder()->getDecodedFrameCount();
    const auto assembled = rx->totalFramesAssembled();
    sender.join();
    qInfo().nospace() << "BENCH seconds=" << elapsed << " sent=" << count
                      << " assembled=" << assembled << " rgb_output=" << decoded
                      << " painted=" << painted << " queue_drops=" << queueDrops
                      << " ui_drops=" << uiDrops
                      << " paint_fps=" << painted / elapsed
                      << " packet_to_paint_ms=" << widget.avgPacketToPresentMs()
                      << " demo_data=" << !python.isEmpty()
                      << " services=" << services << " hud=" << hud << " size=" << widget.size();
    if (!python.isEmpty()) {
      QVERIFY(publisher.state() == QProcess::Running);
      QVERIFY(demoFresh());
    }
    QCOMPARE(errors, 0);
    if (seconds >= 3) {
      QVERIFY(!performance.isEmpty());
      if (hud) {
        bool updated = false;
        for (auto *panel : window->findChildren<QQuickWidget *>())
          if (auto *root = panel->rootObject())
            updated |= root->property("videoPaintFps").toDouble() > 0;
        QVERIFY(updated);
      }
    }
    if (qEnvironmentVariableIsSet("RM_VIDEO_BENCH_MIN_FPS")) {
      bool valid = false;
      const double minimum = qEnvironmentVariable("RM_VIDEO_BENCH_MIN_FPS").toDouble(&valid);
      QVERIFY(valid && minimum > 0 && minimum <= 60);
      QVERIFY2(painted / elapsed >= minimum, "Average paint FPS below RM_VIDEO_BENCH_MIN_FPS");
    }
    QVERIFY(painted > 0);
    QVERIFY(painted <= quint64(decoded));
    QVERIFY(decoded <= int(assembled));
  }

  void testReorderDuplicateWrapAndLatePackets() {
    RM::VideoReceiver rx;
    QVERIFY(rx.startListening(0));
    QSignalSpy ready(&rx, &RM::VideoReceiver::hevcDataReady);
    QUdpSocket tx;
    const QByteArray a(1392, 'a'), b(1392, 'b'), c(1392, 'c'), d(824, 'd');
    for (int k : {3, 1, 1, 0, 2}) {
      const QList<QByteArray> parts{a,b,c,d};
      QVERIFY(sendLocal(tx, rx, datagram(65535, k, 5000, parts[k])));
    }
    QVERIFY(sendLocal(tx, rx, datagram(0, 0, 1, "x")));
    QVERIFY(sendLocal(tx, rx, datagram(0, 0, 1, "x")));
    QVERIFY(sendLocal(tx, rx, datagram(65535, 0, 1, "z")));
    QVERIFY(sendLocal(tx, rx, datagram(1, 0, 1, "y")));
    QTRY_COMPARE(ready.count(), 3);
    QCOMPARE(ready[0][1].toByteArray(), a + b + c + d);
    QCOMPARE(ready[1][0].toUInt(), 0u);
    QCOMPARE(ready[2][0].toUInt(), 1u);
    QCOMPARE(rx.totalGapEvents(), 0u);
  }

  void testRejectMalformedAndContinue() {
    RM::VideoReceiver rx;
    QVERIFY(rx.startListening(0));
    QSignalSpy ready(&rx, &RM::VideoReceiver::hevcDataReady);
    QUdpSocket tx;
    const QList<QByteArray> cases{
        QByteArray(7, 'x'), datagram(1, 0, 0, ""), datagram(2, 0, 1393, QByteArray(1393,'z')),
        datagram(3, 0, 0, "x"), datagram(4, 0, 1, "xx"),
        datagram(5, 0, 3, "ab"), datagram(5, 1, 3, "cd"),
        datagram(6, 0, 3, "a"), datagram(6, 2, 3, "bc"),
        datagram(7, 0, 2, "a"), datagram(7, 0, 2, "b"), datagram(7, 1, 2, "c"),
        datagram(8, 0, 2, "a"), datagram(8, 1, 3, "xy"), datagram(8, 1, 2, "b"),
        datagram(9, 0, 1, "z")};
    for (const auto &p : cases)
      QVERIFY(sendLocal(tx, rx, p));
    QTRY_COMPARE(ready.count(), 2);
    QCOMPARE(ready[0][1].toByteArray(), QByteArray("ab"));
    QCOMPARE(ready[1][0].toUInt(), 9u);
  }

  void testTimeoutWithoutMoreTrafficAndRebind() {
    RM::VideoReceiver rx;
    QVERIFY(rx.startListening(0));
    QUdpSocket tx;
    QVERIFY(sendLocal(tx, rx, datagram(11, 0, 2, "a")));
    QTRY_COMPARE_WITH_TIMEOUT(rx.totalTimeoutFrames(), 1u, 2000);
    QCOMPARE(rx.totalFramesAssembled(), 0u);
    QVERIFY(sendLocal(tx, rx, datagram(12, 0, 1, "x")));
    QTRY_COMPARE(rx.totalFramesAssembled(), 1u);
    QVERIFY(sendLocal(tx, rx, datagram(13, 0, 2, "b")));
    QTRY_COMPARE(rx.totalPacketsReceived(), 3ull);
    rx.stopListening();
    QVERIFY(rx.startListening(0));
    QVERIFY(sendLocal(tx, rx, datagram(13, 1, 2, "c")));
    QVERIFY(sendLocal(tx, rx, datagram(14, 0, 1, "d")));
    QTRY_COMPARE(rx.totalFramesAssembled(), 2u);
    QCOMPARE(rx.totalGapEvents(), 0u);
  }

  void videoConnectionTracksOnlyCompleteFrames() {
    RM::VideoReceiver rx;
    QSignalSpy changes(&rx, &RM::VideoReceiver::videoOnlineChanged);
    QVERIFY(rx.startListening(0));
    QUdpSocket tx;
    for (int i = 1; i <= 3; ++i)
      QVERIFY(sendLocal(tx, rx, datagram(i, 0, 1, "x")));
    QTRY_COMPARE(rx.totalFramesAssembled(), 3u);
    QCOMPARE(changes.size(), 1);
    QVERIFY(changes.at(0).at(0).toBool());
    QTest::qWait(800);
    QVERIFY(sendLocal(tx, rx, datagram(4, 0, 2, "a")));
    QTRY_COMPARE_WITH_TIMEOUT(changes.size(), 2, 1400);
    QVERIFY(!changes.at(1).at(0).toBool());
    QVERIFY(sendLocal(tx, rx, datagram(5, 0, 1, "x")));
    QTRY_COMPARE(changes.size(), 3);
    QVERIFY(changes.at(2).at(0).toBool());
    rx.stopListening();
    QCOMPARE(changes.size(), 4);
    QVERIFY(!changes.at(3).at(0).toBool());
  }

  void testLatestFrameWhileGuiIsBusy() {
    RM::VideoBackgroundWidget widget;
    widget.resize(96, 64);
    widget.playUrl("udp://127.0.0.1:0");
    auto *rx = widget.getVideoReceiver();
    QVERIFY(rx->isListening());
    QSignalSpy shown(&widget, &RM::VideoBackgroundWidget::frameUpdated);
    // 此处只在测试里暂停 GUI 事件循环，模拟绘制繁忙。
    QVERIFY(QMetaObject::invokeMethod(rx, [rx]() {
      for (int id = 101; id <= 103; ++id) {
        QImage image(8, 8, QImage::Format_RGB32);
        image.fill(qRgb(id, 0, 0));
        emit rx->imageReceivedTimed(id, image, id, id, id, id, id, id);
      }
    }, Qt::BlockingQueuedConnection));
    QCOMPARE(widget.droppedFrameCount(), 2ull);
    QImage canvas(widget.size(), QImage::Format_RGB32);
    widget.render(&canvas);
    QCOMPARE(shown.count(), 1);
    QCOMPARE(qRed(qvariant_cast<QImage>(shown[0][0]).pixel(0,0)), 103);
    QCOMPARE(widget.presentedFrameCount(), 1ull);
    QCoreApplication::processEvents();
    widget.render(&canvas);
    QCOMPARE(shown.count(), 1);
  }

  void testShouldRotateVideo180ForRobotId_data() {
    QTest::addColumn<int>("robotId");
    QTest::addColumn<bool>("expected");

    QTest::newRow("red-aerial") << 6 << true;
    QTest::newRow("blue-aerial") << 106 << true;
    QTest::newRow("red-hero") << 1 << false;
    QTest::newRow("blue-infantry") << 103 << false;
  }

  void testShouldRotateVideo180ForRobotId() {
    QFETCH(int, robotId);
    QFETCH(bool, expected);

    QCOMPARE(RM::VideoBackgroundWidget::shouldRotateVideo180ForRobotId(robotId),
             expected);
  }

  void testSetCurrentRobotIdUpdatesRotationState() {
    RM::VideoBackgroundWidget widget;

    widget.setCurrentRobotId(6);
    QVERIFY(widget.rotatesVideo180());

    widget.setCurrentRobotId(106);
    QVERIFY(widget.rotatesVideo180());

    widget.setCurrentRobotId(3);
    QVERIFY(!widget.rotatesVideo180());
  }
};

QTEST_MAIN(TestVideoBackgroundWidget)
#include "test_video_background_widget.moc"
