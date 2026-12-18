#include "core/GameData.h"
#include "core/GameConstants.h"
#include "network/NetworkManager.h"
#include "network/Protocol.h"
#include "robomaster.pb.h"
#include <QtTest>
#include <limits>

namespace {

QStringList *g_runeStatusLogMessages = nullptr;

void captureRuneStatusLog(QtMsgType type, const QMessageLogContext &,
                          const QString &message) {
  if (type == QtInfoMsg && g_runeStatusLogMessages &&
      message.startsWith(
          QStringLiteral("[RuneVoice] RuneStatusSync status changed"))) {
    g_runeStatusLogMessages->append(message);
  }
}

} // namespace

/**
 * @brief GameData 单元测试类
 *
 * 测试 GameData 类的核心功能，包括：
 * 1. 机器人数据的更新与检索
 * 2. 基地数据的更新
 * 3. 比赛状态的更新
 * 4. 信号的正确发射
 */
class TestGameData : public QObject {
  Q_OBJECT

private slots:
  /**
   * @brief 初始化测试
   * 验证 GameData 初始化后的默认状态是否正确。
   */
  void initTestCase() {
    GameData gameData;

    // 验证默认机器人数量
    QCOMPARE(gameData.getAllRobots().size(),
             12); // 每方初始化 6 台可见机器人（1、2、3、4、6、7）；
                  // 当前客户端界面不显示 5/105。
    QVERIFY(gameData.getRobotById(5) == nullptr);
    QVERIFY(gameData.getRobotById(105) == nullptr);

    // 验证默认比赛阶段
    QCOMPARE(gameData.getCurrentStage(), GameStage::NOT_STARTED);

    // 验证默认比赛时间
    QCOMPARE(gameData.getGameTime(), 420);
  }

  /**
   * @brief 测试机器人数据更新
   * 模拟接收到机器人状态包，验证数据是否正确更新。
   */
  void testUpdateRobotData() {
    GameData gameData;

    // 构造模拟数据
    robomaster::RobotStatus statusMsg;
    statusMsg.set_id(1); // 红方英雄
    statusMsg.set_hp(150);
    statusMsg.set_max_hp(200);
    statusMsg.set_heat(50);
    statusMsg.set_heat_limit(100);

    // 监听信号
    QSignalSpy spy(&gameData, &GameData::robotDataUpdated);

    // 执行更新
    gameData.updateRobotData(statusMsg);

    // 验证信号是否发射
    QCOMPARE(spy.count(), 1);
    QList<QVariant> arguments = spy.takeFirst();
    QCOMPARE(arguments.at(0).toInt(), 1);

    // 验证数据是否更新
    const RobotData *robot = gameData.getRobotById(1);
    QVERIFY(robot != nullptr);
    QCOMPARE(robot->currentHP, 150);
    QCOMPARE(robot->maxHP, 200);
    QCOMPARE(robot->currentHeat, 50);
  }

  void testRobotRosterRequiresStaticStatus() {
    GameData gameData;

    robomaster::GlobalUnitStatusInternal unitStatus;
    unitStatus.add_red_robot_health(4000);
    unitStatus.add_red_robot_health(500);
    unitStatus.add_red_robot_health(400);
    unitStatus.add_red_robot_health(400);
    unitStatus.add_red_robot_health(300);
    unitStatus.add_red_robot_health(600);
    gameData.updateGlobalUnitStatusInternal(unitStatus);

    QVariantMap robot3 = gameData.getRobotInfo(3);
    QCOMPARE(robot3.value("hp").toInt(), 400);
    QVERIFY(robot3.value("isOffline").toBool());
    QVERIFY(!robot3.value("isClientConnected").toBool());

    robomaster::RobotStaticStatus staticStatus;
    staticStatus.set_robot_id(3);
    staticStatus.set_connection_state(2);
    staticStatus.set_field_state(0);
    staticStatus.set_alive_state(1);
    staticStatus.set_level(2);
    staticStatus.set_max_health(400);
    gameData.updateRobotStaticStatus(staticStatus);

    robot3 = gameData.getRobotInfo(3);
    QVERIFY(!robot3.value("isOffline").toBool());
    QVERIFY(robot3.value("isClientConnected").toBool());

    staticStatus.set_robot_id(6);
    staticStatus.set_connection_state(0);
    staticStatus.set_field_state(0);
    staticStatus.set_alive_state(1);
    staticStatus.set_max_health(300);
    gameData.updateRobotStaticStatus(staticStatus);

    QVariantMap robot6 = gameData.getRobotInfo(6);
    QVERIFY(!robot6.value("isOffline").toBool());
    QVERIFY(!robot6.value("isClientConnected").toBool());

    staticStatus.set_field_state(1);
    gameData.updateRobotStaticStatus(staticStatus);

    robot6 = gameData.getRobotInfo(6);
    QVERIFY(robot6.value("isOffline").toBool());
  }

  void testFreeRespawnCompletionOverridesStaleProgress() {
    GameData gameData;

    QVariantMap reading;
    reading.insert(QStringLiteral("is_pending_respawn"), true);
    reading.insert(QStringLiteral("total_respawn_progress"), 47u);
    reading.insert(QStringLiteral("current_respawn_progress"), 46u);
    reading.insert(QStringLiteral("can_free_respawn"), false);
    gameData.processRobotRespawnStatusMap(reading);

    QVariantMap completed;
    completed.insert(QStringLiteral("is_pending_respawn"), true);
    completed.insert(QStringLiteral("total_respawn_progress"), 0u);
    completed.insert(QStringLiteral("current_respawn_progress"), 0u);
    completed.insert(QStringLiteral("can_free_respawn"), true);
    gameData.processRobotRespawnStatusMap(completed);

    const QVariantMap status = gameData.robotRespawnStatus();
    QVERIFY(status.value(QStringLiteral("can_free_respawn")).toBool());
    QCOMPARE(status.value(QStringLiteral("total_respawn_progress")).toUInt(),
             47u);
    QCOMPARE(status.value(QStringLiteral("current_respawn_progress")).toUInt(),
             47u);
  }

  /**
   * @brief 测试基地数据更新
   * 验证基地血量更新逻辑。
   */
  void testUpdateBaseData() {
    GameData gameData;

    QSignalSpy spy(&gameData, &GameData::baseHealthUpdated);

    // 使用新的辅助接口
    gameData.updateBaseHP(TeamColor::RED, 4500);
    gameData.updateBaseStatus(TeamColor::RED, 0); // 0 表示无敌

    QCOMPARE(spy.count(), 1);

    const BaseData &redBase = gameData.getRedBase();
    QCOMPARE(redBase.currentHP, 4500);
    QVERIFY(redBase.isInvincible);
  }

  void testAllyBaseHealthDropAlertTriggersAfterOneSecondWindow() {
    GameData gameData;
    gameData.setCurrentRobotId(1);

    QSignalSpy spy(&gameData, &GameData::allyBaseHealthDropAlertTriggered);

    gameData.updateBaseHP(TeamColor::RED, 5000);
    QTest::qWait(1100);
    gameData.updateBaseHP(TeamColor::RED, 4980);

    QCOMPARE(spy.count(), 1);
  }

