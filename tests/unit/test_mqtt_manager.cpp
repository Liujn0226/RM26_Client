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
    robomaster::GameStatus status;
    status.set_current_stage(4);
    game.updateGameStatus(status);
    QSignalSpy denied(&network, &Network::controlRejected);
    QVERIFY(!network.sendCustomControl(QByteArray(60, 'x')));
    QCOMPARE(denied.count(), 1);
    QCOMPARE(denied.first().at(1).toString(), "DISCONNECTED");
    QCOMPARE(sent.count(), 0);
  }

  void testControlGateAllRoutes() {
    GameData game;
    Network network(&game);
    QSignalSpy denied(&network, &Network::controlRejected);
    QSignalSpy sent(&network, &Network::dataSent);
    auto status = [&](int stage) {
      robomaster::GameStatus msg;
      if (stage >= 0)
        msg.set_current_stage(stage);
      msg.set_stage_countdown_sec(0);
      game.updateGameStatus(msg);
    };
    auto checkAll = [&](const QString &reason) {
      denied.clear();
      network.sendCommonCommand(3, 1);
      network.sendDartCommand(1, true, false);
      network.sendMapClickInfo(3, 1, 2);
      network.sendAssemblyCommand(1, 1);
      network.sendRobotPerformanceSelection(1, 1, 0);
      QVERIFY(!network.sendRuneActivate(1));
      QVERIFY(!network.sendCustomControl("test"));
      QVERIFY(!network.sendKeyboardMouseControl(0, 0, 0, false, false, false, 1));
      network.sendData("test", QHostAddress::LocalHost, 0);
      robomaster::RoboMasterMessage envelope;
      envelope.mutable_common_command()->set_cmd_type(3);
      network.sendData(envelope, QHostAddress::LocalHost, 0);
      envelope.mutable_map_click()->set_mode(1);
      network.sendData(envelope, QHostAddress::LocalHost, 0);
      network.sendMapMarking(1, 2, 1);
      network.sendRobotCommand(1, 3);
      const QStringList expected = {"CommonCommand", "DartCommand", "MapClickInfoNotify",
          "AssemblyCommand", "RobotPerformanceSelectionCommand", "RuneActivateCommand",
          "CustomControl", "KeyboardMouseControl", "CustomControl", "CommonCommand",
          "MapClickInfoNotify", "MapMarking", "RobotCommand"};
      QCOMPARE(denied.size(), expected.size());
      for (int i = 0; i < expected.size(); ++i) {
        QCOMPARE(denied.at(i).first().toString(), expected.at(i));
        QCOMPARE(denied.at(i).last().toString(), reason);
      }
      QCOMPARE(sent.count(), 0);
    };
    status(-1);
    status(99);
    checkAll("STAGE_UNKNOWN");
    status(3);
    status(-1);
    status(99);
    checkAll("COUNTDOWN");
    status(4);
    QCOMPARE(network.controlGate(), Network::ControlGate::Open);
    // 不处理 100 ms 刷新定时器，验证发布入口直接读取时钟。
    QTest::qSleep(GameData::kGameStatusTimeoutMs + 10);
    checkAll("STAGE_STALE");
    status(4);
    QCOMPARE(network.controlGate(), Network::ControlGate::Open);
    status(0);
    QCOMPARE(network.controlGate(), Network::ControlGate::Open);
  }

  void testControlGateOnLocalBroker() {
    const int port = qEnvironmentVariableIntValue("RM_TEST_MQTT_PORT");
    if (!port) QSKIP("Set RM_TEST_MQTT_PORT to an isolated local test broker");
    const auto uri = QStringLiteral("tcp://127.0.0.1:%1").arg(port);
    GameData game;
    Network network(&game);
    MqttManager peer;
    QSignalSpy received(&peer, &MqttManager::messageReceived);
    QSignalSpy sent(&network, &Network::dataSent);
    const QStringList topics = {"CommonCommand", "DartCommand", "MapClickInfoNotify",
        "AssemblyCommand", "RobotPerformanceSelectionCommand", "RuneActivateCommand",
        "CustomControl", "KeyboardMouseControl"};
    peer.connectToBrokerAsync(uri, "gate-observer", topics);
    network.startMqtt(uri, "gate-client");
    QTRY_VERIFY(peer.isConnected() && network.isMqttConnected());
    auto stage = [&](int value) {
      robomaster::GameStatus msg;
      msg.set_current_stage(value);
      msg.set_stage_countdown_sec(0);
      QVERIFY(peer.publish("GameStatus", QByteArray::fromStdString(msg.SerializeAsString()), 0));
    };
    network.setKeyboardMouseEnabled(true);
    network.setKeyboardMouseInputActive(true);
    auto attempt = [&]() {
      network.sendCommonCommand(3, 1);
      network.sendDartCommand(1, true, false);
      network.sendMapClickInfo(3, 1, 2);
      network.sendAssemblyCommand(1, 1);
      network.sendRobotPerformanceSelection(1, 1, 0);
      network.sendRuneActivate(1);
      network.sendCustomControl("test");
      network.sendKeyboardMouseControl(0, 0, 0, false, false, false, 1);
    };
    attempt();
    stage(3);
    QTRY_COMPARE(network.controlGate(), Network::ControlGate::Countdown);
    attempt();
    stage(4);
    QTRY_COMPARE(network.controlGate(), Network::ControlGate::Open);
    QTest::qWait(200);
    QCOMPARE(received.count(), 0);
    QCOMPARE(sent.count(), 0);
    attempt();
    QTRY_COMPARE(received.size(), topics.size());
    QCOMPARE(sent.size(), topics.size());
    for (int i = 0; i < topics.size(); ++i)
      QCOMPARE(received.at(i).first().toString(), topics.at(i));
    QTRY_COMPARE(network.controlGate(), Network::ControlGate::Stale);
    attempt();
    stage(4);
    QTRY_COMPARE(network.controlGate(), Network::ControlGate::Open);
    QTest::qWait(200);
    QCOMPARE(received.size(), topics.size());
    QCOMPARE(sent.size(), topics.size());
    network.stopMqtt();
    peer.disconnect();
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
    robomaster::GameStatus status;
    status.set_current_stage(4);
    game.updateGameStatus(status);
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
