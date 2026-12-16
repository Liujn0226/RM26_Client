#include "network/MqttManager.h"
#ifdef RM_HAS_MQTT
#include "network/NetworkManager.h"
#include <QTcpServer>
#include <QTcpSocket>
#include "robomaster.pb.h"

namespace {
using Network = RM::NetworkManager;

QByteArray wrapBlock(const QByteArray &data) {
  robomaster::CustomByteBlock block;
  block.set_data(data.constData(), static_cast<size_t>(data.size()));
  return QByteArray::fromStdString(block.SerializeAsString());
}

bool receiveBlock(Network &network, const QByteArray &wire) {
  const QString topic = QStringLiteral("CustomByteBlock");
  return QMetaObject::invokeMethod(&network, "processMqttMessage",
                                   Qt::DirectConnection, Q_ARG(QString, topic),
                                   Q_ARG(QByteArray, wire));
}

// 仅用于测试，不约定生产环境的队内格式。
Network::CustomBlockRoute classifyFixture(const QByteArray &data) {
  using Route = Network::CustomBlockRoute;
  if (data.startsWith("TEST")) return Route::Team;
  if (data.startsWith("BAD")) return Route::Reject;
  if (data.size() == 28 && data.front() == 0) return Route::LegacyStatus;
  return Route::Video;
}
} // namespace
#endif

#include <QSignalSpy>
#include <QTimer>
#include <QtTest>

class TestMqttManager : public QObject {
  Q_OBJECT

private slots:
#ifdef RM_HAS_MQTT
  void testRetryPolicyUsesBrokerReturnCodes() {
    MqttManager manager;
    auto *timer = manager.findChild<QTimer *>();
    QVERIFY(timer && timer->isSingleShot());
    QVERIFY(timer->interval() > 0 && timer->interval() <= 250);
    for (int rc : {-1, -3, 3, 136, -1, -1}) {
      QVERIFY(QMetaObject::invokeMethod(&manager, "onConnectCompleted",
                                        Qt::DirectConnection, Q_ARG(int, rc)));
      QVERIFY(timer->isActive());
    }
    for (int rc : {1, 2, 4, 5, 133, 134, 135, MQTT_BAD_SUBSCRIBE}) {
      QVERIFY(QMetaObject::invokeMethod(&manager, "onConnectCompleted",
                                        Qt::DirectConnection, Q_ARG(int, rc)));
      QVERIFY(!timer->isActive());
      QVERIFY(!manager.isConnected());
    }
  }

  void testPartialSubscriptionRefusalDoesNotReportReady() {
    // 最小 MQTT 3.1.1 测试端，只处理本例的短 CONNECT 与双主题 SUBSCRIBE。
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    connect(&server, &QTcpServer::newConnection, &server, [&server]() {
      auto *socket = server.nextPendingConnection();
      connect(socket, &QTcpSocket::readyRead, socket, [socket]() {
        if (socket->bytesAvailable() < 2)
          return;
        const int size = 2 + static_cast<quint8>(socket->peek(2).at(1));
        if (socket->bytesAvailable() < size)
          return;
        const auto packet = socket->read(size);
        if (packet[0] == 0x10) {
          socket->write(QByteArray::fromHex("20020000")); // CONNACK 成功
        } else if (static_cast<quint8>(packet[0]) == 0x82) {
          // SUBACK 沿用报文 ID，第一个主题成功，第二个拒绝。
          socket->write(QByteArray::fromHex("9004") + packet.mid(2, 2) +
                        QByteArray::fromHex("0180"));
        }
      });
    });
    MqttManager manager;
    QSignalSpy completed(&manager, &MqttManager::connectCompleted);
    QSignalSpy changed(&manager, &MqttManager::connectionStateChanged);
    manager.connectToBrokerAsync(
        QStringLiteral("tcp://127.0.0.1:%1").arg(server.serverPort()),
        QStringLiteral("test"), {QStringLiteral("a"), QStringLiteral("b")});
    QTRY_COMPARE_WITH_TIMEOUT(completed.count(), 1, 2000);
    QVERIFY(!completed.first().at(0).toBool());
    QVERIFY(completed.first().at(1).toString().contains("subscription refused"));
    QVERIFY(changed.isEmpty());
    QVERIFY(!manager.isConnected());
    QVERIFY(!manager.findChild<QTimer *>()->isActive());
  }