  /**
   * @brief 测试比赛状态更新
   * 验证比赛阶段和时间的更新。
   */
  void testUpdateGameState() {
    GameData gameData;

    robomaster::GameInfo gameInfo;
    gameInfo.set_stage(
        robomaster::GameStage::STAGE_BATTLE); // 在 GameData 中映射为 BATTLE（4）
    gameInfo.set_time_remaining(300);

    QSignalSpy spy(&gameData, &GameData::gameStateUpdated);

    gameData.updateGameState(gameInfo);

    QCOMPARE(spy.count(), 1);
    QCOMPARE(gameData.getCurrentStage(), GameStage::BATTLE);
    QCOMPARE(gameData.getGameTime(), 300);
  }

#ifdef RM_HAS_MQTT
  void testBlueFieldControlSnapshotEventSequence() {
    GameData game;
    game.setMyRobotId(101);
    RM::NetworkManager network(&game);
    QSignalSpy changes(&game, &GameData::fieldControlChanged);
    const auto receive = [&](const QString &topic, const QByteArray &hex) {
      const auto wire = QByteArray::fromHex(hex);
      return QMetaObject::invokeMethod(&network, "processMqttMessage",
                                       Qt::DirectConnection, Q_ARG(QString, topic),
                                       Q_ARG(QByteArray, wire));
    };
    // 蓝方的 #3 是 B 基地，#8 是 R 基地。两个值故意设成不同。
    QVERIFY(receive("GlobalUnitStatus", "1801 2802 4002 5004"));
    QCOMPARE(game.blueBaseControlText(), QStringLiteral("蓝方完全控制"));
    QCOMPARE(game.redBaseControlText(), QStringLiteral("蓝方临时控制"));
    QCOMPARE(game.redOutpostControlText(), QStringLiteral("蓝方临时控制"));
    QCOMPARE(game.blueOutpostControlText(), QStringLiteral("红方完全控制"));
    QCOMPARE(changes.count(), 1);

    // 同一个数字 2，在事件 5 的字符串参数中指红方完全占领 R 前哨。
    QVERIFY(receive("Event", "0805 1201 32"));
    QCOMPARE(game.redOutpostControlText(), QStringLiteral("红方完全控制"));
    QCOMPARE(changes.count(), 2);
    QVERIFY(receive("Event", "0805 1201 39")); // 无效参数 9
    QVERIFY(receive("GlobalUnitStatus", "7801 800102")); // 仅累计控制度
    QVERIFY(receive("GlobalUnitStatus", "2800 5005")); // 两个非法前哨状态
    QCOMPARE(changes.count(), 2);
    QCOMPARE(game.redOutpostControlText(), QStringLiteral("红方完全控制"));

    QVERIFY(receive("GlobalUnitStatus", "2802"));
    QCOMPARE(changes.count(), 3);
    QCOMPARE(game.redOutpostControlText(), QStringLiteral("蓝方临时控制"));
    QCOMPARE(game.blueOutpostControlText(), QStringLiteral("红方完全控制"));
    QCOMPARE(game.blueBaseControlText(), QStringLiteral("蓝方完全控制"));
    QCOMPARE(game.redBaseControlText(), QStringLiteral("蓝方临时控制"));
  }

  void testMqttGameStatusMergesOnlyValidPresentFields() {
    GameData gameData;
    RM::NetworkManager networkManager(&gameData);
    const GameState &state = gameData.getGameState();
    const QString topic = QStringLiteral("GameStatus");
    const auto receive = [&](const QByteArray &payload) {
      return QMetaObject::invokeMethod(&networkManager, "processMqttMessage",
                                       Qt::DirectConnection, Q_ARG(QString, topic),
                                       Q_ARG(QByteArray, payload));
    };

    QVERIFY(!state.lastMqttStage.has_value());
    QVERIFY(!state.lastMqttStageUpdateTime.isValid());
    const auto initialUpdate = state.lastUpdateTime;
    QVERIFY(receive(QByteArray()));
    QCOMPARE(state.lastUpdateTime, initialUpdate);
    QVERIFY(!state.lastMqttStage.has_value());
    QVERIFY(!state.lastMqttPaused.has_value());
    QVERIFY(!state.lastMqttCountdownSec.has_value());

    // COUNTDOWN, 5 seconds left, 2 seconds elapsed, paused, round 2, scores 7:9.
    QVERIFY(receive(QByteArray::fromHex("2803300538024001080218072009")));
    QCOMPARE(state.gameProgress, GameStage::COUNTDOWN);
    QVERIFY(state.lastMqttStage.has_value());
    QCOMPARE(*state.lastMqttStage, GameStage::COUNTDOWN);
    QVERIFY(state.isPaused);
    QCOMPARE(state.gameTime, 5);
    QCOMPARE(state.stageElapsed, 2);
    QCOMPARE(state.currentRound, 2);
    QCOMPARE(state.redScore, 7);
    QCOMPARE(state.blueScore, 9);
    const auto countdownStageUpdate = state.lastMqttStageUpdateTime;
    QVERIFY(countdownStageUpdate.isValid());
    QTest::qWait(25);

    // Explicit false with all other fields omitted.
    QVERIFY(receive(QByteArray::fromHex("4000")));
    QVERIFY(!state.isPaused);
    QVERIFY(state.lastMqttPaused.has_value());
    QVERIFY(!*state.lastMqttPaused);
    QCOMPARE(state.gameProgress, GameStage::COUNTDOWN);
    QCOMPARE(state.lastMqttStageUpdateTime, countdownStageUpdate);
    QCOMPARE(state.gameTime, 5);
    QCOMPARE(state.redScore, 7);
    QCOMPARE(state.blueScore, 9);

    // A valid prefix followed by a truncated field must be discarded as a unit.
    const auto beforeDiscard = state.lastUpdateTime;
    QVERIFY(receive(QByteArray::fromHex("400128")));
    QVERIFY(receive(QByteArray::fromHex("2863")));
    QVERIFY(receive(QByteArray()));
    QCOMPARE(state.lastUpdateTime, beforeDiscard);
    QVERIFY(!state.isPaused);
    QCOMPARE(state.gameProgress, GameStage::COUNTDOWN);

    // Invalid stage 99, but explicit zeroes for countdown, elapsed and red score.
    QVERIFY(receive(QByteArray::fromHex("2863300038001800")));
    QCOMPARE(state.gameProgress, GameStage::COUNTDOWN);
    QCOMPARE(*state.lastMqttStage, GameStage::COUNTDOWN);
    QCOMPARE(state.lastMqttStageUpdateTime, countdownStageUpdate);
    QCOMPARE(state.gameTime, 0);
    QCOMPARE(state.stageElapsed, 0);
    QCOMPARE(state.redScore, 0);
    QCOMPARE(state.blueScore, 9);
    QCOMPARE(state.currentRound, 2);

    QVERIFY(receive(QByteArray::fromHex("2800")));
    QCOMPARE(state.gameProgress, GameStage::NOT_STARTED);
    QCOMPARE(*state.lastMqttStage, GameStage::NOT_STARTED);
    QVERIFY(state.lastMqttStageUpdateTime > countdownStageUpdate);

    QVERIFY(receive(QByteArray::fromHex("2804")));
    QCOMPARE(state.gameProgress, GameStage::BATTLE);
    QCOMPARE(*state.lastMqttStage, GameStage::BATTLE);
    const auto battleStageUpdate = state.lastMqttStageUpdateTime;
    gameData.simulateGameTimeElapse(1);
    QCOMPARE(state.lastMqttStageUpdateTime, battleStageUpdate);
  }
#endif

  void testDetermineWinnerUsesBattleToSettlementScoreDelta() {
    GameData gameData;

    robomaster::GameStatus status;
    status.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    status.set_stage_countdown_sec(300);
    status.set_current_round(1);
    status.set_red_score(2);
    status.set_blue_score(1);
    gameData.updateGameStatus(status);

    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    status.set_red_score(3);
    status.set_blue_score(1);
    gameData.updateGameStatus(status);

    QCOMPARE(gameData.redRoundScoreDelta(), 1);
    QCOMPARE(gameData.blueRoundScoreDelta(), 0);
    QCOMPARE(gameData.determineWinner(), quint8(1));
  }

  void testDetermineWinnerIgnoresAbsoluteScoreLead() {
    GameData gameData;

    robomaster::GameStatus status;
    status.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    status.set_stage_countdown_sec(300);
    status.set_current_round(1);
    status.set_red_score(4);
    status.set_blue_score(1);
    gameData.updateGameStatus(status);

    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    status.set_red_score(4);
    status.set_blue_score(2);
    gameData.updateGameStatus(status);

    QCOMPARE(gameData.redRoundScoreDelta(), 0);
    QCOMPARE(gameData.blueRoundScoreDelta(), 1);
    QCOMPARE(gameData.determineWinner(), quint8(2));
  }

  void testDetermineWinnerDrawsWhenScoreDeltaEqual() {
    GameData gameData;

    robomaster::GameStatus status;
    status.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    status.set_stage_countdown_sec(300);
    status.set_current_round(1);
    status.set_red_score(2);
    status.set_blue_score(2);
    gameData.updateGameStatus(status);

    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    status.set_red_score(3);
    status.set_blue_score(3);
    gameData.updateGameStatus(status);

    QCOMPARE(gameData.determineWinner(), quint8(0));
  }

  void testDetermineWinnerFallbackToAbsoluteScoreWhenBaselineMissing() {
    GameData gameData;
    // 从未进入 BATTLE 阶段，基线未设置
    robomaster::GameStatus status;
    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    status.set_current_round(1);
    status.set_red_score(5);
    status.set_blue_score(3);
    gameData.updateGameStatus(status);

    // 基线丢失时应回退到绝对分数判定：红方 5 > 蓝方 3
    QCOMPARE(gameData.determineWinner(), quint8(1));
  }

  void testDetermineWinnerFallbackDrawWhenBaselineMissingAndScoreEqual() {
    GameData gameData;
    robomaster::GameStatus status;
    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    status.set_current_round(1);
    status.set_red_score(3);
    status.set_blue_score(3);
    gameData.updateGameStatus(status);

    QCOMPARE(gameData.determineWinner(), quint8(0));
  }

