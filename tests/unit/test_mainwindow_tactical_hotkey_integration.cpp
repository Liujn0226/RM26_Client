#include "core/GameData.h"
#include "network/NetworkManager.h"
#include "ui/MainWindow.h"
#include "widgets/GameResultWidget.h"
#include "widgets/HeroVideoWidget.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QImage>
#include <QProcess>
#include <QTcpServer>
#include <QKeyEvent>
#include <QPropertyAnimation>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWidget>
#include <QSignalSpy>
#include <QWidget>
#include <QTimer>
#include <QtTest>
#include <functional>

#include "robomaster.pb.h"

namespace {

#ifdef RM_HAS_MQTT
QQuickItem *findQuickItem(QQuickItem *root, const std::function<bool(QQuickItem *)> &matches) {
  if (!root || matches(root)) {
    return root;
  }
  for (auto *child : root->childItems()) {
    if (auto *found = findQuickItem(child, matches)) {
      return found;
    }
  }
  return nullptr;
}

bool deliver(RM::NetworkManager *network, const QString &topic,
             const google::protobuf::MessageLite &message) {
  return QMetaObject::invokeMethod(
      network, "processMqttMessage", Qt::DirectConnection, Q_ARG(QString, topic),
      Q_ARG(QByteArray, QByteArray::fromStdString(message.SerializeAsString())));
}

QQuickWidget *findPanel(RM::MainWindow &window, const QString &file) {
  for (auto *widget : window.findChildren<QQuickWidget *>()) {
    if (widget->source().fileName() == file) {
      return widget;
    }
  }
  return nullptr;
}
#endif

int childStackIndex(QWidget *parent, QObject *child) {
  if (!parent || !child) {
    return -1;
  }
  return parent->children().indexOf(child);
}

} // namespace

class TestMainWindowTacticalHotkeyIntegration : public QObject {
  Q_OBJECT

private slots:
  void initTestCase() {
    qputenv("RM_DISABLE_AUDIO", "1");
    qunsetenv("RM_DEVTOOLS");
    qunsetenv("RM_S1_ENGINE_HOST");
    Q_INIT_RESOURCE(qml);
    Q_INIT_RESOURCE(resources);
  }

  void cleanupTestCase() {
    Q_CLEANUP_RESOURCE(resources);
    Q_CLEANUP_RESOURCE(qml);
  }

#ifdef RM_HAS_MQTT
  void testFieldControlSnapshotsAndEventsInBothMaps() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    auto *game = window.findChild<GameData *>();
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *mini = findPanel(window, QStringLiteral("MiniMap.qml"));
    auto *page = window.findChild<QQuickWidget *>(QStringLiteral("tacticalPageWidget"));
    QVERIFY(game && network && mini && page && mini->rootObject() && page->rootObject());
    auto *large = page->rootObject()->findChild<QQuickItem *>(QStringLiteral("tacticalLargeMap"));
    QVERIFY(large);
    game->setMyRobotId(101);
    const auto check = [&](const QString &site, const QString &text) {
      for (auto *map : {mini->rootObject(), large}) {
        auto *label = findQuickItem(map, [&](QQuickItem *item) {
          return item->objectName() == site + QStringLiteral("ControlLabel");
        });
        QVERIFY(label);
        QCOMPARE(label->property("text").toString(), text);
        QCOMPARE(label->isVisible(), !text.isEmpty());
      }
    };
    robomaster::GlobalUnitStatus snapshot;
    snapshot.set_outpost_r_status(2);
    snapshot.set_outpost_b_status(4);
    snapshot.set_base_shield(1);
    snapshot.set_enemy_base_shield(2);
    QVERIFY(deliver(network, QStringLiteral("GlobalUnitStatus"), snapshot));
    check("redOutpost", "蓝方临时控制");
    check("blueOutpost", "红方完全控制");
    check("blueBase", "蓝方完全控制");
    check("redBase", "蓝方临时控制");