  void testStopIgnoresInFlightConnection() {
    MqttManager manager;
    QSignalSpy completed(&manager, &MqttManager::connectCompleted);
    QSignalSpy attempts(&manager, &MqttManager::connectingStarted);
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    manager.connectToBrokerAsync(
        QStringLiteral("tcp://127.0.0.1:%1").arg(server.serverPort()),
        QStringLiteral("cancel-test"));
    manager.disconnect();
    QTest::qWait(450);
    QCOMPARE(attempts.count(), 1);
    QCOMPARE(completed.count(), 0);
    QVERIFY(!manager.isConnected());
  }

  void testCustomBlockRoutesAndLimits() {
    GameData game;
    game.setMyRobotId(1);
    Network network(&game);
    QSignalSpy video(&network, &Network::customVideoPayloadReceived);
    QSignalSpy team(&network, &Network::customByteBlockReceived);
    QSignalSpy legacy(&game, &GameData::robotCustomDataUpdated);

    const QByteArray camera = QByteArray::fromHex("0000000167").leftJustified(299, '\0')
                              + char(42);
    QVERIFY(receiveBlock(network, wrapBlock(camera)));
    QCOMPARE(video.takeFirst().first().toByteArray(), camera);

    network.setCustomBlockClassifier(classifyFixture);
    const QByteArray packet = QByteArray("TEST").leftJustified(300, '\0');
    QVERIFY(wrapBlock(packet).size() > 300);
    QVERIFY(receiveBlock(network, wrapBlock(packet)));
    QVERIFY(receiveBlock(network, wrapBlock(packet.left(28))));
    QCOMPARE(team.count(), 2);
    QCOMPARE(team.at(0).first().toByteArray(), packet);
    QCOMPARE(team.at(1).first().toByteArray(), packet.left(28));
    QCOMPARE(video.count(), 0);
    QCOMPARE(legacy.count(), 0);

    QVERIFY(receiveBlock(network, wrapBlock(QByteArray(28, '\0'))));
    QCOMPARE(legacy.count(), 1);
    QCOMPARE(video.count(), 0);
    QVERIFY(receiveBlock(network, wrapBlock(camera.left(40))));
    QVERIFY(receiveBlock(network, wrapBlock(QByteArray::fromHex("0aac02") + camera)));
    QCOMPARE(video.count(), 2);
    QCOMPARE(video.at(0).first().toByteArray(), camera.left(40));
    QCOMPARE(video.at(1).first().toByteArray(), camera);
    QVERIFY(receiveBlock(network, wrapBlock(packet + 'x')));
    QVERIFY(receiveBlock(network, wrapBlock(QByteArray(303, 'x'))));
    QVERIFY(receiveBlock(network, wrapBlock("BAD")));
    QVERIFY(receiveBlock(network, wrapBlock({})));
    QVERIFY(receiveBlock(network, {}));
    QVERIFY(receiveBlock(network, QByteArray::fromHex("0a0301")));
    QCOMPARE(team.count(), 2);
    QCOMPARE(video.count(), 2);
    QCOMPARE(legacy.count(), 1);
  }

  void testCustomControlRejectsInvalidOrDisconnected() {
    GameData game;
    Network network(&game);
    QSignalSpy sent(&network, &Network::dataSent);
    QTest::ignoreMessage(QtWarningMsg, "CustomControl: invalid data length 0");
    QVERIFY(!network.sendCustomControl({}));
    QTest::ignoreMessage(QtWarningMsg, "CustomControl: invalid data length 61");
    QVERIFY(!network.sendCustomControl(QByteArray(61, 'x')));
    QTest::ignoreMessage(QtWarningMsg, "CustomControl: broker not connected");
    QVERIFY(!network.sendCustomControl(QByteArray(60, 'x')));
    QCOMPARE(sent.count(), 0);
  }