  void testBaselinePreservedInSettlementOnRoundChange() {
    GameData gameData;

    robomaster::GameStatus status;
    status.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    status.set_stage_countdown_sec(300);
    status.set_current_round(1);
    status.set_red_score(2);
    status.set_blue_score(1);
    gameData.updateGameStatus(status);

    // 进入结算阶段，同时回合数增加（模拟引擎结算时发送 round+1）
    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    status.set_current_round(2);
    status.set_red_score(3);
    status.set_blue_score(1);
    gameData.updateGameStatus(status);

    // 基线应保留，增量为 1:0，红方胜
    QCOMPARE(gameData.determineWinner(), quint8(1));
  }

  void testProcessGameResultEmitsScoreDeltaWinner() {
    GameData gameData;

    robomaster::GameStatus status;
    status.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    status.set_stage_countdown_sec(300);
    status.set_current_round(1);
    status.set_red_score(1);
    status.set_blue_score(1);
    gameData.updateGameStatus(status);

    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    status.set_red_score(1);
    status.set_blue_score(2);
    gameData.updateGameStatus(status);

    QSignalSpy resultSpy(&gameData, &GameData::gameResultReceived);
    gameData.processGameResult(0);

    QCOMPARE(resultSpy.count(), 1);
    QCOMPARE(resultSpy.takeFirst().at(0).toUInt(), uint(2));
  }

  void testGameResultEventDoesNotPreemptSettlementScoreSnapshot() {
    GameData gameData;

    robomaster::GameStatus status;
    status.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    status.set_stage_countdown_sec(300);
    status.set_current_round(1);
    status.set_red_score(0);
    status.set_blue_score(0);
    gameData.updateGameStatus(status);

    QSignalSpy resultSpy(&gameData, &GameData::gameResultReceived);
    gameData.processGameResult(0);

    QCOMPARE(resultSpy.count(), 0);
    QCOMPARE(gameData.getCurrentStage(), GameStage::BATTLE);

    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    status.set_red_score(1);
    status.set_blue_score(0);
    gameData.updateGameStatus(status);

    QCOMPARE(gameData.redRoundScoreDelta(), 1);
    QCOMPARE(gameData.blueRoundScoreDelta(), 0);
    QCOMPARE(gameData.determineWinner(), quint8(1));
  }

  void testGlobalSpecialMechanismTriggersAlertOnceAtOneSecond() {
    GameData gameData;
    QSignalSpy alertSpy(&gameData, &GameData::allyFortressOccupationAlertTriggered);

    robomaster::GlobalSpecialMechanism twoSecondMsg;
    twoSecondMsg.add_mechanism_id(1);
    twoSecondMsg.add_mechanism_time_sec(2);
    gameData.updateGlobalSpecialMechanism(twoSecondMsg);

    QCOMPARE(gameData.allyFortressOccupationSec(), 2);
    QCOMPARE(gameData.enemyFortressOccupationSec(), 0);
    QCOMPARE(alertSpy.count(), 0);

    robomaster::GlobalSpecialMechanism oneSecondMsg;
    oneSecondMsg.add_mechanism_id(1);
    oneSecondMsg.add_mechanism_time_sec(1);
    gameData.updateGlobalSpecialMechanism(oneSecondMsg);

    QCOMPARE(gameData.allyFortressOccupationSec(), 1);
    QCOMPARE(alertSpy.count(), 1);

    gameData.updateGlobalSpecialMechanism(oneSecondMsg);
    QCOMPARE(alertSpy.count(), 1);

    robomaster::GlobalSpecialMechanism resetMsg;
    gameData.updateGlobalSpecialMechanism(resetMsg);
    QCOMPARE(gameData.allyFortressOccupationSec(), 0);
    QCOMPARE(alertSpy.count(), 1);
  }

  void testAllyOutpostHealthDropAlertOnlyTracksOwnSide() {
    GameData gameData;
    QSignalSpy alertSpy(&gameData, &GameData::allyOutpostHealthDropAlertTriggered);

    gameData.updateOutpostHP(TeamColor::RED, 1500);
    QTest::qWait(5100);

    gameData.updateOutpostHP(TeamColor::BLUE, 1000);
    QCOMPARE(alertSpy.count(), 0);

    // A：5 秒内正好掉 200 血，作为首次有效提示发出。
    gameData.updateOutpostHP(TeamColor::RED, 1300);
    QCOMPARE(alertSpy.count(), 1);

    // B：又过 5 秒再掉 300 血，但 B-A < 15s，丢弃 B 且不更新 A。
    QTest::qWait(5100);
    gameData.updateOutpostHP(TeamColor::RED, 1000);
    QCOMPARE(alertSpy.count(), 1);

    // 维持一个新的 5 秒窗口基线。
    QTest::qWait(5100);
    gameData.updateOutpostHP(TeamColor::RED, 1000);
    QCOMPARE(alertSpy.count(), 1);

    // C：距 A 已超过 15s，5 秒内正好掉 200 血，应再次发出。
    QTest::qWait(5100);
    gameData.updateOutpostHP(TeamColor::RED, 800);
    QCOMPARE(alertSpy.count(), 2);
  }

  void testEnemyOutpostHealthTracksCurrentRobotPerspective() {
    GameData gameData;
    gameData.updateOutpostHP(TeamColor::RED, 900);
    gameData.updateOutpostHP(TeamColor::BLUE, 300);

    gameData.setCurrentRobotId(1);
    QCOMPARE(gameData.enemyOutpostHealth(), 300);

    gameData.setCurrentRobotId(101);
    QCOMPARE(gameData.enemyOutpostHealth(), 900);
  }

  void testAllyBaseHealthDropAlertOnlyTracksOwnSide() {
    GameData gameData;
    QSignalSpy alertSpy(&gameData, &GameData::allyBaseHealthDropAlertTriggered);

    gameData.updateBaseHP(TeamColor::RED, 5000);
    QTest::qWait(1010);

    gameData.updateBaseHP(TeamColor::BLUE, 4980);
    QCOMPARE(alertSpy.count(), 0);

    gameData.updateBaseHP(TeamColor::RED, 4980);
    QCOMPARE(alertSpy.count(), 1);

    gameData.updateBaseHP(TeamColor::RED, 4970);
    QCOMPARE(alertSpy.count(), 1);
  }

  /**
   * @brief 测试无效机器人ID
   */
  void testInvalidRobotId() {
    GameData gameData;
    const RobotData *robot = gameData.getRobotById(99); // 不存在的ID
    QVERIFY(robot == nullptr);
  }

  /**
   * @brief 测试边界条件
   */
  void testBoundaryConditions() {
    GameData gameData;
    robomaster::RobotStatus statusMsg;
    statusMsg.set_id(1);

    // 测试 0 血量
    statusMsg.set_hp(0);
    gameData.updateRobotData(statusMsg);
    const RobotData *robot = gameData.getRobotById(1);
    QCOMPARE(robot->currentHP, 0);

    // 测试超大血量 (虽然逻辑上不应该发生，但验证是否正确存储)
    statusMsg.set_hp(65535);
    gameData.updateRobotData(statusMsg);
    QCOMPARE(robot->currentHP, 65535);
  }

  void testRadarHighlightPartialUpdatesAndRecovery() {
    GameData game;
    game.setCurrentRobotId(101);
    robomaster::RadarInfoToClient radar;
    for (int i = 0; i < 8; ++i)
      radar.add_robot_info();
    auto *entry = radar.mutable_robot_info(3); // 蓝方视角，敌方 7 号
    entry->set_target_pos_x(125);
    entry->set_target_pos_y(250);
    entry->set_is_high_light(2);
    game.updateRadarInfo(radar);
    const auto *robot = game.getRobotById(7);
    QVERIFY(robot);
    QCOMPARE(robot->isHighLight, 2);
    const auto initial = game.radarTiming().elapsed;
    QVERIFY(initial.isValid());

    entry->Clear();
    entry->set_is_high_light(3);
    entry->set_target_pos_x(999); // 坐标不完整，标识也无效
    game.updateRadarInfo(radar);
    QVERIFY(game.radarTiming().elapsed == initial);
    QCOMPARE(robot->posX, 1.25f);
    QCOMPARE(robot->isHighLight, 2);

    entry->clear_is_high_light();
    entry->set_target_pos_x(300);
    entry->set_target_pos_y(450);
    game.updateRadarInfo(radar);
    QCOMPARE(robot->isHighLight, 2); // 缺省不清除离线标识
    const auto positionTime = robot->coordinateFreshness.elapsed;
    entry->Clear();
    for (unsigned value : {1u, 0u}) {
      entry->set_is_high_light(value);
      game.updateRadarInfo(radar);
      QCOMPARE(robot->isHighLight, value);
      QCOMPARE(robot->posX, 3.0f);
      QCOMPARE(robot->posY, 4.5f);
      QVERIFY(robot->coordinateFreshness.elapsed == positionTime);
    }
    radar.add_robot_info();
    radar.mutable_robot_info(3)->set_is_high_light(2);
    const auto lastValid = game.radarTiming().elapsed;
    game.updateRadarInfo(radar);
    QCOMPARE(robot->isHighLight, 0);
    QVERIFY(game.radarTiming().elapsed == lastValid);
  }