    robomaster::Event event;
    event.set_event_id(5);
    event.set_param("2");
    QVERIFY(deliver(network, QStringLiteral("Event"), event));
    check("redOutpost", "红方完全控制");
    event.set_event_id(8);
    QVERIFY(deliver(network, QStringLiteral("Event"), event));
    check("blueBase", "红方临时控制");
    event.set_param("9");
    QVERIFY(deliver(network, QStringLiteral("Event"), event));
    check("blueBase", "红方临时控制");
    snapshot.Clear();
    snapshot.set_outpost_r_status(1);
    QVERIFY(deliver(network, QStringLiteral("GlobalUnitStatus"), snapshot));
    check("redOutpost", "蓝方完全控制");
    check("blueBase", "红方临时控制");

    robomaster::GameStatus status;
    status.set_current_stage(robomaster::STAGE_SETTLEMENT);
    QVERIFY(deliver(network, QStringLiteral("GameStatus"), status));
    check("blueBase", "红方临时控制");
    status.set_current_stage(robomaster::STAGE_PREPARATION);
    QVERIFY(deliver(network, QStringLiteral("GameStatus"), status));
    for (const auto &site : {"redBase", "blueBase", "redOutpost", "blueOutpost"})
      check(site, QString());
  }

  void testRadarHighlightStatesInBothMaps() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    auto *gameData = window.findChild<GameData *>();
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *mini = findPanel(window, QStringLiteral("MiniMap.qml"));
    auto *page = window.findChild<QQuickWidget *>(QStringLiteral("tacticalPageWidget"));
    QVERIFY(gameData && network && mini && page);
    QVERIFY(mini->rootObject() && page->rootObject());
    gameData->setMyRobotId(101);

    auto *large = page->rootObject()->findChild<QQuickItem *>(QStringLiteral("tacticalLargeMap"));
    QVERIFY(large);
    auto *canvas = large->findChild<QQuickItem *>(QStringLiteral("radarRobotCanvas"));
    QVERIFY(canvas);
    auto *engine = page->engine();
    const auto view = engine->newQObject(canvas);
    const auto draw = view.property("drawRadarHighlight");
    QVERIFY(draw.isCallable());

    robomaster::GlobalUnitStatus health;
    robomaster::RadarInfoToClient radar;
    for (int i = 0; i < 8; ++i) {
      health.add_robot_health(150);
      auto *entry = radar.add_robot_info();
      entry->set_target_pos_x(300 + 200 * i);
      entry->set_target_pos_y(250 + 100 * i);
    }
    QVERIFY(deliver(network, QStringLiteral("GlobalUnitStatus"), health));

    // 每次更新后 Repeater 都会重建标记，不能复用上一帧的指针。
    const auto checkRobot = [&](int id, const char *team, int state) {
      auto *marker = findQuickItem(mini->rootObject(), [id](QQuickItem *item) {
        return item->objectName() == QStringLiteral("radarRobotMarker") &&
               item->property("robotId").toInt() == id;
      });
      QVERIFY(marker);
      QCOMPARE(marker->property("isHighLight").toInt(), state);
      auto *ring = marker->findChild<QQuickItem *>(QStringLiteral("radarHighlightRing"));
      auto *label = marker->findChild<QQuickItem *>(QStringLiteral("radarOfflineLabel"));
      QVERIFY(ring && label);
      QCOMPARE(ring->isVisible(), state > 0);
      QCOMPARE(label->isVisible(), state == 2);
      QCOMPARE(label->property("text").toString(), QStringLiteral("定位离线"));
      QCOMPARE(marker->opacity(), state == 2 ? 0.5 : 1.0);

      const auto robot = [&]() {
        const auto list = view.property(QString::fromLatin1(team));
        for (int i = 0; i < list.property("length").toInt(); ++i) {
          const auto item = list.property(i);
          if (item.property("number").toInt() == id % 100)
            return item;
        }
        return QJSValue();
      };
      QTRY_VERIFY(robot().property("highlightState").isNumber());
      QTRY_COMPARE(robot().property("highlightState").toInt(), state);

      // 记录战术画布实际请求的圆环和文字，避免依赖字体及显卡的像素差异。
      const auto ctx = engine->evaluate(QStringLiteral(
          "({rings:0, label:'', beginPath(){}, arc(){}, stroke(){this.rings++},"
          " fillText(text){this.label=text}})"));
      const auto result = draw.callWithInstance(view, {ctx, robot(), 50, 50, 1});
      QVERIFY2(!result.isError(), qPrintable(result.toString()));
      QCOMPARE(ctx.property("rings").toInt(), state > 0 ? 1 : 0);
      QCOMPARE(ctx.property("label").toString(), state == 2 ? QStringLiteral("定位离线") : QString());
    };

    for (int state : {0, 1, 2, 0}) {
      radar.mutable_robot_info(0)->set_is_high_light(state);
      radar.mutable_robot_info(4)->set_is_high_light((state + 1) % 3);
      QVERIFY(deliver(network, QStringLiteral("RadarInfoToClient"), radar));
      checkRobot(1, "enemyRobots", state);
      checkRobot(101, "allyRobots", (state + 1) % 3);
    }
  }

  void testMqttReconnectRestoresHudWithinOneSecond() {
    const QString exe = qEnvironmentVariable("RM_TEST_MOSQUITTO_EXE");
    if (exe.isEmpty())
      QSKIP("Set RM_TEST_MOSQUITTO_EXE to run the isolated broker restart test");

    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    auto *game = window.findChild<GameData *>();
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *tab = findPanel(window, QStringLiteral("TabStatsPanel.qml"));
    QVERIFY(game && network && tab && tab->rootObject());
    game->setMyRobotId(101);

    QTcpServer probe;
    QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
    const auto port = QString::number(probe.serverPort());
    probe.close();
    QProcess broker;
    broker.setProgram(exe);
    broker.setArguments({QStringLiteral("-p"), port});
    // 首次启动时 Broker 不可用，随后验证已连接状态下的两次停启。
    network->startMqtt(QStringLiteral("tcp://127.0.0.1:") + port, QStringLiteral("101"));
    auto *client = network->findChild<MqttManager *>();
    QVERIFY(client);
    QSignalSpy results(network, &RM::NetworkManager::mqttConnectCompleted);
    QTRY_VERIFY_WITH_TIMEOUT(!results.isEmpty(), 2000);
    QVERIFY(!results.first().first().toBool());
    int round = 0;
    for (int downMs : {100, 350, 1800}) {
      QTest::qWait(downMs);
      QElapsedTimer elapsed;
      elapsed.start(); // 保守计入本机 Broker 进程启动时间
      broker.start();
      QVERIFY(broker.waitForStarted(1000));
      QTRY_VERIFY_WITH_TIMEOUT(network->isMqttConnected(), 1000);
      const auto readyMs = elapsed.elapsed();
      QCOMPARE(broker.state(), QProcess::Running);

      // 经真实 Broker 回送全新的数据，旧面板数值不能让下一轮误通过。
      robomaster::GlobalUnitStatus hp;
      for (int i = 0; i < 8; ++i)
        hp.add_robot_health(101 + i + round);
      QVERIFY(client->publish(QStringLiteral("GlobalUnitStatus"),
                              QByteArray::fromStdString(hp.SerializeAsString()), 0, 0));
      const int expected = 410 + 4 * round;
      QTRY_COMPARE_WITH_TIMEOUT(tab->rootObject()->property("blueRobotTotalHP").toInt(),
                                expected, 1000);
      const auto hudMs = elapsed.elapsed();
      qInfo() << "MQTT recovery: round" << round << "ready_ms" << readyMs
              << "hud_ms" << hudMs << "blueRobotTotalHP" << expected;
      QVERIFY(hudMs <= 1000);
      broker.kill();
      QVERIFY(broker.waitForFinished(2000));
      QTRY_VERIFY_WITH_TIMEOUT(!network->isMqttConnected(), 1000);
      ++round;
    }
    network->stopMqtt();
  }

  void testMqttFreshnessIsIndependentInHud() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    auto *gameData = window.findChild<GameData *>();
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *top = findPanel(window, QStringLiteral("TopInfoBar.qml"));
    auto *map = findPanel(window, QStringLiteral("MiniMap.qml"));
    auto *tab = findPanel(window, QStringLiteral("TabStatsPanel.qml"));
    QVERIFY(gameData && network && top && map && tab);
    QVERIFY(top->rootObject() && map->rootObject() && tab->rootObject());
    gameData->setMyRobotId(101);

    robomaster::GameStatus game;
    game.set_current_stage(robomaster::STAGE_BATTLE);
    game.set_stage_countdown_sec(300);
    robomaster::RobotPosition position;
    position.set_robot_id(102);
    position.set_x(20);
    position.set_y(3);
    robomaster::GlobalUnitStatus health;
    robomaster::RadarInfoToClient radar;
    for (int i = 0; i < 8; ++i) {
      health.add_robot_health(101 + i);
      auto *entry = radar.add_robot_info();
      entry->set_target_pos_x(400 + 100 * i);
      entry->set_target_pos_y(350 + 100 * i);
    }

    const QString gameTopic = QStringLiteral("GameStatus");
    const QString positionTopic = QStringLiteral("RobotPosition");
    const QString healthTopic = QStringLiteral("GlobalUnitStatus");
    const QString radarTopic = QStringLiteral("RadarInfoToClient");
    QCOMPARE(top->rootObject()->property("gameStatusFreshness").toInt(),
             TelemetryTiming::AwaitingData);
    QVERIFY(deliver(network, gameTopic, game));
    QVERIFY(deliver(network, positionTopic, position));
    QVERIFY(deliver(network, healthTopic, health));
    QVERIFY(deliver(network, radarTopic, radar));

    QTRY_COMPARE(tab->rootObject()->property("blueRobotTotalHP").toInt(), 410);

    const auto checkHud = [&](const QString &stoppedTopic) {
      QCOMPARE(top->rootObject()->property("gameStatusStale").toBool(), stoppedTopic == gameTopic);
      QCOMPARE(map->rootObject()->property("robotPositionFreshness").toInt(),
               stoppedTopic == positionTopic ? TelemetryTiming::Stale : TelemetryTiming::Fresh);
      QCOMPARE(map->rootObject()->property("radarFreshness").toInt(),
               stoppedTopic == radarTopic ? TelemetryTiming::Stale : TelemetryTiming::Fresh);
      QCOMPARE(tab->rootObject()->property("healthStale").toBool(), stoppedTopic == healthTopic);
      QCOMPARE(tab->rootObject()->property("blueRobotTotalHP").toInt(), 410);
      QCOMPARE(tab->rootObject()->property("redRobotTotalHP").toInt(), 426);
    };
    checkHud(QString());

    QTimer keepAlive;
    QString stopped;
    int badHpLength = 7;
    connect(&keepAlive, &QTimer::timeout, &window, [&] {
      if (stopped == gameTopic) {
        robomaster::GameStatus pauseOnly;
        pauseOnly.set_is_paused(false);
        deliver(network, gameTopic, pauseOnly);
      } else {
        deliver(network, gameTopic, game);
      }
      if (stopped == positionTopic) {
        robomaster::RobotPosition missingY = position;
        missingY.clear_y();
        deliver(network, positionTopic, missingY);
      } else {
        deliver(network, positionTopic, position);
      }
      if (stopped == healthTopic) {
        robomaster::GlobalUnitStatus invalid;
        for (int n = 0; n < badHpLength; ++n) {
          invalid.add_robot_health(900);
        }
        badHpLength = badHpLength == 7 ? 9 : 7;
        deliver(network, healthTopic, invalid);
      } else {
        deliver(network, healthTopic, health);
      }
      if (stopped == radarTopic) {
        robomaster::RadarInfoToClient emptyEntries;
        for (int i = 0; i < 8; ++i) {
          emptyEntries.add_robot_info();
        }
        deliver(network, radarTopic, emptyEntries);
      } else {
        deliver(network, radarTopic, radar);
      }
    });
    keepAlive.start(200);

    stopped = gameTopic;
    const auto stageTime = gameData->getGameState().lastMqttStageUpdateTime;
    QTRY_COMPARE_WITH_TIMEOUT(gameData->gameStatusFreshness(), TelemetryTiming::Stale, 2400);
    QCOMPARE(gameData->getGameState().lastMqttStageUpdateTime, stageTime);
    checkHud(stopped);
    QVERIFY(deliver(network, gameTopic, game));
    checkHud(QString());

    stopped = positionTopic;
    const auto positionTime = gameData->robotPositionTiming().receivedAtUtc;
    QTRY_COMPARE_WITH_TIMEOUT(gameData->robotPositionFreshness(), TelemetryTiming::Stale, 2400);
    QCOMPARE(gameData->robotPositionTiming().receivedAtUtc, positionTime);
    checkHud(stopped);
    QVERIFY(deliver(network, positionTopic, position));
    checkHud(QString());

    stopped = healthTopic;
    const auto hpTime = gameData->robotHealthTiming().receivedAtUtc;
    QTRY_COMPARE_WITH_TIMEOUT(gameData->robotHealthFreshness(), TelemetryTiming::Stale, 3900);
    QCOMPARE(gameData->robotHealthTiming().receivedAtUtc, hpTime);
    QCOMPARE(gameData->getRobotById(101)->tabGlobalCurrentHP, 101);
    checkHud(stopped);
    QVERIFY(deliver(network, healthTopic, health));
    checkHud(QString());

    stopped = radarTopic;
    const auto radarTime = gameData->radarTiming().receivedAtUtc;
    QTRY_COMPARE_WITH_TIMEOUT(gameData->radarFreshness(), TelemetryTiming::Stale, 2400);
    QCOMPARE(gameData->radarTiming().receivedAtUtc, radarTime);
    checkHud(stopped);
    QVERIFY(deliver(network, radarTopic, radar));
    checkHud(QString());
  }

  void testMqttSettlementPanelUsesRefereeFields() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    auto *gameData = window.findChild<GameData *>();
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *panel = window.findChild<GameResultWidget *>();
    QVERIFY(gameData);
    QVERIFY(network);
    QVERIFY(panel);
    auto *animation = panel->findChild<QPropertyAnimation *>();
    QVERIFY(animation);
    const auto &state = gameData->getGameState();
    QSignalSpy stateUpdates(gameData, &GameData::gameStateUpdated);
    QSignalSpy animationChanges(animation, &QPropertyAnimation::stateChanged);

    // 可连接专用的本地 Broker 跑同一套用例，默认直接验证收包槽。
    const QString broker = qEnvironmentVariable("RM_TEST_SETTLEMENT_BROKER");
    MqttManager *mqtt = nullptr;
    QSignalSpy messagesReceived(network, &RM::NetworkManager::mqttMessageObserved);
    if (!broker.isEmpty()) {
      network->startMqtt(broker, QStringLiteral("rm26-settlement-test"));
      QTRY_VERIFY_WITH_TIMEOUT(network->isMqttConnected(), 5000);
      mqtt = network->findChild<MqttManager *>();
      QVERIFY(mqtt);
    }

    const auto receive = [&](const robomaster::GameStatus &message) {
      const auto payload = QByteArray::fromStdString(message.SerializeAsString());
      if (mqtt) {
        messagesReceived.clear();
        return mqtt->publish(QStringLiteral("GameStatus"), payload) &&
               (!messagesReceived.isEmpty() || messagesReceived.wait(3000));
      }
      return QMetaObject::invokeMethod(
          network, "processMqttMessage", Qt::DirectConnection,
          Q_ARG(QString, QStringLiteral("GameStatus")), Q_ARG(QByteArray, payload));
    };

    robomaster::GameStatus status;
    status.set_current_round(1);
    status.set_current_stage(robomaster::STAGE_BATTLE);
    status.set_red_score(0);
    status.set_blue_score(0);
    QVERIFY(receive(status));
    status.set_current_stage(robomaster::STAGE_SETTLEMENT);
    status.set_red_score(1);
    status.set_blue_score(1);
    status.set_game_result(2);
    QVERIFY(receive(status));
    QVERIFY(!panel->isHidden());
    QCOMPARE(panel->result(), GameResultWidget::BlueWin);
    QVERIFY(panel->endReasonText().isEmpty());

    status.Clear();
    status.set_end_reason(1);
    stateUpdates.clear();
    animationChanges.clear();
    const auto stageTimestamp = state.lastMqttStageUpdateTime;
    QVERIFY(receive(status));
    QCOMPARE(stateUpdates.count(), 1);
    QCOMPARE(state.lastMqttStageUpdateTime, stageTimestamp);
    QCOMPARE(panel->result(), GameResultWidget::BlueWin);
    QCOMPARE(panel->endReasonText(), QStringLiteral("基地被摧毁"));
    QCOMPARE(animationChanges.count(), 0);
    QVERIFY(receive(status));
    QCOMPARE(stateUpdates.count(), 1);

    gameData->processGameResult(1);
    QCOMPARE(panel->result(), GameResultWidget::BlueWin);
    QCOMPARE(panel->endReasonText(), QStringLiteral("基地被摧毁"));
    QCOMPARE(animationChanges.count(), 0);

    status.Clear();
    status.set_current_round(2);
    status.set_current_stage(robomaster::STAGE_PREPARATION);
    status.set_game_result(255);
    status.set_end_reason(255);
    QVERIFY(receive(status));
    QVERIFY(panel->isHidden());
    QCOMPARE(gameData->getCurrentStage(), GameStage::PREPARATION);
    QVERIFY(!state.settlementResult.has_value());
    QVERIFY(!state.settlementEndReason.has_value());
    QVERIFY(panel->endReasonText().isEmpty());

    status.Clear();
    status.set_current_stage(robomaster::STAGE_SETTLEMENT);
    QVERIFY(receive(status));
    QVERIFY(!panel->isHidden());
    QCOMPARE(panel->result(), GameResultWidget::AwaitingResult);
    status.Clear();
    status.set_game_result(0);
    QVERIFY(receive(status));
    QCOMPARE(panel->result(), GameResultWidget::Draw);
  }
