#include "widgets/VideoBackgroundWidget.h"
#include <QtTest>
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