  void testTelemetryExpiryAndIndependentRecovery() {
    GameData game;
    game.setMyRobotId(1);
    auto states = [&]() {
      return QList<int>{game.gameStatusFreshness(), game.robotPositionFreshness(),
                        game.robotHealthFreshness(), game.radarFreshness()};
    };
    constexpr int waiting = TelemetryTiming::AwaitingData;
    constexpr int fresh = TelemetryTiming::Fresh;
    constexpr int stale = TelemetryTiming::Stale;
    QCOMPARE(states(), QList<int>({waiting, waiting, waiting, waiting}));

    robomaster::GameStatus stage;
    stage.set_current_stage(4);
    robomaster::RobotPosition position;
    position.set_robot_id(1);
    position.set_x(0);
    position.set_y(0);
    robomaster::GlobalUnitStatus health;
    robomaster::RadarInfoToClient radar;
    for (int i = 0; i < 8; ++i) {
      health.add_robot_health(100 + i);
      radar.add_robot_info()->set_is_high_light(0);
    }
    game.updateGameStatus(stage);
    game.updateRobotPosition(position);
    game.updateGlobalUnitStatus(health);
    game.updateRadarInfo(radar);
    QCOMPARE(states(), QList<int>({fresh, fresh, fresh, fresh}));
    // 同时停发。1.5 秒的三类先过期，3 秒的血量仍有效。
    QTRY_COMPARE_WITH_TIMEOUT(states(), QList<int>({stale, stale, fresh, stale}), 2500);
    QVERIFY(game.robotPositionTiming().ageMs() >= GameData::kRobotPositionTimeoutMs);
    QVERIFY(game.radarTiming().ageMs() >= GameData::kRadarTimeoutMs);
    QTRY_COMPARE_WITH_TIMEOUT(states(), QList<int>({stale, stale, stale, stale}), 2500);
    QVERIFY(game.robotHealthTiming().ageMs() >= GameData::kRobotHealthTimeoutMs);

    // 过期后无效数据不能复活任何一类，合法的显式零可以。
    robomaster::GameStatus invalidStage;
    invalidStage.set_current_stage(99);
    game.updateGameStatus(invalidStage);
    auto invalidPosition = position;
    invalidPosition.set_y(std::numeric_limits<float>::quiet_NaN());
    game.updateRobotPosition(invalidPosition);
    auto invalidHealth = health;
    invalidHealth.add_robot_health(999);
    game.updateGlobalUnitStatus(invalidHealth);
    auto invalidRadar = radar;
    for (auto &entry : *invalidRadar.mutable_robot_info())
      entry.set_is_high_light(3);
    game.updateRadarInfo(invalidRadar);
    QCOMPARE(states(), QList<int>({stale, stale, stale, stale}));

    game.updateRadarInfo(radar);
    QCOMPARE(states(), QList<int>({stale, stale, stale, fresh}));
    game.updateRobotPosition(position);
    QCOMPARE(states(), QList<int>({stale, fresh, stale, fresh}));
    game.updateGlobalUnitStatus(health);
    QCOMPARE(states(), QList<int>({stale, fresh, fresh, fresh}));
    game.updateGameStatus(stage);
    QCOMPARE(states(), QList<int>({fresh, fresh, fresh, fresh}));
  }

  void testRadarInfoUsesEnemyThenAllyOrder() {
    for (const quint8 selfId : {1, 101}) {
      GameData gameData;
      gameData.setCurrentRobotId(selfId);
      const QList<quint8> order = selfId == 1 ? QList<quint8>{101, 103, 104, 107, 1, 3, 4, 7}
                                              : QList<quint8>{1, 3, 4, 7, 101, 103, 104, 107};
      robomaster::RadarInfoToClient packet;
      for (int i = 0; i < order.size(); ++i) {
        auto *info = packet.add_robot_info();
        info->set_target_pos_x(25 * (i + 1));
        info->set_target_pos_y(50 * (i + 1));
        info->set_is_high_light(i % 3);
      }
      gameData.updateRadarInfo(packet);
      for (int i = 0; i < order.size(); ++i) {
        const auto *robot = gameData.getRobotById(order[i]);
        QVERIFY(robot);
        QCOMPARE(robot->posX, 0.25f * (i + 1));
        QCOMPARE(robot->posY, 0.50f * (i + 1));
        QCOMPARE(robot->isHighLight, quint8(i % 3));
      }
      packet.mutable_robot_info(0)->set_target_pos_x(999);
      packet.mutable_robot_info()->RemoveLast();
      gameData.updateRadarInfo(packet);
      QCOMPARE(gameData.getRobotById(order[0])->posX, 0.25f);
    }
  }

  /**
   * @brief 测试伤害记录
   */
  void testDamageRecord() {
    GameData gameData;
    robomaster::RobotStatus victimStatus;
    victimStatus.set_id(101);
    victimStatus.set_hp(200);
    victimStatus.set_max_hp(200);
    gameData.updateRobotData(victimStatus);

    DamageEventData damageData;
    damageData.attackerId = 1;
    damageData.victimId = 101;
    damageData.damage = 50;
    damageData.armorId = 1;
    damageData.hurtType = 0;

    gameData.recordDamageEvent(damageData);

    // 验证伤害历史
    QCOMPARE(gameData.getDamageHistory().size(), 1);
    QCOMPARE(gameData.getDamageHistory().first().damage, 50);

    // 受击事件只记录伤害历史和刷新信号，权威 HP 仍由 RobotStatus /
    // GlobalUnitStatus 等状态包驱动，不能在这里本地扣血。
    const RobotData *victim = gameData.getRobotById(101);
    QVERIFY(victim != nullptr);
    QCOMPARE(victim->currentHP, 200);
    QCOMPARE(victim->maxHP, 200);
  }

  void testYellowCardUsesRefereeTotalForEngineer() {
    GameData gameData;
    gameData.setMyRobotId(2);
    QSignalSpy systemMessages(&gameData, &GameData::systemMessageReceived);

    robomaster::PenaltyInfo penalty;
    penalty.set_penalty_type(1);
    for (const unsigned total : {1u, 2u, 2u, 3u}) {
      penalty.set_total_penalty_num(total);
      gameData.updatePenalty(penalty);
      QCOMPARE(gameData.yellowCardCount(), static_cast<int>(total));
      QVERIFY(systemMessages.last().at(0).toString().contains(
          QStringLiteral("本局已累计 %1 张黄牌").arg(total)));
    }

    penalty.set_penalty_type(2);
    penalty.set_total_penalty_num(1);
    gameData.updatePenalty(penalty);
    QCOMPARE(gameData.yellowCardCount(), 3);
    QCOMPARE(systemMessages.count(), 4);
  }

  void testSpeedLockUsesOnlyExplicitOverspeedPenalty() {
    GameData gameData;
    gameData.setMyRobotId(1);
    robomaster::RobotStatus status;
    status.set_id(1);
    status.set_hp(150);
    status.set_chassis_enabled(false);
    status.set_muzzle_velocity(19.0f);
    gameData.updateRobotData(status);

    auto &hero = gameData.getRobotDataRef(1);
    QCOMPARE(hero.muzzleVelocity, 19.0f);
    QCOMPARE(hero.shootSpeedLimit,
             static_cast<float>(RM::RobotStats::HERO_BULLET_SPEED_LIMIT));
    QCOMPARE(hero.speedLockState, SpeedLockState::Normal);

    robomaster::PenaltyInfo penalty;
    penalty.set_penalty_type(1);
    penalty.set_total_penalty_num(1);
    penalty.set_penalty_effect_sec(15);
    gameData.updatePenalty(penalty);
    QCOMPARE(hero.speedLockState, SpeedLockState::Normal);

    penalty.set_penalty_type(6);
    penalty.set_penalty_effect_sec(0);
    gameData.updatePenalty(penalty);
    QCOMPARE(hero.speedLockState, SpeedLockState::Normal);

    penalty.set_penalty_effect_sec(15);
    gameData.updatePenalty(penalty);
    QCOMPARE(hero.speedLockState, SpeedLockState::Locked15s);
    QCOMPARE(hero.speedLockSeconds, 15);

    penalty.set_penalty_effect_sec(20);
    gameData.updatePenalty(penalty);
    QCOMPARE(hero.speedLockState, SpeedLockState::Locked20s);
    QCOMPARE(hero.speedLockSeconds, 20);
    QVERIFY(hero.speedLockDeadline.remainingTime() > 15000);

    hero.speedLockDeadline.setRemainingTime(0);
    QVERIFY(QMetaObject::invokeMethod(&gameData, "onUpdateTimer"));
    QCOMPARE(hero.speedLockState, SpeedLockState::Normal);
    QCOMPARE(hero.speedLockSeconds, 0);
  }