#endif

  void testLegacySettlementPanelUsesScoreDelta() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    auto *gameData = window.findChild<GameData *>();
    auto *panel = window.findChild<GameResultWidget *>();
    QVERIFY(gameData);
    QVERIFY(panel);

    robomaster::GameInfo info;
    info.set_current_round(1);
    info.set_stage(robomaster::STAGE_BATTLE);
    gameData->updateGameState(info);
    info.set_stage(robomaster::STAGE_SETTLEMENT);
    info.set_red_score(1);
    gameData->updateGameState(info);

    QVERIFY(!panel->isHidden());
    QCOMPARE(panel->result(), GameResultWidget::RedWin);
    QVERIFY(panel->endReasonText().isEmpty());
  }

  void testTacticalMapStartsLargeAndMIsScoped() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    QWidget *clientTarget = window.centralWidget();
    QVERIFY(clientTarget);
    auto *tacticalPage =
        window.findChild<QQuickWidget *>(QStringLiteral("tacticalPageWidget"));
    QVERIFY(tacticalPage);
    QVERIFY(tacticalPage->rootObject());
    auto *gameData = window.findChild<GameData *>();
    auto *heroVideo = window.findChild<RM::HeroVideoWidget *>();
    QVERIFY(gameData);
    QVERIFY(heroVideo);
    QVERIFY(tacticalPage->rootObject()
                ->property("cameraRefreshEnabled")
                .toBool());
    QVERIFY(window.tacticalLargeMapMode());
    QVERIFY(window.tacticalLargeMapRendered());

    QSignalSpy modeChangedSpy(&window,
                              &RM::MainWindow::tacticalLargeMapModeChanged);
    QVERIFY(modeChangedSpy.isValid());

    QKeyEvent shortcutOverride(QEvent::ShortcutOverride, Qt::Key_M,
                               Qt::NoModifier);
    QApplication::sendEvent(clientTarget, &shortcutOverride);
    QVERIFY(shortcutOverride.isAccepted());
    QVERIFY(window.tacticalLargeMapMode());
    QCOMPARE(modeChangedSpy.count(), 0);

    QWidget unrelatedTopLevel;
    QKeyEvent unrelatedWindowM(QEvent::KeyPress, Qt::Key_M, Qt::NoModifier);
    QApplication::sendEvent(&unrelatedTopLevel, &unrelatedWindowM);
    QVERIFY(window.tacticalLargeMapMode());
    QCOMPARE(modeChangedSpy.count(), 0);

    // 现有飞镖模拟会依次经过 GameData 的飞镖信号和真实敌方命中共用的
    // 处理路径；触发后应退出启动时的大地图，切到操作/视频页。
    QKeyEvent dartHit(QEvent::KeyPress, Qt::Key_D,
                      Qt::ControlModifier | Qt::ShiftModifier);
    QApplication::sendEvent(&window, &dartHit);
    QVERIFY(dartHit.isAccepted());
    QVERIFY(!window.tacticalLargeMapMode());
    QVERIFY(!tacticalPage->rootObject()
                 ->property("cameraRefreshEnabled")
                 .toBool());
    QVERIFY(!window.tacticalLargeMapRendered());
    QCOMPARE(modeChangedSpy.count(), 1);

    // 操作页沿用原有 M 键行为，但不能改动战术页新增状态。
    QKeyEvent operationScreenM(QEvent::KeyPress, Qt::Key_M, Qt::NoModifier);
    QApplication::sendEvent(clientTarget, &operationScreenM);
    QVERIFY(operationScreenM.isAccepted());
    QVERIFY(!window.tacticalLargeMapMode());
    QCOMPARE(modeChangedSpy.count(), 1);

    QKeyEvent enterTacticalMode(QEvent::KeyPress, Qt::Key_T,
                                Qt::ControlModifier);
    QApplication::sendEvent(clientTarget, &enterTacticalMode);
    QVERIFY(enterTacticalMode.isAccepted());
    QVERIFY(tacticalPage->rootObject()
                ->property("cameraRefreshEnabled")
                .toBool());
    QVERIFY(!window.tacticalLargeMapMode());
    QCOMPARE(modeChangedSpy.count(), 1);

    QKeyEvent tacticalMAgain(QEvent::KeyPress, Qt::Key_M, Qt::NoModifier);
    QApplication::sendEvent(clientTarget, &tacticalMAgain);
    QVERIFY(tacticalMAgain.isAccepted());
    QVERIFY(window.tacticalLargeMapMode());
    QCOMPARE(modeChangedSpy.count(), 2);

    // QML 战术页显示期间，从工业相机机器人切换到 R3 后，不能重新显示
    // 先前非战术页面遗留的原生视频帧。
    heroVideo->setCurrentRobotId(6);
    heroVideo->setFrame(QImage(16, 16, QImage::Format_RGB32));
    heroVideo->hide();
    gameData->setCurrentRobotId(3);
    gameData->robotDataUpdated(3);
    QVERIFY(heroVideo->isHidden());

    QKeyEvent leaveTacticalMode(QEvent::KeyPress, Qt::Key_T,
                                Qt::ControlModifier);
    QApplication::sendEvent(clientTarget, &leaveTacticalMode);
    QVERIFY(leaveTacticalMode.isAccepted());
    QVERIFY(!tacticalPage->rootObject()
                 ->property("cameraRefreshEnabled")
                 .toBool());
    QVERIFY(heroVideo->isHidden());
    QVERIFY(!window.tacticalLargeMapMode());
    QCOMPARE(modeChangedSpy.count(), 3);
  }

  void testDartOcclusionReturnsToMapOnlyTacticalScreen() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    QWidget *clientTarget = window.centralWidget();
    QVERIFY(clientTarget);

    auto *tacticalPage =
        window.findChild<QQuickWidget *>(QStringLiteral("tacticalPageWidget"));
    auto *gameData = window.findChild<GameData *>();
    QVERIFY(tacticalPage);
    QVERIFY(gameData);

    QKeyEvent dartHit(QEvent::KeyPress, Qt::Key_D,
                      Qt::ControlModifier | Qt::ShiftModifier);
    QApplication::sendEvent(&window, &dartHit);
    QVERIFY(dartHit.isAccepted());
    QVERIFY(!window.tacticalLargeMapMode());
    QVERIFY(tacticalPage->isHidden());

    // 生产策略把命中当秒计入遮挡，因此固定 10 秒的遮挡需经过
    // 11 次协议倒计时更新才归零。
    gameData->simulateGameTimeElapse(11);

    QVERIFY(!tacticalPage->isHidden());
    QVERIFY(window.tacticalLargeMapMode());
    QVERIFY(window.tacticalLargeMapRendered());

    // 自动恢复后，M 键仍可打开原有战术指令页。
    QKeyEvent showCommandScreen(QEvent::KeyPress, Qt::Key_M, Qt::NoModifier);
    QApplication::sendEvent(clientTarget, &showCommandScreen);
    QVERIFY(showCommandScreen.isAccepted());
    QVERIFY(!window.tacticalLargeMapMode());
  }

  void testTacticalLargeMapSitsBetweenPhasePopupAndTimedEventPopup() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    window.resize(1920, 1080);
    window.show();
    QTest::qWait(50);

    QWidget *clientTarget = window.centralWidget();
    QVERIFY(clientTarget);

    auto *gameData = window.findChild<GameData *>();
    QVERIFY(gameData);

    auto *tacticalPage =
        window.findChild<QQuickWidget *>(QStringLiteral("tacticalPageWidget"));
    auto *officialPopup = window.findChild<QQuickWidget *>(
        QStringLiteral("officialEventPopupWidget"));
    auto *timedPopup = window.findChild<QQuickWidget *>(
        QStringLiteral("tacticalTimedEventPopup0"));
    auto *popupOverlay =
        window.findChild<QQuickWidget *>(QStringLiteral("popupOverlayWidget"));
    QVERIFY(tacticalPage);
    QVERIFY(officialPopup);
    QVERIFY(timedPopup);
    QVERIFY(popupOverlay);

    auto sendKeyPress = [&](int key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
      QKeyEvent event(QEvent::KeyPress, key, modifiers);
      QApplication::sendEvent(clientTarget, &event);
      QVERIFY(event.isAccepted());
    };

    sendKeyPress(Qt::Key_M);
    QTRY_VERIFY(!tacticalPage->isHidden());

    const int officialDisplayToken =
        officialPopup->property("displayToken").toInt();
    sendKeyPress(Qt::Key_F9, Qt::ControlModifier | Qt::ShiftModifier);
    QTRY_VERIFY(officialPopup->property("displayToken").toInt() >
                officialDisplayToken);
    // 官方事件面板当前按产品策略保持隐藏，调试键只刷新事件内容。
    QVERIFY(officialPopup->isHidden());

    sendKeyPress(Qt::Key_F8, Qt::ControlModifier | Qt::ShiftModifier);
    QTRY_VERIFY(!timedPopup->isHidden());

    QTRY_VERIFY(childStackIndex(clientTarget, timedPopup) >
                childStackIndex(clientTarget, tacticalPage));

    sendKeyPress(Qt::Key_M);
    QTRY_VERIFY(window.tacticalLargeMapMode());
    QTRY_VERIFY(window.tacticalLargeMapRendered());
    QTRY_VERIFY(childStackIndex(clientTarget, tacticalPage) >
                childStackIndex(clientTarget, timedPopup));

    robomaster::GameStatus status;
    status.set_current_stage(1);
    status.set_stage_countdown_sec(30);
    status.set_stage_elapsed_sec(0);
    status.set_red_score(0);
    status.set_blue_score(0);
    status.set_current_round(1);
    status.set_total_rounds(1);
    status.set_is_paused(false);
    gameData->updateGameStatus(status);

    QTRY_VERIFY(!popupOverlay->isHidden());
    QTRY_VERIFY(childStackIndex(clientTarget, popupOverlay) >
                childStackIndex(clientTarget, tacticalPage));
    QTRY_VERIFY(childStackIndex(clientTarget, tacticalPage) >
                childStackIndex(clientTarget, timedPopup));
  }
};

QTEST_MAIN(TestMainWindowTacticalHotkeyIntegration)
#include "test_mainwindow_tactical_hotkey_integration.moc"
