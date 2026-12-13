#include "core/GameData.h"
#include "network/NetworkManager.h"
#include "ui/MainWindow.h"
#include "widgets/GameResultWidget.h"
#include "widgets/HeroVideoWidget.h"

#include <QApplication>
#include <QImage>
#include <QKeyEvent>
#include <QPropertyAnimation>
#include <QQuickItem>
#include <QQuickWidget>
#include <QSignalSpy>
#include <QWidget>
#include <QtTest>

#include "robomaster.pb.h"

namespace {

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