  void testOverPowerPenaltyUpdatesChassisStatus() {
    GameData gameData;
    gameData.setMyRobotId(1);

    QSignalSpy myRobotSpy(&gameData, &GameData::myRobotUpdated);

    robomaster::PenaltyInfo penalty;
    penalty.set_penalty_type(4);
    penalty.set_penalty_effect_sec(10);
    penalty.set_total_penalty_num(1);
    gameData.updatePenalty(penalty);

    QCOMPARE(gameData.chassisStatus(), QStringLiteral("超限断电 10s"));
    QVERIFY(myRobotSpy.count() >= 1);

    const int signalCountAfterFirstUpdate = myRobotSpy.count();
    penalty.set_penalty_effect_sec(7);
    gameData.updatePenalty(penalty);

    QCOMPARE(gameData.chassisStatus(), QStringLiteral("超限断电 7s"));
    QVERIFY(myRobotSpy.count() > signalCountAfterFirstUpdate);

    penalty.set_penalty_effect_sec(0);
    gameData.updatePenalty(penalty);

    QCOMPARE(gameData.chassisStatus(), QString());
  }

  void testHeroFrameSourceUpdatesForQmlImageProvider() {
    GameData gameData;
    QSignalSpy spy(&gameData, &GameData::heroFrameUpdated);

    QVERIFY(!gameData.hasHeroFrame());
    QCOMPARE(gameData.heroFrameRevision(), quint64(0));
    QVERIFY(gameData.heroFrameSource().isEmpty());

    QImage frame(8, 6, QImage::Format_RGB32);
    frame.fill(Qt::red);
    gameData.onVideoFrameReceived(frame);

    QVERIFY(gameData.hasHeroFrame());
    QCOMPARE(gameData.heroFrame().size(), QSize(8, 6));
    QCOMPARE(gameData.heroFrameRevision(), quint64(1));
    QVERIFY(gameData.heroFrameSource().startsWith(
        QStringLiteral("image://herovideo/frame?rev=1")));
    QCOMPARE(spy.count(), 1);

    gameData.clearHeroFrame();

    QVERIFY(!gameData.hasHeroFrame());
    QCOMPARE(gameData.heroFrameRevision(), quint64(2));
    QVERIFY(gameData.heroFrameSource().isEmpty());
    QCOMPARE(spy.count(), 2);
  }

  void testDartHitOcclusionDurationFollowsFixedTargetHitCount() {
    GameData gameData;

    gameData.simulateDartHit(1, 1);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionFixedHit1);

