// SPDX-License-Identifier: MIT
#include "../../src/network/HevcDecoder.h"
#include <QtTest>
#include <chrono>
#include <thread>

namespace RM {
class TestHevcDecoder : public QObject {
  Q_OBJECT
  using Backend = HevcDecoder::Backend;

private slots:
  void cleanup() { qunsetenv("RM_HEVC_BACKEND"); }

  void formatSelection() {
    HevcDecoder d;
    AVCodecContext ctx{};
    ctx.opaque = &d;
    d.m_hwFormat = AV_PIX_FMT_D3D11;
    const AVPixelFormat hw[] = {AV_PIX_FMT_NV12, AV_PIX_FMT_D3D11, AV_PIX_FMT_NONE};
    QCOMPARE(d.selectFormat(&ctx, hw), AV_PIX_FMT_D3D11);
    QCOMPARE(d.selectFormat(&ctx, hw + 2), AV_PIX_FMT_NONE);
    QVERIFY(d.m_formatRejected);
  }

  void startupAndReset() {
    qputenv("RM_HEVC_BACKEND", "software");
    HevcDecoder d;
    QVERIFY(d.initialize());
    QVERIFY(d.initialize());
    QVERIFY(!d.m_confirmed);
    QVERIFY(d.decode({}).isNull());
    d.resetStreamState();
    QVERIFY(d.m_needKeyframe);
    QVERIFY(!d.m_confirmed);
    QCOMPARE(d.getDecodedFrameCount(), 0);
  }

  void paddedNv12AndSharedRgbStorage() {
    HevcDecoder d;
    AVFrame src{};
    src.format = AV_PIX_FMT_NV12;
    src.colorspace = AVCOL_SPC_SMPTE170M;
    src.color_range = AVCOL_RANGE_MPEG;
    src.width = 8;
    src.height = 2;
    src.linesize[0] = src.linesize[1] = 32;
    uint8_t y[128] = {16, 16, 235, 235, 81, 81, 16, 16};
    uint8_t uv[128] = {128, 128, 128, 128, 90, 240, 128, 128};
    y[32] = 235;
    src.data[0] = y;
    src.data[1] = uv;
    const QImage first = d.convertToQImage(&src);
    QCOMPARE(first.size(), QSize(8, 2));
    QVERIFY(qRed(first.pixel(0, 0)) <= 3);
    QVERIFY(qBlue(first.pixel(3, 0)) >= 250);
    QVERIFY(qRed(first.pixel(0, 1)) >= 250);
    const auto red = first.pixel(5, 0);
    QVERIFY(qRed(red) >= 250 && qGreen(red) <= 4 && qBlue(red) <= 4);
    y[0] = 235;
    QList<QImage> held;
    for (int i = 0; i < 5; ++i)
      held.append(d.convertToQImage(&src));
    QVERIFY(qRed(held.last().pixel(0, 0)) >= 250);
    QVERIFY(qRed(first.pixel(0, 0)) <= 3);
  }

  void decodeSample_data() {
    QTest::addColumn<QByteArray>("mode");
    QTest::newRow("auto") << QByteArray("auto");
    QTest::newRow("dxva2") << QByteArray("dxva2");
    QTest::newRow("software") << QByteArray("software");
  }