  void testCustomRoutesOnLocalBroker() {
    const int port = qEnvironmentVariableIntValue("RM_TEST_MQTT_PORT");
    if (!port) QSKIP("Set RM_TEST_MQTT_PORT to an isolated local test broker");
    QVERIFY(port > 0 && port <= 65535);
    const auto uri = QStringLiteral("tcp://127.0.0.1:%1").arg(port);
    GameData game;
    Network network(&game);
    network.setCustomBlockClassifier(classifyFixture);
    QSignalSpy team(&network, &Network::customByteBlockReceived);
    QSignalSpy video(&network, &Network::customVideoPayloadReceived);
    QSignalSpy sent(&network, &Network::dataSent);
    MqttManager peer;
    QSignalSpy received(&peer, &MqttManager::messageReceived);
    network.startMqtt(uri, QStringLiteral("custom-block-test"));
    QTRY_VERIFY(network.isMqttConnected());
    peer.connectToBrokerAsync(uri, QStringLiteral("custom-block-publisher"));
    QTRY_VERIFY(peer.isConnected());
    QVERIFY(peer.subscribe(QStringLiteral("CustomControl")));

    const QByteArray control = QByteArray::fromHex("0001ff").leftJustified(60, '\0');
    QVERIFY(network.sendCustomControl(control));
    QVERIFY(!network.sendCustomControl(control + 'x'));
    network.sendData(control + 'x', QHostAddress::LocalHost, 0);
    network.sendData("A", QHostAddress::LocalHost, 0);
    QTRY_COMPARE(received.count(), 2);
    QCOMPARE(sent.count(), 2);
    for (int i = 0; i < 2; ++i) {
      QCOMPARE(received.at(i).first().toString(), QStringLiteral("CustomControl"));
      const auto wire = received.at(i).last().toByteArray();
      robomaster::CustomControl msg;
      QVERIFY(msg.ParseFromArray(wire.constData(), wire.size()));
      QCOMPARE(QByteArray::fromStdString(msg.data()), i == 0 ? control : QByteArray("A"));
    }

    // 按绝对时刻每 20 ms 投递一条，核对顺序、内容和分流结果。
    QElapsedTimer elapsed;
    elapsed.start();
    for (int i = 0; i < 100; ++i) {
      const auto remaining = i * 20 - elapsed.elapsed();
      if (remaining > 0) QTest::qWait(static_cast<int>(remaining));
      const auto data = QByteArray("TEST").leftJustified(299, '\0') + char(i);
      QVERIFY(peer.publish(QStringLiteral("CustomByteBlock"), wrapBlock(data), 0, 0));
    }
    const auto span = elapsed.elapsed();
    QTRY_COMPARE(team.count(), 100);
    qInfo() << "CustomByteBlock: 100 messages, publish span (ms)" << span;
    for (int i = 0; i < 100; ++i) {
      QCOMPARE(team.at(i).first().toByteArray(),
               QByteArray("TEST").leftJustified(299, '\0') + char(i));
    }
    QCOMPARE(video.count(), 0);
    QCOMPARE(received.count(), 2);
    peer.disconnect();
    network.stopMqtt();
  }
#endif

  void testIdentifierRejectedErrorMentionsEngineRegistration() {
#ifndef RM_HAS_MQTT
    QSKIP("Paho MQTT support is not enabled in this build");
#else
    MqttManager manager;
    QSignalSpy completedSpy(&manager, &MqttManager::connectCompleted);
    QSignalSpy errorSpy(&manager, &MqttManager::errorOccurred);

    QVERIFY(QMetaObject::invokeMethod(&manager, "onConnectCompleted",
                                      Qt::DirectConnection, Q_ARG(int, 2)));
    QCOMPARE(completedSpy.count(), 1);
    QCOMPARE(errorSpy.count(), 1);

    const QString completedError = completedSpy.at(0).at(1).toString();
    QVERIFY(completedError.contains(QStringLiteral("CONNACK(2)")));
    QVERIFY(completedError.contains(QStringLiteral("custom-client registration")));
#endif
  }

  void testInvalidClientIdDoesNotRetry() {
#ifndef RM_HAS_MQTT
    QSKIP("Paho MQTT support is not enabled in this build");
#else
    MqttManager manager;
    QSignalSpy completedSpy(&manager, &MqttManager::connectCompleted);

    QVERIFY(QMetaObject::invokeMethod(&manager, "onConnectCompleted",
                                      Qt::DirectConnection, Q_ARG(int, 133)));
    QCOMPARE(completedSpy.count(), 1);

    QTimer *reconnectTimer = manager.findChild<QTimer *>();
    QVERIFY(reconnectTimer != nullptr);
    QVERIFY(!reconnectTimer->isActive());
#endif
  }

  void testDisconnectInFailureCallbackCancelsRetryTimer() {
#ifndef RM_HAS_MQTT
    QSKIP("Paho MQTT support is not enabled in this build");
#else
    MqttManager manager;
    QSignalSpy completedSpy(&manager, &MqttManager::connectCompleted);

    connect(&manager, &MqttManager::connectCompleted, &manager,
            [&manager](bool success, const QString &) {
              if (!success) {
                manager.disconnect();
              }
            });

    QVERIFY(QMetaObject::invokeMethod(&manager, "onConnectCompleted",
                                      Qt::DirectConnection, Q_ARG(int, -1)));
    QCOMPARE(completedSpy.count(), 1);

    QTimer *reconnectTimer = manager.findChild<QTimer *>();
    QVERIFY(reconnectTimer != nullptr);
    QVERIFY(!reconnectTimer->isActive());
#endif
  }
};

QTEST_MAIN(TestMqttManager)
#include "test_mqtt_manager.moc"