    gameData.simulateDartHit(1, 2);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionFixedHit2);

    gameData.simulateDartHit(1, 3);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionFixedHit3);

    gameData.simulateDartHit(1, 1);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionFixedHit4);
  }

  void testOfficialTechCoreStatusAndRemoteExchangePermission() {
    GameData gameData;

    robomaster::TechCoreMotionStateSync techCore;
    techCore.set_maximum_difficulty_level(4);
    techCore.set_basic_state(3);
    techCore.set_putin_state(1);
    techCore.set_move_state(1);
    techCore.set_rotate_state(0);
    techCore.set_enemy_core_status(2);
    techCore.set_remain_time_all(45);
    techCore.set_remain_time_step(5);

    QSignalSpy techCoreSpy(&gameData,
                           &GameData::techCoreMotionStateSyncUpdated);
    gameData.updateTechCoreMotionStateSync(techCore);

    QCOMPARE(techCoreSpy.count(), 1);
    QCOMPARE(gameData.maximumDifficultyLevel(), 4u);
    QCOMPARE(gameData.techCoreBasicState(), 3u);
    QCOMPARE(gameData.techCorePutinState(), 1u);
    QCOMPARE(gameData.techCoreMoveState(), 1u);
    QCOMPARE(gameData.techCoreRotateState(), 0u);
    QCOMPARE(gameData.enemyStatus(), 2u);
    QCOMPARE(gameData.remainTimeAll(), 45u);
    QCOMPARE(gameData.remainTimeStep(), 5u);

    robomaster::RoboMasterMessage eventWrapper;
    eventWrapper.mutable_event()->set_event_id(15);
    eventWrapper.mutable_event()->set_param("0");
    gameData.processProtocolData(eventWrapper);

    // Event 15 是飞镖闸门开启，不得修改 V2.0.0 工程装配同步状态。
    QCOMPARE(gameData.techCoreBasicState(), 3u);
    QCOMPARE(gameData.techCorePutinState(), 1u);
    QCOMPARE(gameData.techCoreMoveState(), 1u);
    QCOMPARE(gameData.techCoreRotateState(), 0u);
    QCOMPARE(gameData.enemyStatus(), 2u);

    eventWrapper.mutable_event()->set_event_id(14);
    eventWrapper.mutable_event()->set_param("1");
    gameData.processProtocolData(eventWrapper);

    // Event 14 是飞镖命中，也不得修改 V2.0.0 工程装配同步状态。
    QCOMPARE(gameData.techCoreBasicState(), 3u);
    QCOMPARE(gameData.techCorePutinState(), 1u);
    QCOMPARE(gameData.techCoreMoveState(), 1u);
    QCOMPARE(gameData.techCoreRotateState(), 0u);
    QCOMPARE(gameData.enemyStatus(), 2u);

    gameData.setMyRobotId(3);
    robomaster::RobotDynamicStatus dynamicStatus;
    dynamicStatus.set_is_out_of_combat(false);
    dynamicStatus.set_can_remote_heal(false);
    dynamicStatus.set_can_remote_ammo(true);
    gameData.updateRobotDynamicStatus(dynamicStatus);

    QVERIFY(gameData.canRemoteAmmo());
    QVERIFY(gameData.canRemoteExchange());
  }

  void testDartHitOcclusionDurationForMovingTargetsIsAlwaysTenSeconds() {
    GameData gameData;

    gameData.simulateDartHit(1, 1);
    gameData.simulateDartHit(1, 2);
    gameData.simulateDartHit(1, 3);

    gameData.simulateDartHit(1, 4);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionMovingTarget);

    gameData.simulateDartHit(1, 5);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionMovingTarget);
  }

  void testDartHitCountersResetWhenBattleReenters() {
    GameData gameData;

    gameData.simulateDartHit(1, 1);
    gameData.simulateDartHit(1, 2);
    QCOMPARE(gameData.redDartHits(), 2);

    robomaster::GameStatus status;
    status.set_current_round(1);
    status.set_current_stage(robomaster::GameStage::STAGE_PREPARATION);
    status.set_stage_countdown_sec(20);
    gameData.updateGameStatus(status);

    status.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    status.set_stage_countdown_sec(420);
    gameData.updateGameStatus(status);

    QCOMPARE(gameData.redDartHits(), 0);
    QCOMPARE(gameData.blueDartHits(), 0);

    gameData.simulateDartHit(1, 1);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionFixedHit1);
  }

  void testDartHitCountersResetWhenEnteringSettlement() {
    GameData gameData;

    gameData.simulateDartHit(1, 1);
    gameData.simulateDartHit(1, 2);
    gameData.simulateDartHit(1, 3);
    QCOMPARE(gameData.redDartHits(), 3);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionFixedHit3);

    robomaster::GameStatus status;
    status.set_current_round(1);
    status.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    status.set_stage_countdown_sec(0);
    gameData.updateGameStatus(status);

    QCOMPARE(gameData.redDartHits(), 0);
    QCOMPARE(gameData.blueDartHits(), 0);

    gameData.simulateDartHit(1, 1);
    QCOMPARE(gameData.redDartHits(), 1);
    QCOMPARE(gameData.dartMessageData().value("occlusionDurationSec").toInt(),
             RM::Dart::kOcclusionFixedHit1);
  }

  void testFieldControlSnapshotsAndRoundReset() {
    for (int id : {1, 101}) {
      GameData game;
      game.setMyRobotId(id);
      QSignalSpy changed(&game, &GameData::fieldControlChanged);
      const auto ally = id == 1 ? QStringLiteral("红方") : QStringLiteral("蓝方");
      const auto enemy = id == 1 ? QStringLiteral("蓝方") : QStringLiteral("红方");
      const QStringList expected{ally + "完全控制", ally + "临时控制",
                                 enemy + "临时控制", enemy + "完全控制"};
      robomaster::GlobalUnitStatus snapshot;
      for (int value = 1; value <= 4; ++value) {
        snapshot.set_outpost_r_status(value);
        snapshot.set_outpost_b_status(5 - value);
        snapshot.set_base_shield(value <= 2 ? 1 : 2);
        snapshot.set_enemy_base_shield(value <= 2 ? 1 : 2);
        game.updateGlobalUnitStatus(snapshot);
        QCOMPARE(game.redOutpostControlText(), expected.at(value - 1));
        QCOMPARE(game.blueOutpostControlText(), expected.at(4 - value));
        QCOMPARE(game.redBaseControlText(), value <= 2 ? QStringLiteral("红方完全控制")
                                                       : QStringLiteral("蓝方临时控制"));
        QCOMPARE(game.blueBaseControlText(), value <= 2 ? QStringLiteral("蓝方完全控制")
                                                        : QStringLiteral("红方临时控制"));
      }
      game.updateGlobalUnitStatus(snapshot);
      snapshot.Clear();
      snapshot.set_outpost_b_status(5);
      snapshot.set_base_shield(0);
      game.updateGlobalUnitStatus(snapshot);
      QCOMPARE(changed.count(), 4);
      QCOMPARE(game.blueOutpostControlText(), expected.first());
      QCOMPARE(game.redOutpostControlText(), expected.last());

      robomaster::GameStatus status;
      status.set_current_round(2);
      game.updateGameStatus(status);
      QCOMPARE(changed.count(), 5);
      QVERIFY(game.redOutpostControlText().isEmpty() && game.blueOutpostControlText().isEmpty());
      QVERIFY(game.redBaseControlText().isEmpty() && game.blueBaseControlText().isEmpty());
      snapshot.set_outpost_b_status(1);
      game.updateGlobalUnitStatus(snapshot);
      game.updateGameStatus(status);
      QCOMPARE(game.blueOutpostControlText(), expected.first());
      status.set_current_round(1);
      game.updateGameStatus(status);
      QVERIFY(game.blueOutpostControlText().isEmpty());
    }
  }

  void testPositionOccupationEvents_data() {
    QTest::addColumn<int>("eventId");
    QTest::addColumn<QByteArray>("parameter");
    QTest::addColumn<QString>("expectedMessage");

    QTest::newRow("red-outpost-red-temporary")
        << 5 << QByteArray("1") << QStringLiteral("红方临时占领 R 前哨阵地");
    QTest::newRow("red-outpost-red-complete")
        << 5 << QByteArray("2") << QStringLiteral("红方完全占领 R 前哨阵地");
    QTest::newRow("red-outpost-blue-temporary")
        << 5 << QByteArray("3") << QStringLiteral("蓝方临时占领 R 前哨阵地");
    QTest::newRow("red-outpost-blue-complete")
        << 5 << QByteArray("4") << QStringLiteral("蓝方完全占领 R 前哨阵地");
    QTest::newRow("blue-outpost-red-temporary")
        << 6 << QByteArray("1") << QStringLiteral("红方临时占领 B 前哨阵地");
    QTest::newRow("blue-outpost-red-complete")
        << 6 << QByteArray("2") << QStringLiteral("红方完全占领 B 前哨阵地");
    QTest::newRow("blue-outpost-blue-temporary")
        << 6 << QByteArray("3") << QStringLiteral("蓝方临时占领 B 前哨阵地");
    QTest::newRow("blue-outpost-blue-complete")
        << 6 << QByteArray("4") << QStringLiteral("蓝方完全占领 B 前哨阵地");
    QTest::newRow("red-base-red-complete")
        << 7 << QByteArray("1") << QStringLiteral("红方完全占领 R 基地阵地");
    QTest::newRow("red-base-blue-temporary")
        << 7 << QByteArray("2") << QStringLiteral("蓝方临时占领 R 基地阵地");
    QTest::newRow("blue-base-blue-complete")
        << 8 << QByteArray("1") << QStringLiteral("蓝方完全占领 B 基地阵地");
    QTest::newRow("blue-base-red-temporary")
        << 8 << QByteArray("2") << QStringLiteral("红方临时占领 B 基地阵地");
    QTest::newRow("outpost-invalid-status") << 6 << QByteArray("5") << QString();
    QTest::newRow("base-invalid-status") << 8 << QByteArray("3") << QString();
    QTest::newRow("base-legacy-team-name") << 7 << QByteArray("RED") << QString();
    QTest::newRow("base-empty-parameter") << 7 << QByteArray() << QString();
  }

  void testPositionOccupationEvents() {
    QFETCH(int, eventId);
    QFETCH(QByteArray, parameter);
    QFETCH(QString, expectedMessage);

    GameData gameData;
    QSignalSpy systemSpy(&gameData, &GameData::systemMessageReceived);
    QSignalSpy popupSpy(&gameData, &GameData::officialEventPopupRequested);
    robomaster::RoboMasterMessage message;
    auto *event = message.mutable_event();
    event->set_event_id(eventId);
    event->set_param(parameter.toStdString());

    gameData.processProtocolData(message);

    const QStringList sites{gameData.redOutpostControlText(), gameData.blueOutpostControlText(),
                            gameData.redBaseControlText(), gameData.blueBaseControlText()};
    for (int i = 0; i < sites.size(); ++i) {
      const auto expected = i + 5 == eventId && !expectedMessage.isEmpty()
                                ? expectedMessage.left(4) + QStringLiteral("控制") : QString();
      QCOMPARE(sites.at(i), expected);
    }
    if (expectedMessage.isEmpty()) {
      QCOMPARE(systemSpy.count(), 0);
      QCOMPARE(popupSpy.count(), 0);
      return;
    }
    QCOMPARE(systemSpy.count(), 1);
    QCOMPARE(systemSpy.takeFirst().at(0).toString(),
             QStringLiteral("7:00 ") + expectedMessage);
    QCOMPARE(popupSpy.count(), 1);
    const auto popup = popupSpy.takeFirst();
    QCOMPARE(popup.at(0).toInt(), eventId);
    QCOMPARE(popup.at(1).toString(), expectedMessage);
  }

  void testAllyBaseArmorOpenedUsesStateEdgesForRedPerspective() {
    GameData gameData;
    robomaster::GameStatus gameStatus;
    gameStatus.set_current_round(1);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);

    QSignalSpy armorOpenedSpy(
        &gameData, &GameData::allyBaseArmorOpenedTriggered);
    QSignalSpy baseStatusSpy(&gameData, &GameData::baseStatusChanged);

    robomaster::GlobalUnitStatus status;
    status.set_base_health(5000);
    status.set_base_shield(100);
    status.set_base_status(2);

    // 首包只建立基线，即使已经展开也不补播。
    gameData.updateGlobalUnitStatus(status, true);
    QCOMPARE(armorOpenedSpy.count(), 0);
    QCOMPARE(gameData.getRedBase().status, static_cast<quint8>(2));
    QCOMPARE(gameData.getRedBase().virtualShield, static_cast<quint16>(100));

    // 周期性重复快照不应重复触发。
    gameData.updateGlobalUnitStatus(status, true);
    QCOMPARE(armorOpenedSpy.count(), 0);

    status.set_base_status(1);
    gameData.updateGlobalUnitStatus(status, true);
    QCOMPARE(armorOpenedSpy.count(), 0);

    status.set_base_status(2);
    gameData.updateGlobalUnitStatus(status, true);
    QCOMPARE(armorOpenedSpy.count(), 1);

    gameData.updateGlobalUnitStatus(status, true);
    QCOMPARE(armorOpenedSpy.count(), 1);

    status.set_base_status(0);
    gameData.updateGlobalUnitStatus(status, true);
    status.set_base_status(2);
    gameData.updateGlobalUnitStatus(status, true);
    QCOMPARE(armorOpenedSpy.count(), 2);

    // 原有基地状态通知仍按状态变化发送。
    QCOMPARE(baseStatusSpy.count(), 5);
  }

  void testEnemyBaseArmorOpenedDoesNotTriggerAllyVoice() {
    GameData gameData;
    robomaster::GameStatus gameStatus;
    gameStatus.set_current_round(1);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);

    QSignalSpy armorOpenedSpy(
        &gameData, &GameData::allyBaseArmorOpenedTriggered);

    robomaster::GlobalUnitStatus status;
    status.set_base_health(5000);
    status.set_base_status(1);
    status.set_enemy_base_health(5000);
    status.set_enemy_base_status(1);
    gameData.updateGlobalUnitStatus(status);

    status.set_enemy_base_status(2);
    gameData.updateGlobalUnitStatus(status);
    QCOMPARE(armorOpenedSpy.count(), 0);
    QCOMPARE(gameData.getBlueBase().status, static_cast<quint8>(2));

    status.set_base_status(2);
    gameData.updateGlobalUnitStatus(status);
    QCOMPARE(armorOpenedSpy.count(), 1);
  }

  void testAllyBaseArmorOpenedUsesBluePerspective() {
    GameData gameData;
    gameData.setCurrentRobotId(101);
    robomaster::GameStatus gameStatus;
    gameStatus.set_current_round(1);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);

    QSignalSpy armorOpenedSpy(
        &gameData, &GameData::allyBaseArmorOpenedTriggered);

    robomaster::GlobalUnitStatus status;
    status.set_base_health(5000);
    status.set_base_shield(75);
    status.set_base_status(1);
    gameData.updateGlobalUnitStatus(status, true);
    QCOMPARE(armorOpenedSpy.count(), 0);

    status.set_base_status(2);
    gameData.updateGlobalUnitStatus(status, true);
    QCOMPARE(armorOpenedSpy.count(), 1);
    QCOMPARE(gameData.getBlueBase().status, static_cast<quint8>(2));
    QCOMPARE(gameData.getBlueBase().virtualShield, static_cast<quint16>(75));
  }

  void test2027GlobalUnitStatusPartialUpdates() {
    for (const quint8 self : {1, 101}) {
      GameData gameData;
      gameData.setCurrentRobotId(self);
      const bool blue = self == 101;
      const QList<int> ids = blue ? QList<int>{101, 103, 104, 107, 1, 3, 4, 7}
                                  : QList<int>{1, 3, 4, 7, 101, 103, 104, 107};
      robomaster::GlobalUnitStatus initial;
      initial.set_base_health(1400);
      initial.set_enemy_base_health(1200);
      initial.set_total_damage_ally(98);
      initial.set_total_damage_enemy(52);
      for (int i = 0; i < 8; ++i) initial.add_robot_health(100 + i);
      gameData.updateGlobalUnitStatus(initial);
      const auto valueAt = [&](int i) {
        const auto *robot = gameData.getRobotById(ids.at(i));
        return (i % 4 == 0) ? robot->allowedAmmo42mm : robot->allowedAmmo17mm;
      };
      QList<int> before;
      for (int i = 0; i < 8; ++i) before.append(valueAt(i));
      robomaster::GlobalUnitStatus delta;
      for (int v : {21, 22, 23, 24}) delta.add_robot_bullets(v);
      gameData.updateGlobalUnitStatus(delta);
      for (int count : {3, 5}) {
        robomaster::GlobalUnitStatus malformed;
        for (int i = 0; i < count; ++i) malformed.add_robot_bullets(999);
        for (int i = 0; i < 8; ++i) malformed.add_robot_health(100 + i);
        gameData.updateGlobalUnitStatus(malformed);
      }
      for (int i = 0; i < 8; ++i) {
        QCOMPARE(valueAt(i), i < 4 ? 21 + i : before.at(i));
        QCOMPARE(gameData.getRobotById(ids.at(i))->tabGlobalCurrentHP, 100 + i);
      }
      QCOMPARE(gameData.getRedBase().currentHP, blue ? 1200 : 1400);
      QCOMPARE(gameData.getBlueBase().currentHP, blue ? 1400 : 1200);
      QCOMPARE(gameData.getRedTeamStats().totalDamageDealt, blue ? 52 : 98);
      QCOMPARE(gameData.getBlueTeamStats().totalDamageDealt, blue ? 98 : 52);
    }
  }

  void test2027GlobalUnitStatusUsesFixedOutpostsAndFourRobotSlotsPerTeam() {
    for (const quint8 perspective : {1, 101}) {
      GameData gameData;
      gameData.setCurrentRobotId(perspective);
      robomaster::GlobalUnitStatus status;
      status.set_outpost_r_health(1110);
      status.set_outpost_b_health(910);
      status.set_outpost_r_status(4);
      status.set_outpost_b_status(3);
      status.set_base_shield(2);
      for (int hp = 101; hp <= 108; ++hp) {
        status.add_robot_health(hp);
      }

      gameData.updateGlobalUnitStatus(status);
      QCOMPARE(gameData.getRedOutpost().currentHP, 1110u);
      QCOMPARE(gameData.getBlueOutpost().currentHP, 910u);
      QVERIFY(!gameData.getRedOutpost().isDestroyed);
      QVERIFY(!gameData.getBlueOutpost().isDestroyed);
      QCOMPARE(gameData.getRedBase().virtualShield, 0u);
      QCOMPARE(gameData.getBlueBase().virtualShield, 0u);
      const bool blue = perspective == 101;
      const QList<int> ids = blue ? QList<int>{101, 103, 104, 107, 1, 3, 4, 7}
                                 : QList<int>{1, 3, 4, 7, 101, 103, 104, 107};
      for (int i = 0; i < ids.size(); ++i) {
        const auto *robot = gameData.getRobotById(static_cast<quint8>(ids.at(i)));
        QVERIFY(robot != nullptr);
        QVERIFY(robot->hasTabGlobalSnapshot);
        QCOMPARE(robot->tabGlobalCurrentHP, 101 + i);
      }

      status.clear_robot_health();
      for (int i = 0; i < 7; ++i) status.add_robot_health(11);
      for (int i = 0; i < 4; ++i) status.add_robot_bullets(21 + i);
      gameData.updateGlobalUnitStatus(status);
      QCOMPARE(gameData.getRobotById(perspective)->tabGlobalCurrentHP, 101);
      QCOMPARE(gameData.getRobotById(perspective)->allowedAmmo42mm, 21);
      QCOMPARE(gameData.getRobotById(ids.at(2))->allowedAmmo17mm, 23);
      status.add_robot_health(11);
      status.add_robot_health(11);
      gameData.updateGlobalUnitStatus(status);
      QCOMPARE(gameData.getRobotById(perspective)->tabGlobalCurrentHP, 101);

      status.clear_outpost_r_health();
      status.set_outpost_b_health(0);
      gameData.updateGlobalUnitStatus(status);
      QCOMPARE(gameData.getRedOutpost().currentHP, 1110u);
      QCOMPARE(gameData.getBlueOutpost().currentHP, 0u);
    }
  }

  void testAllyBaseArmorOpenedIsSuppressedBeforeBattle() {
    GameData gameData;
    QSignalSpy armorOpenedSpy(
        &gameData, &GameData::allyBaseArmorOpenedTriggered);

    robomaster::GameStatus gameStatus;
    gameStatus.set_current_round(1);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_PREPARATION);
    gameStatus.set_stage_countdown_sec(0);
    gameData.updateGameStatus(gameStatus);

    robomaster::GlobalUnitStatus status;
    status.set_base_health(5000);
    status.set_base_status(1);
    gameData.updateGlobalUnitStatus(status);
    status.set_base_status(2);
    gameData.updateGlobalUnitStatus(status);
    QCOMPARE(armorOpenedSpy.count(), 0);

    // 进入比赛后仍为展开状态时不补播准备阶段事件。
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);
    gameData.updateGlobalUnitStatus(status);
    QCOMPARE(armorOpenedSpy.count(), 0);

    // 比赛中离开状态 2 后再次展开应正常播报。
    status.set_base_status(1);
    gameData.updateGlobalUnitStatus(status);
    status.set_base_status(2);
    gameData.updateGlobalUnitStatus(status);
    QCOMPARE(armorOpenedSpy.count(), 1);
  }

  void testRuneVoicePromptFollowsGameClockAndRuneStatus() {
    GameData gameData;
    QSignalSpy voiceSpy(&gameData, &GameData::runeVoicePromptRequested);

    robomaster::GameStatus gameStatus;
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameStatus.set_stage_countdown_sec(420);
    gameStatus.set_current_round(1);
    gameData.updateGameStatus(gameStatus);

    robomaster::RuneStatusSync runeStatus;
    runeStatus.set_rune_status(1);
    gameData.updateRuneStatusSync(runeStatus);

    gameStatus.set_stage_countdown_sec(390);
    gameData.updateGameStatus(gameStatus);
    QCOMPARE(voiceSpy.count(), 1);
    QCOMPARE(voiceSpy.at(0).at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Small));
    QCOMPARE(voiceSpy.at(0).at(1).toInt(), 1);

    gameData.updateGameStatus(gameStatus);
    QCOMPARE(voiceSpy.count(), 1);

    runeStatus.set_rune_status(2);
    gameData.updateRuneStatusSync(runeStatus);
    gameStatus.set_stage_countdown_sec(360);
    gameData.updateGameStatus(gameStatus);
    QCOMPARE(voiceSpy.count(), 1);

    gameStatus.set_stage_countdown_sec(330);
    gameData.updateGameStatus(gameStatus);
    runeStatus.set_rune_status(3);
    gameData.updateRuneStatusSync(runeStatus);
    gameStatus.set_stage_countdown_sec(300);
    gameData.updateGameStatus(gameStatus);

    QCOMPARE(voiceSpy.count(), 2);
    QCOMPARE(voiceSpy.at(1).at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Small));
    QCOMPARE(voiceSpy.at(1).at(1).toInt(), 1);
  }

  void testRuneVoicePromptHandlesServerOpeningZeroSequence() {
    GameData gameData;
    QSignalSpy voiceSpy(&gameData, &GameData::runeVoicePromptRequested);

    robomaster::GameStatus gameStatus;
    gameStatus.set_current_round(1);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_COUNTDOWN);
    gameStatus.set_stage_countdown_sec(0);
    gameData.updateGameStatus(gameStatus);

    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameData.updateGameStatus(gameStatus);
    gameData.updateGameStatus(gameStatus);

    robomaster::RuneStatusSync runeStatus;
    runeStatus.set_rune_status(1);
    gameData.updateRuneStatusSync(runeStatus);

    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);
    gameStatus.set_stage_countdown_sec(390);
    gameData.updateGameStatus(gameStatus);

    QCOMPARE(voiceSpy.count(), 1);
    QCOMPARE(voiceSpy.at(0).at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Small));
    QCOMPARE(voiceSpy.at(0).at(1).toInt(), 1);

    gameStatus.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    gameStatus.set_stage_countdown_sec(0);
    gameData.updateGameStatus(gameStatus);
    gameStatus.set_current_round(2);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_COUNTDOWN);
    gameData.updateGameStatus(gameStatus);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameData.updateGameStatus(gameStatus);
    gameData.updateRuneStatusSync(runeStatus);
    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);
    gameStatus.set_stage_countdown_sec(390);
    gameData.updateGameStatus(gameStatus);

    QCOMPARE(voiceSpy.count(), 2);
    QCOMPARE(voiceSpy.at(1).at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Small));
    QCOMPARE(voiceSpy.at(1).at(1).toInt(), 1);
  }

  void testRuneVoicePromptHandlesServerOpeningOneSequence() {
    GameData gameData;
    QSignalSpy voiceSpy(&gameData, &GameData::runeVoicePromptRequested);

    robomaster::GameStatus gameStatus;
    gameStatus.set_current_round(1);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_COUNTDOWN);
    gameStatus.set_stage_countdown_sec(1);
    gameData.updateGameStatus(gameStatus);

    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameData.updateGameStatus(gameStatus);
    gameData.updateGameStatus(gameStatus);

    robomaster::RuneStatusSync runeStatus;
    runeStatus.set_rune_status(1);
    gameData.updateRuneStatusSync(runeStatus);

    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);
    gameStatus.set_stage_countdown_sec(390);
    gameData.updateGameStatus(gameStatus);

    QCOMPARE(voiceSpy.count(), 1);
    QCOMPARE(voiceSpy.at(0).at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Small));
    QCOMPARE(voiceSpy.at(0).at(1).toInt(), 1);
  }

  void testRuneVoiceSettlementResetsSameRoundSimulation() {
    GameData gameData;
    QSignalSpy voiceSpy(&gameData, &GameData::runeVoicePromptRequested);

    robomaster::GameStatus gameStatus;
    gameStatus.set_current_round(0);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_COUNTDOWN);
    gameStatus.set_stage_countdown_sec(1);
    gameData.updateGameStatus(gameStatus);

    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameData.updateGameStatus(gameStatus);

    robomaster::RuneStatusSync runeStatus;
    runeStatus.set_rune_status(1);
    gameData.updateRuneStatusSync(runeStatus);

    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);
    gameStatus.set_stage_countdown_sec(390);
    gameData.updateGameStatus(gameStatus);
    QCOMPARE(voiceSpy.count(), 1);
    QCOMPARE(voiceSpy.at(0).at(1).toInt(), 1);

    gameStatus.set_current_stage(robomaster::GameStage::STAGE_SETTLEMENT);
    gameStatus.set_stage_countdown_sec(0);
    gameData.updateGameStatus(gameStatus);

    gameStatus.set_current_stage(robomaster::GameStage::STAGE_COUNTDOWN);
    gameStatus.set_stage_countdown_sec(1);
    gameData.updateGameStatus(gameStatus);
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameData.updateGameStatus(gameStatus);
    gameData.updateRuneStatusSync(runeStatus);
    gameStatus.set_stage_countdown_sec(420);
    gameData.updateGameStatus(gameStatus);
    gameStatus.set_stage_countdown_sec(390);
    gameData.updateGameStatus(gameStatus);

    QCOMPARE(voiceSpy.count(), 2);
    QCOMPARE(voiceSpy.at(1).at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Small));
    QCOMPARE(voiceSpy.at(1).at(1).toInt(), 1);
  }

  void testRuneVoiceDirectActivatedStatusReducesPromptCount() {
    GameData gameData;
    QSignalSpy voiceSpy(&gameData, &GameData::runeVoicePromptRequested);

    robomaster::GameStatus gameStatus;
    gameStatus.set_current_stage(robomaster::GameStage::STAGE_BATTLE);
    gameStatus.set_stage_countdown_sec(420);
    gameStatus.set_current_round(1);
    gameData.updateGameStatus(gameStatus);

    robomaster::RuneStatusSync runeStatus;
    runeStatus.set_rune_status(1);
    gameData.updateRuneStatusSync(runeStatus);

    gameStatus.set_stage_countdown_sec(330);
    gameData.updateGameStatus(gameStatus);
    QCOMPARE(voiceSpy.count(), 1);
    QCOMPARE(voiceSpy.at(0).at(1).toInt(), 2);

    runeStatus.set_rune_status(3);
    gameData.updateRuneStatusSync(runeStatus);
    gameStatus.set_stage_countdown_sec(300);
    gameData.updateGameStatus(gameStatus);

    QCOMPARE(voiceSpy.count(), 2);
    QCOMPARE(voiceSpy.at(1).at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Small));
    QCOMPARE(voiceSpy.at(1).at(1).toInt(), 1);

    runeStatus.set_rune_status(1);
    gameData.updateRuneStatusSync(runeStatus);
    gameStatus.set_stage_countdown_sec(240);
    gameData.updateGameStatus(gameStatus);
    QCOMPARE(voiceSpy.last().at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Large));
    QCOMPARE(voiceSpy.last().at(1).toInt(), 1);

    runeStatus.set_rune_status(3);
    gameData.updateRuneStatusSync(runeStatus);
    gameStatus.set_stage_countdown_sec(210);
    gameData.updateGameStatus(gameStatus);
    QCOMPARE(voiceSpy.last().at(0).toInt(),
             static_cast<int>(RM::RuneVoiceType::Large));
    QCOMPARE(voiceSpy.last().at(1).toInt(), 1);
    QCOMPARE(voiceSpy.count(), 3);
  }

  void testRuneStatusChangeLoggingIgnoresRepeatedAndInvalidPackets() {
    GameData gameData;
    robomaster::RuneStatusSync runeStatus;
    QStringList capturedMessages;

    g_runeStatusLogMessages = &capturedMessages;
    const QtMessageHandler previousHandler =
        qInstallMessageHandler(captureRuneStatusLog);

    runeStatus.set_rune_status(1);
    gameData.updateRuneStatusSync(runeStatus);
    gameData.updateRuneStatusSync(runeStatus);

    runeStatus.set_rune_status(4);
    gameData.updateRuneStatusSync(runeStatus);

    runeStatus.set_rune_status(2);
    gameData.updateRuneStatusSync(runeStatus);
    gameData.updateRuneStatusSync(runeStatus);

    qInstallMessageHandler(previousHandler);
    g_runeStatusLogMessages = nullptr;

    QCOMPARE(capturedMessages.size(), 2);
    QVERIFY(capturedMessages.at(0).contains(QStringLiteral("old=unknown new=1")));
    QVERIFY(capturedMessages.at(0).contains(QStringLiteral("stage=0")));
    QVERIFY(capturedMessages.at(0).contains(QStringLiteral("gameTime=420")));
    QVERIFY(capturedMessages.at(1).contains(QStringLiteral("old=1 new=2")));
  }
};

QTEST_MAIN(TestGameData)
#include "test_game_data.moc"