  void decodeSample() {
    QFETCH(QByteArray, mode);
    if (!qEnvironmentVariableIsSet("RM_HEVC_SAMPLE"))
      QSKIP("Set RM_HEVC_SAMPLE to a 120-frame 1080p Annex-B HEVC file");
    QFile file(qEnvironmentVariable("RM_HEVC_SAMPLE"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const auto data = file.readAll();
    qputenv("RM_HEVC_BACKEND", mode);
    HevcDecoder d;
    QVERIFY(d.initialize());
    QVERIFY(!d.m_confirmed);
    int frames = 0;
    bool correct = true;
    connect(&d, &HevcDecoder::frameDecoded, this, [&](const QImage &image) {
      ++frames;
      correct &= image.size() == QSize(1920, 1080) && d.m_confirmed;
    });
    QElapsedTimer timer;
    timer.start();
    for (int i = 0; i < 3; ++i) {
      for (qsizetype pos = 0; pos < data.size(); pos += 32768)
        d.decode(data.mid(pos, 32768));
      d.flush();
      QCOMPARE(frames, 120 * (i + 1));
      QVERIFY(correct);
    }
    qInfo() << "requested" << mode << "actual" << d.backendName()
            << "images" << frames << "offline_fps" << frames * 1e9 / timer.nsecsElapsed();
    QCOMPARE(d.getDecodedFrameCount(), frames);
    if (mode == "software")
      QVERIFY(d.m_backend == Backend::Software);
  }

  void completeUdpUnitsAndRecovery() {
    if (!qEnvironmentVariableIsSet("RM_HEVC_SAMPLE"))
      QSKIP("Set RM_HEVC_SAMPLE to the 120-frame 1080p HEVC fixture");
    QFile file(qEnvironmentVariable("RM_HEVC_SAMPLE"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const auto data = file.readAll();
    const auto aud = QByteArray::fromHex("000000014601");
    const auto second = data.indexOf(aud, aud.size());
    const auto third = data.indexOf(aud, second + aud.size());
    QVERIFY(second > 0 && third > second);
    const auto key = data.left(second);
    const auto predicted = data.mid(second, third - second);
    qputenv("RM_HEVC_BACKEND", "software");
    HevcDecoder d;
    QVERIFY(d.initialize());
    // 无 B 帧的完整 UDP 帧应立即输出，不必等下一帧边界。
    QCOMPARE(d.decodeAccessUnit(key).size(), QSize(1920, 1080));
    QCOMPARE(d.decodeAccessUnit(predicted).size(), QSize(1920, 1080));
    QVERIFY(d.m_times.codecNs > 0 && d.m_times.convertNs > 0);
    QCOMPARE(d.m_times.downloadNs.load(), 0);
    d.resetStreamState();
    QVERIFY(d.decodeAccessUnit(predicted).isNull());
    QCOMPARE(d.decodeAccessUnit(key).size(), QSize(1920, 1080));
    QCOMPARE(d.getDecodedFrameCount(), 3);
    QCOMPARE(d.m_times.resets.load(), 1);
    const auto fourth = data.indexOf(aud, third + aud.size());
    QVERIFY(fourth > third);
    QVERIFY(d.decodeAccessUnit(predicted, true).isNull());
    QCOMPARE(d.m_times.skipped.load(), 1);
    QCOMPARE(d.m_times.frames.load(), 4);
    QCOMPARE(d.m_times.outputs.load(), 3);
    QCOMPARE(d.decodeAccessUnit(data.mid(third, fourth - third)).size(), QSize(1920, 1080));
    QCOMPARE(d.m_times.frames.load(), 5);
  }

  void pacedStream() {
    if (!qEnvironmentVariableIsSet("RM_HEVC_PACED"))
      QSKIP("Opt in with RM_HEVC_PACED=1 and RM_HEVC_SAMPLE");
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
    qputenv("RM_HEVC_BACKEND", "auto");
    HevcDecoder d;
    QVERIFY(d.initialize());
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    int live = 0;
    constexpr int count = 1800;
    for (int i = 0; i < count; ++i) {
      std::this_thread::sleep_until(start + std::chrono::nanoseconds(i * 1000000000LL / 60));
      if (!d.decode(units[i % units.size()]).isNull())
        ++live;
    }
    d.flush();
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    qInfo() << "paced backend" << d.backendName() << "seconds" << seconds
            << "live" << live << "including_flush" << d.getDecodedFrameCount()
            << "fps" << d.getDecodedFrameCount() / seconds;
    QCOMPARE(d.getDecodedFrameCount(), count);
  }

  void runtimeRecovery_data() {
    QTest::addColumn<QByteArray>("mode");
    QTest::newRow("d3d11va-first") << QByteArray("auto");
    QTest::newRow("dxva2-first") << QByteArray("dxva2");
  }

  void runtimeRecovery() {
    QFETCH(QByteArray, mode);
    if (!qEnvironmentVariableIsSet("RM_HEVC_SAMPLE"))
      QSKIP("Set RM_HEVC_SAMPLE for recovery check");
    QFile file(qEnvironmentVariable("RM_HEVC_SAMPLE"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    const auto data = file.readAll();
    qputenv("RM_HEVC_BACKEND", mode);
    HevcDecoder d;
    QVERIFY(d.initialize());
    QVERIFY(!d.decode(data.left(data.size() / 3)).isNull());
    if (d.m_backend == Backend::Software)
      QSKIP("No working hardware backend");
    int switches = 0;
    while (d.m_backend != Backend::Software) {
      QVERIFY(++switches <= 2);
      auto prev = d.m_backend;
      // 故意让返回帧格式不匹配，走与运行时硬件异常相同的处理分支。
      d.m_hwFormat = AV_PIX_FMT_NONE;
      d.decode(data.mid(data.size() / 3));
      QVERIFY(d.m_backend != prev);
      if (prev != d.m_preferred)
        QVERIFY(d.m_backend == Backend::Software);
      QVERIFY(d.isInitialized());
      d.resetStreamState();
      QVERIFY(!d.decode(data.left(data.size() / 3)).isNull());
    }
    d.resetStreamState();
    int before = d.getDecodedFrameCount();
    QVERIFY(!d.decode(data).isNull());
    d.flush();
    QCOMPARE(d.getDecodedFrameCount() - before, 120);
  }
};
} // namespace RM

QTEST_GUILESS_MAIN(RM::TestHevcDecoder)
#include "test_hevc_decoder.moc"
