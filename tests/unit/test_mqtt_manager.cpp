#include "network/MqttManager.h"
#ifdef RM_HAS_MQTT
#include "network/NetworkManager.h"
#include <QTcpServer>
#include <QProcess>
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
    QCOMPARE(network.controlWaitMs("CustomControl"), 0);
    QCOMPARE(sent.count(), 0);
  }

  void testCountdownEverySecondUntilConfirmedBattle() {
    GameData game;
    Network network(&game);
    QSignalSpy denied(&network, &Network::controlRejected);
    QSignalSpy sent(&network, &Network::dataSent);
    robomaster::GameStatus status;
    status.set_current_stage(4);
    game.updateGameStatus(status);
    QCOMPARE(network.controlGate(), Network::ControlGate::Open);

    status.set_current_stage(3);
    for (int seconds = 5; seconds >= 0; --seconds) {
      status.set_stage_countdown_sec(seconds);
      game.updateGameStatus(status);
      QCOMPARE(game.getGameState().gameTime, seconds);
      QCOMPARE(network.controlGate(), Network::ControlGate::Countdown);
      network.sendCommonCommand(3, seconds);
      QCOMPARE(denied.size(), 6 - seconds);
      QCOMPARE(denied.last().first().toString(), QStringLiteral("CommonCommand"));
      QCOMPARE(denied.last().last().toString(), QStringLiteral("COUNTDOWN"));
    }

    const auto lastValid = game.getGameState().lastMqttStageUpdateTime;
    status.clear_current_stage();
    status.set_is_paused(false);
    game.updateGameStatus(status);
    QCOMPARE(network.controlGate(), Network::ControlGate::Countdown);
    status.set_current_stage(99);
    game.updateGameStatus(status);
    QCOMPARE(game.getGameState().lastMqttStageUpdateTime, lastValid);
    QCOMPARE(network.controlGate(), Network::ControlGate::Countdown);
    status.set_current_stage(4);
    game.updateGameStatus(status);
    QCOMPARE(network.controlGate(), Network::ControlGate::Open);
    QCOMPARE(sent.count(), 0);
  }

  void testReconnectAndRestoreSubscriptions() {
    const auto exe = qEnvironmentVariable("RM_TEST_MOSQUITTO_EXE");
    if (exe.isEmpty()) QSKIP("Run via CTest with an isolated Mosquitto");
    QTcpServer reservation;
    QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
    const auto port = reservation.serverPort();
    reservation.close();
    QProcess broker;
    broker.setProgram(exe);
    broker.setArguments({"-p", QString::number(port)});
    broker.start();
    QVERIFY(broker.waitForStarted(3000));
    GameData game;
    Network network(&game);
    network.startMqtt(QStringLiteral("tcp://127.0.0.1:%1").arg(port), "restart-client");
    QTRY_VERIFY(network.isMqttConnected());
    auto *mqtt = network.findChild<MqttManager *>();
    QVERIFY(mqtt);
    for (int round = 1; round <= 3; ++round) {
      broker.kill();
      QVERIFY(broker.waitForFinished(3000));
      QTRY_VERIFY(!network.isMqttConnected());
      QTRY_COMPARE(game.mqttStageFreshness(), TelemetryTiming::AwaitingData);
      QElapsedTimer elapsed;
      elapsed.start();
      broker.start();
      QVERIFY(broker.waitForStarted(3000));
      QTRY_VERIFY_WITH_TIMEOUT(network.isMqttConnected(), 1500);
      const auto ready = elapsed.elapsed();
      QVERIFY(broker.state() == QProcess::Running);
      robomaster::GameStatus status;
      status.set_current_stage(round);
      QVERIFY(mqtt->publish("GameStatus", QByteArray::fromStdString(status.SerializeAsString())));
      QTRY_COMPARE(int(game.getCurrentStage()), round);
      qInfo() << "RECONNECT_RESULT round" << round << "ready_ms" << ready
              << "game_status_ms" << elapsed.elapsed();
      QVERIFY2(ready <= 1000, "MQTT subscriptions not restored within one second");
    }
    network.stopMqtt();
    broker.kill();
    QVERIFY(broker.waitForFinished(3000));
  }

  void testMapAndPerformanceOnLocalBroker() {
    const auto port = qEnvironmentVariableIntValue("RM_TEST_MQTT_PORT");
    if (!port) QSKIP("Run via CTest with an isolated Mosquitto");
    const auto uri = QStringLiteral("tcp://127.0.0.1:%1").arg(port);
    GameData game;
    game.setMyRobotId(103);
    Network network(&game);
    MqttManager peer;
    QSignalSpy messages(&peer, &MqttManager::messageReceived);
    QSignalSpy marks(&game, &GameData::mapClickReceived);
    network.startMqtt(uri, "map-client");
    peer.connectToBrokerAsync(uri, "map-observer", {"MapClickCmd", "MapClickInfoNotify",
                                                   "RobotPerformanceSelectionCommand"});
    QTRY_VERIFY(network.isMqttConnected() && peer.isConnected());
    robomaster::GameStatus status;
    status.set_current_stage(4);
    game.updateGameStatus(status);
    QVERIFY(!network.sendMapClickInfo(99, 14, 7));
    QVERIFY(!network.sendMapClickInfo(101, 29, 7));
    QVERIFY(network.sendMapClickCommand({101,107}, 14, 7.5, 3, 0, 0, 0));
    QTRY_COMPARE(messages.size(), 1);
    QCOMPARE(messages.first().first().toString(), QStringLiteral("MapClickCmd"));
    const auto bytes = messages.first().last().toByteArray();
    robomaster::MapClickCmd cmd;
    QVERIFY(cmd.ParseFromArray(bytes.constData(), bytes.size()));
    QCOMPARE(cmd.mode(), 1u);
    QCOMPARE(cmd.type(), 3u);
    QCOMPARE(QByteArray::fromStdString(cmd.robot_id()), QByteArray::fromHex("656b0000000000"));
    QVERIFY(peer.publish("MapClickInfo", bytes));
    QTRY_COMPARE(marks.size(), 1);
    QCOMPARE(marks.first()[0].toDouble(), 0.5);
    QCOMPARE(marks.first()[1].toDouble(), 0.5);
    QCOMPARE(marks.first()[2].toInt(), 3);
    cmd.set_robot_id("bad");
    QVERIFY(peer.publish("MapClickInfo", QByteArray::fromStdString(cmd.SerializeAsString())));
    robomaster::RobotPerformanceSelectionSync sync;
    sync.set_shooter(2);
    sync.set_chassis(1);
    sync.set_sentry_control(1);
    QVERIFY(peer.publish("RobotPerformanceSelectionSync", QByteArray::fromStdString(sync.SerializeAsString())));
    QTRY_COMPARE(game.getCurrentRobot()->sentryControlSelection, 1);
    QCOMPARE(game.getCurrentRobot()->shooterPerformanceSelection, 2);
    QCOMPARE(game.getCurrentRobot()->chassisPerformanceSelection, 1);
    sync.clear_chassis();
    sync.set_shooter(0);
    sync.set_sentry_control(9);
    QVERIFY(peer.publish("RobotPerformanceSelectionSync", QByteArray::fromStdString(sync.SerializeAsString())));
    QTRY_COMPARE(game.getCurrentRobot()->shooterPerformanceSelection, 0);
    QCOMPARE(game.getCurrentRobot()->chassisPerformanceSelection, 1);
    QCOMPARE(game.getCurrentRobot()->sentryControlSelection, 1);
    game.setMyRobotId(4);
    QCOMPARE(game.getCurrentRobot()->sentryControlSelection, -1);
    sync.set_shooter(4);
    QVERIFY(peer.publish("RobotPerformanceSelectionSync", QByteArray::fromStdString(sync.SerializeAsString())));
    QTRY_COMPARE(game.getCurrentRobot()->shooterPerformanceSelection, 4);
    QCOMPARE(marks.size(), 1);
    QCOMPARE(messages.size(), 1);
    peer.disconnect();
    network.stopMqtt();
  }

  void testKeyboardReadOnlyAcrossSessionsOnLocalBroker() {
    const int port = qEnvironmentVariableIntValue("RM_TEST_MQTT_PORT");
    if (!port) QSKIP("Set RM_TEST_MQTT_PORT to an isolated local test broker");
    const auto uri = QStringLiteral("tcp://127.0.0.1:%1").arg(port);
    MqttManager observer;
    QSignalSpy frames(&observer, &MqttManager::messageReceived);
    observer.connectToBrokerAsync(uri, "readonly-observer", {"KeyboardMouseControl"});
    QTRY_VERIFY(observer.isConnected());

    // 上一次会话退出时仍为开启状态，新会话仍需重新确认。
    for (int session = 0; session < 2; ++session) {
      GameData game;
      Network network(&game);
      network.startMqtt(uri, QStringLiteral("readonly-client-%1").arg(session));
      QTRY_VERIFY(network.isMqttConnected());
      robomaster::GameStatus battle;
      battle.set_current_stage(4);
      game.updateGameStatus(battle);
      QCOMPARE(network.controlGate(), Network::ControlGate::Open);
      network.setKeyboardMouseInputActive(true);
      QVERIFY(!network.isKeyboardMouseEnabled());
      const auto press = [&]() {
        return network.sendKeyboardMouseControl(7, -2, 1, true, false, false, 1);
      };
      QVERIFY(!press());
      network.setKeyboardMouseInputActive(false);
      network.setKeyboardMouseInputActive(true);
      QVERIFY(!press());
      QTest::qWait(100);
      QCOMPARE(frames.size(), 0);

      network.setKeyboardMouseEnabled(true);
      QVERIFY(press());
      QTRY_COMPARE(frames.size(), 1);
      robomaster::KeyboardMouseControl down;
      QVERIFY(down.ParseFromString(frames.takeFirst().last().toByteArray().toStdString()));
      QCOMPARE(down.keyboard_value(), 1u);
      QVERIFY(down.left_button_down());
      network.setKeyboardMouseEnabled(false);
      QVERIFY(!press());
      QTRY_COMPARE(frames.size(), 1);
      // 关开关时允许一帧显式全零释放，不能缺字段或残留按键。
      QCOMPARE(frames.takeFirst().last().toByteArray(),
               QByteArray::fromHex("0800 1000 1800 2000 2800 3000 3800"));
      network.setKeyboardMouseEnabled(true);
      QTest::qWait(100);
      QCOMPARE(frames.size(), 0);
      network.stopMqtt();
    }
    observer.disconnect();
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
      envelope.mutable_map_click()->set_type(3);
      envelope.mutable_map_click()->set_is_send_all(1);
      envelope.mutable_map_click()->set_robot_id(std::string(7, 0));
      network.sendData(envelope, QHostAddress::LocalHost, 0);
      network.sendMapMarking(1, 2, 1);
      network.sendRobotCommand(1, 3);
      const QStringList expected = {"CommonCommand", "DartCommand", "MapClickCmd",
          "AssemblyCommand", "RobotPerformanceSelectionCommand", "RuneActivateCommand",
          "CustomControl", "KeyboardMouseControl", "CustomControl", "CommonCommand",
          "MapClickCmd", "MapMarking", "RobotCommand"};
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

  void testControlRateBoundaries() {
    using namespace std::chrono_literals;
    RM::ControlRateLimiter rate;
    const RM::ControlRateLimiter::Time t{};
    QCOMPARE(rate.waitMs("CommonCommand", false, t), 0);
    rate.recordPublished("CommonCommand", t);
    for (const auto topic : {"CommonCommand", "AssemblyCommand", "DartCommand",
                             "RobotPerformanceSelectionCommand", "RuneActivateCommand",
                             "SentryCtrlCommand", "MapClickInfoNotify", "MapClickCmd"}) {
      QCOMPARE(rate.waitMs(topic, false, t + 99ms), 1);
      QCOMPARE(rate.waitMs(topic, false, t + 100ms - 1ns), 1);
      QCOMPARE(rate.waitMs(topic, false, t + 100ms), 0);
    }
    for (const auto topic : {"KeyboardMouseControl", "CustomControl"}) {
      QCOMPARE(rate.waitMs(topic, false, t), 0);
      rate.recordPublished(topic, t);
      QCOMPARE(rate.waitMs(topic, false, t + 13ms), 1);
      QCOMPARE(rate.waitMs(topic, false, t + 14ms), 0);
    }
    const auto map = t + 100ms;
    rate.recordPublished("MapClickInfoNotify", map);
    QCOMPARE(rate.waitMs("DartCommand", false, map + 99ms), 1);
    QCOMPARE(rate.waitMs("MapClickCmd", true, map + 499ms), 1);
    QCOMPARE(rate.waitMs("MapClickCmd", true, map + 500ms), 0);
    QCOMPARE(rate.waitMs("MapClickInfoNotify", false, map + 2999ms), 1);
    QCOMPARE(rate.waitMs("MapClickInfoNotify", false, map + 3000ms), 0);
    rate.recordPublished("DartCommand", map + 2950ms);
    QCOMPARE(rate.waitMs("MapMarking", false, map + 3000ms), 50);
    GameData game;
    for (const int id : {0, 1, 3, 6, 7, 103, 106, 107}) {
      game.setMyRobotId(id);
      QCOMPARE(game.isMapCommander(), id == 6 || id == 106);
    }
  }

  void testCommandRateOnLocalBroker() {
    const int port = qEnvironmentVariableIntValue("RM_TEST_MQTT_PORT");
    if (!port) QSKIP("Set RM_TEST_MQTT_PORT to an isolated local test broker");
    const auto uri = QStringLiteral("tcp://127.0.0.1:%1").arg(port);
    const QStringList commands = {"CommonCommand", "DartCommand", "AssemblyCommand",
                                  "RobotPerformanceSelectionCommand", "RuneActivateCommand"};
    const auto topics = commands + QStringList{"MapClickCmd", "CustomControl",
                                               "KeyboardMouseControl"};
    GameData game;
    Network network(&game);
    MqttManager peer;
    QSignalSpy received(&peer, &MqttManager::messageObserved);
    QSignalSpy sent(&network, &Network::dataSent);
    QSignalSpy denied(&network, &Network::controlRejected);
    QSignalSpy limited(&network, &Network::controlRateLimited);
    peer.connectToBrokerAsync(uri, "rate-observer", topics);
    network.startMqtt(uri, "rate-client");
    QTRY_VERIFY(peer.isConnected() && network.isMqttConnected());
    auto refresh = [&]() {
      robomaster::GameStatus msg;
      msg.set_current_stage(4);
      game.updateGameStatus(msg);
    };
    refresh();
    game.setMyRobotId(6);
    QVERIFY(network.sendMapClickInfo(3, 1, 2));
    QVERIFY(!network.sendMapClickInfo(7, 1, 2));
    QVERIFY(!network.sendKeyboardMouseControl(1, 0, 0, false, false, false, 0));
    network.setKeyboardMouseEnabled(true);
    network.setKeyboardMouseInputActive(true);
    QVERIFY(network.sendCustomControl("a"));
    network.sendData("b", QHostAddress::LocalHost, 0);
    QVERIFY(network.sendKeyboardMouseControl(1, 0, 0, false, false, false, 0));
    QCOMPARE(sent.count(), 3);
    QTest::qWait(540);
    game.setMyRobotId(106);
    QVERIFY(network.sendMapClickInfo(3, 1, 2));
    game.setMyRobotId(3);
    robomaster::RoboMasterMessage envelope;
    envelope.mutable_map_click()->set_mode(1);
    envelope.mutable_map_click()->set_type(3);
    envelope.mutable_map_click()->set_is_send_all(1);
    envelope.mutable_map_click()->set_robot_id(std::string(7, 0));
    network.sendData(envelope, QHostAddress::LocalHost, 0);
    QVERIFY(limited.last().last().toInt() > 500);

    // 每轮集中触发五种不同指令，轮换首条，检查跨 topic 共享额度。
    for (int i = 0; i < 20; ++i) {
      QTest::qWait(115);
      refresh();
      const auto before = sent.size();
      for (int j = 0; j < 5; ++j) {
        switch ((i + j) % 5) {
        case 0: network.sendCommonCommand(3, 1); break;
        case 1: network.sendDartCommand(1, true, false); break;
        case 2: network.sendAssemblyCommand(1, 1); break;
        case 3: network.sendRobotPerformanceSelection(1, 1, 0); break;
        case 4: network.sendRuneActivate(1); break;
        }
      }
      QCOMPARE(sent.size(), before + 1);
    }
    QTest::qWait(130);
    refresh();
    if (network.controlWaitMs("MapClickCmd") > 0)
      QVERIFY(!network.sendMapClickInfo(6, 1, 2));
    QTest::qWait(network.controlWaitMs("MapClickCmd") + 30);
    refresh();
    QVERIFY(network.sendMapClickInfo(6, 1, 2));
    QVERIFY(!network.sendMapClickInfo(6, 1, 2));
    QTest::qWait(240); // 过了普通指令间隔，之前被拒的消息仍不应补发。
    QCOMPARE(sent.count(), 25);
    QTRY_COMPARE(received.size(), sent.size());
    QCOMPARE(denied.size(), limited.size());
    QVERIFY(denied.size() >= 84);
    for (const auto &entry : denied)
      QCOMPARE(entry.last().toString(), "RATE_LIMIT");

    QList<qint64> times, maps;
    int peak = 0;
    qint64 shortest = 10000;
    for (const auto &entry : received) {
      const auto topic = entry.first().toString();
      if (topic == "KeyboardMouseControl" || topic == "CustomControl")
        continue;
      const auto ms = entry.at(3).toLongLong();
      if (topic == "MapClickCmd")
        maps.append(ms);
      else {
        QVERIFY(times.size() >= 2);
        QCOMPARE(topic, commands.at((times.size() - 2) % 5));
      }
      if (!times.isEmpty())
        shortest = qMin(shortest, ms - times.last());
      times.append(ms);
      int count = 0;
      for (const auto previous : times)
        if (ms - previous < 1000) ++count;
      peak = qMax(peak, count);
    }
    QCOMPARE(times.size(), 23);
    QCOMPARE(maps.size(), 3);
    qInfo() << "RATE_RESULT commands" << times.size() << "peak_1s" << peak
            << "min_ms" << shortest << "map_ms" << maps[1] - maps[0]
            << maps[2] - maps[1] << "rejected" << denied.size();
    QVERIFY(peak <= 10);
    QVERIFY(maps[1] - maps[0] >= 500);
    QVERIFY(maps[2] - maps[1] >= 3000);

    // 两个高频通道同时运行，每轮发两次，第二次应被限频。
    received.clear();
    for (int i = 0; i < 85; ++i) {
      QTest::qWait(18);
      refresh();
      QVERIFY(network.sendCustomControl("first"));
      QVERIFY(!network.sendCustomControl("second"));
      QVERIFY(network.sendKeyboardMouseControl(1, 0, 0, false, false, false, 0));
      QVERIFY(!network.sendKeyboardMouseControl(2, 0, 0, false, false, false, 0));
    }
    QTRY_COMPARE(received.size(), 170);
    for (const auto topic : {"CustomControl", "KeyboardMouseControl"}) {
      QList<qint64> stamps;
      int maxCount = 0;
      for (const auto &entry : received) {
        if (entry.first().toString() != topic)
          continue;
        const auto ms = entry.at(3).toLongLong();
        stamps.append(ms);
        int count = 0;
        for (const auto previous : stamps)
          if (ms - previous < 1000) ++count;
        maxCount = qMax(maxCount, count);
      }
      QCOMPARE(stamps.size(), 85);
      QVERIFY(maxCount <= 75);
      qInfo() << "RATE_INPUT" << topic << "peak_1s" << maxCount;
    }
    network.stopMqtt();
    peer.disconnect();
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
    const QStringList topics = {"CommonCommand", "DartCommand", "MapClickCmd",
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
    auto attempt = [&](bool paced = false) {
      network.sendCommonCommand(3, 1);
      if (paced) QTest::qWait(110);
      network.sendDartCommand(1, true, false);
      if (paced) QTest::qWait(110);
      network.sendMapClickInfo(3, 1, 2);
      if (paced) QTest::qWait(110);
      network.sendAssemblyCommand(1, 1);
      if (paced) QTest::qWait(110);
      network.sendRobotPerformanceSelection(1, 1, 0);
      if (paced) QTest::qWait(110);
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
    QTimer heartbeat;
    connect(&heartbeat, &QTimer::timeout, this, [&]() { stage(4); });
    heartbeat.start(400);
    attempt(true);
    heartbeat.stop();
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
    QTest::qWait(20);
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
