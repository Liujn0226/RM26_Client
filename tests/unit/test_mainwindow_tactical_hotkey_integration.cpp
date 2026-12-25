#include "core/GameData.h"
#include "core/TacticalAnalyzer.h"
#include "network/NetworkManager.h"
#include "ui/MainWindow.h"
#include "widgets/GameResultWidget.h"
#include "widgets/HeroVideoWidget.h"
#include "widgets/VideoBackgroundWidget.h"

#include <QApplication>
#include <QPainter>
#include <QPointer>
#include <QScreen>
#include <QElapsedTimer>
#include <QImage>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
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
  void testHiddenTacticalPageResumesWithLatestScore() {
    RM::MainWindow window(nullptr, false);
    auto *analyzer = window.findChild<RM::TacticalAnalyzer *>();
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *page = window.findChild<QQuickWidget *>(QStringLiteral("tacticalPageWidget"));
    QVERIFY(analyzer && network && page && page->rootObject());
    analyzer->setUseMockData(false);
    QTest::keyClick(&window, Qt::Key_T, Qt::ControlModifier);
    QVERIFY(page->isHidden());
    QVERIFY(analyzer->isRunning());
    QSignalSpy updates(analyzer, &RM::TacticalAnalyzer::snapshotUpdated);
    for (int score : {3, 7}) {
      robomaster::GameStatus status;
      status.set_current_stage(4);
      status.set_red_score(score);
      QVERIFY(deliver(network, QStringLiteral("GameStatus"), status));
      analyzer->analyze();
      QCOMPARE(analyzer->headerData().value("redScore").toInt(), score);
      QCOMPARE(updates.count(), 0);
    }
    QTest::keyClick(&window, Qt::Key_T, Qt::ControlModifier);
    QVERIFY(!page->isHidden());
    QCOMPARE(updates.count(), 1);
    QCOMPARE(page->rootObject()->property("header").toMap().value("redScore").toInt(), 7);
    analyzer->analyze();
    QCOMPARE(updates.count(), 2);
  }

  void testOperationVideoComposition() {
    if (!qEnvironmentVariableIsSet("RM_TEST_VIDEO_COMPOSITION") ||
        QGuiApplication::platformName() != "windows")
      QSKIP("Requires a visible Windows desktop and foreground test window");

    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    window.setWindowFlag(Qt::WindowStaysOnTopHint);
    window.resize(1280, 720);
    window.show();
    window.activateWindow();
    QTRY_VERIFY(window.isActiveWindow());
    auto *video = window.findChild<RM::VideoBackgroundWidget *>();
    auto *page = window.findChild<QQuickWidget *>(QStringLiteral("tacticalPageWidget"));
    QVERIFY(video && page);
    QTest::keyClick(&window, Qt::Key_T, Qt::ControlModifier);
    QTRY_VERIFY(!page->isVisible());
    video->playUrl("udp://127.0.0.1:0");

    const QColor bars[] = {Qt::red, Qt::green, Qt::yellow, Qt::blue, Qt::magenta, Qt::cyan};
    auto sendFrame = [&](int offset) {
      QImage frame(600, 360, QImage::Format_RGBX8888);
      QPainter painter(&frame);
      for (int i = 0; i < 6; ++i)
        painter.fillRect(i * 100, 0, 100, frame.height(), bars[(i + offset) % 6]);
      painter.end();
      emit video->getVideoReceiver()->imageReceivedTimed(offset + 1, frame, 0, 0, 0, 0, 0, 0);
    };
    // A correct GPU texture can still be hidden behind an opaque HUD.
    // Sample the composited desktop only inside our foreground client area.
    auto barsVisible = [&](int offset) {
      if (QApplication::topLevelAt(window.mapToGlobal(window.rect().center())) != &window)
        return false;
      const QPoint p = window.mapToGlobal(QPoint()) - window.screen()->geometry().topLeft();
      const QImage shot = window.screen()->grabWindow(
          0, p.x(), p.y(), window.width(), window.height()).toImage();
      if (shot.isNull())
        return false;
      for (int i = 0; i < 6; ++i) {
        const QColor actual = shot.pixelColor(shot.width() * (2 * i + 1) / 12,
                                              shot.height() * 2 / 5);
        const QColor expected = bars[(i + offset) % 6];
        if (qAbs(actual.red() - expected.red()) > 60 ||
            qAbs(actual.green() - expected.green()) > 60 ||
            qAbs(actual.blue() - expected.blue()) > 60)
          return false;
      }
      return true;
    };
    sendFrame(0);
    QTRY_VERIFY(video->presentedFrameCount() > 0);
    QTRY_VERIFY(barsVisible(0));
    window.toggleSettingsPanel();
    window.toggleSettingsPanel();
    QTest::keyClick(&window, Qt::Key_T, Qt::ControlModifier);
    QTRY_VERIFY(page->isVisible());
    QTest::keyClick(&window, Qt::Key_T, Qt::ControlModifier);
    QTRY_VERIFY(!page->isVisible());
    sendFrame(1);
    QTRY_VERIFY(barsVisible(1));
  }
  void testPerformanceAndMapDownlinksNeverSendCommands() {
    RM::MainWindow window(nullptr, false);
    auto *game = window.findChild<GameData *>();
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *panel = findPanel(window, QStringLiteral("SettingsPanel.qml"));
    auto *mini = findPanel(window, QStringLiteral("MiniMap.qml"));
    auto *page = window.findChild<QQuickWidget *>("tacticalPageWidget");
    QVERIFY(game && network && panel && mini && page);
    auto *settings = panel->rootObject();
    QVERIFY(settings && mini->rootObject() && page->rootObject());
    auto *large = page->rootObject()->findChild<QQuickItem *>("tacticalLargeMap");
    QVERIFY(large);
    auto *marker = large->findChild<QQuickItem *>("tacticalCommandMarker");
    QVERIFY(marker);
    QSignalSpy commands(settings, SIGNAL(performanceSelectionChanged(int,int,int)));
    QVERIFY(commands.isValid());
    game->setMyRobotId(103);
    robomaster::RobotPerformanceSelectionSync sync;
    sync.set_chassis(2);
    sync.set_shooter(1);
    sync.set_sentry_control(1);
    QVERIFY(deliver(network, "RobotPerformanceSelectionSync", sync));
    QCOMPARE(settings->property("chassisSelectionText").toString(), QStringLiteral("功率优先"));
    QCOMPARE(settings->property("shooterSelectionText").toString(), QStringLiteral("冷却优先"));
    QCOMPARE(settings->property("sentrySelectionText").toString(), QStringLiteral("半自动"));
    robomaster::RobotStaticStatus snapshot;
    snapshot.set_robot_id(103);
    snapshot.set_performance_system_chassis(1);
    QVERIFY(deliver(network, "RobotStaticStatus", snapshot));
    QCOMPARE(game->getCurrentRobot()->chassisPerformanceSelection, 2);
    sync.Clear();
    sync.set_shooter(0);
    QVERIFY(deliver(network, "RobotPerformanceSelectionSync", sync));
    QCOMPARE(settings->property("shooterSelectionText").toString(), QStringLiteral("初始设置"));
    QCOMPARE(settings->property("chassisSelectionText").toString(), QStringLiteral("功率优先"));
    game->setMyRobotId(3);
    QCOMPARE(settings->property("chassisSelectionText").toString(), QStringLiteral("初始设置"));
    QCOMPARE(settings->property("sentrySelectionText").toString(), QStringLiteral("自动"));
    QCOMPARE(commands.count(), 0);

    robomaster::MapClickInfo info;
    info.set_is_send_all(1);
    info.set_robot_id(std::string(7, 0));
    info.set_mode(1);
    info.set_type(3);
    info.set_map_x(7);
    info.set_map_y(12);
    QVERIFY(deliver(network, "MapClickInfo", info));
    QCOMPARE(marker->property("text").toString(), QStringLiteral("◎ 警戒"));
    QCOMPARE(marker->property("worldX").toDouble(), 0.25);
    QCOMPARE(marker->property("worldY").toDouble(), 0.8);
    auto *small = findQuickItem(mini->rootObject(), [](QQuickItem *item) {
      return item->property("markType").toInt() == 3;
    });
    QVERIFY(small);
    QCOMPARE(small->property("normX").toDouble(), 0.25);
    QCOMPARE(small->property("normY").toDouble(), 0.8);
    info.set_mode(2);
    info.set_enemy_id(107);
    info.set_type(1);
    robomaster::RobotPosition pos;
    pos.set_robot_id(107);
    pos.set_x(14);
    pos.set_y(3);
    QVERIFY(deliver(network, "RobotPosition", pos));
    QVERIFY(deliver(network, "MapClickInfo", info));
    QCOMPARE(marker->property("text").toString(), QStringLiteral("◎ 攻击"));
    QCOMPARE(marker->property("worldX").toDouble(), 0.5);
    QCOMPARE(marker->property("worldY").toDouble(), 0.2);
    QTRY_VERIFY_WITH_TIMEOUT(!marker->isVisible(), 2500);
  }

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

    const auto markerFor = [&](int id) {
      return findQuickItem(mini->rootObject(), [id](QQuickItem *item) {
        return item->objectName() == QStringLiteral("radarRobotMarker") &&
               item->property("robotId").toInt() == id;
      });
    };
    const auto checkRobot = [&](int id, const char *team, int state) {
      QTRY_VERIFY(markerFor(id) && markerFor(id)->property("isHighLight").toInt() == state);
      auto *marker = markerFor(id);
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
      QVERIFY(mini->rootObject()->property("pulseActive").toBool());
    }

    // 同一轮收到多包时只显示最新位置，不能销毁并重新创建标记。
    QPointer<QQuickItem> firstMarker = markerFor(1);
    QVERIFY(firstMarker);
    const auto originalX = firstMarker->property("posX").toDouble();
    radar.mutable_robot_info(0)->set_target_pos_x(600);
    QVERIFY(deliver(network, QStringLiteral("RadarInfoToClient"), radar));
    radar.mutable_robot_info(0)->set_target_pos_x(900);
    radar.mutable_robot_info(4)->set_is_high_light(0);
    QVERIFY(deliver(network, QStringLiteral("RadarInfoToClient"), radar));
    QVERIFY(firstMarker);
    QCOMPARE(firstMarker->property("posX").toDouble(), originalX);
    QTRY_VERIFY(!mini->rootObject()->property("pulseActive").toBool());
    QVERIFY(firstMarker);
    QCOMPARE(markerFor(1), firstMarker.data());
    QCOMPARE(firstMarker->property("posX").toDouble(), 9.0 / 28.0);
    for (const char *alarm : {"redBaseAttacked", "blueBaseAttacked"}) {
      QVERIFY(mini->rootObject()->setProperty(alarm, true));
      QVERIFY(mini->rootObject()->property("pulseActive").toBool());
      QVERIFY(mini->rootObject()->setProperty(alarm, false));
      QVERIFY(!mini->rootObject()->property("pulseActive").toBool());
    }
  }

  void testVideoKeepsBothBaseShieldsVisibleWithoutPulsing() {
    RM::MainWindow window(nullptr, /*startBackgroundServices=*/false);
    auto *top = findPanel(window, QStringLiteral("TopInfoBar.qml"));
    QVERIFY(top && top->rootObject());
    auto *bar = top->rootObject();
    QVERIFY(bar->setProperty("redInvincible", true));
    QVERIFY(bar->setProperty("blueInvincible", true));
    for (const double fps : {0.0, 60.0, 0.0}) {
      QVERIFY(bar->setProperty("videoPaintFps", fps));
      for (bool blue : {false, true}) {
        auto *shield = findQuickItem(bar, [blue](QQuickItem *item) {
          return item->property("pulseShield").isValid() &&
                 item->property("isBlue").toBool() == blue;
        });
        QVERIFY(shield);
        QVERIFY(shield->property("invincible").toBool());
        QCOMPARE(shield->property("pulseShield").toBool(), fps == 0.0);
      }
    }
  }

  void testKeyboardMouseConfirmation() {
    RM::MainWindow window(nullptr, false);
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *settings = findPanel(window, QStringLiteral("SettingsPanel.qml"));
    QVERIFY(network && settings && settings->rootObject());
    auto *toggle = settings->rootObject()->findChild<QQuickItem *>("keyboardMouseToggle");
    QVERIFY(toggle);
    QVERIFY(!network->isKeyboardMouseEnabled());
    window.resize(1600, 900);
    window.show();
    window.toggleSettingsPanel();
    QTRY_VERIFY(settings->isVisible());
    const auto dir = qEnvironmentVariable("RM_TEST_INPUT_SCREENSHOTS");
    if (!dir.isEmpty())
      settings->grab().save(dir + "/settings.png");
    const auto click = [&]() {
      QTest::mouseClick(settings, Qt::LeftButton, Qt::NoModifier,
                        toggle->mapToScene(toggle->boundingRect().center()).toPoint());
    };
    for (const auto action : {"取消", "关闭窗口", "确认开启"}) {
      bool shown = false;
      QTimer::singleShot(50, &window, [&]() {
        auto *dialog = window.findChild<QMessageBox *>();
        if (!dialog)
          return;
        if (!dir.isEmpty())
          dialog->grab().save(dir + "/confirmation.png");
        shown = dialog->text().contains(QStringLiteral("互斥")) &&
                dialog->defaultButton()->text() == QStringLiteral("取消");
        for (auto *button : dialog->buttons()) {
          if (button->text() == QString::fromUtf8(action)) {
            button->click();
            return;
          }
        }
        dialog->close();
      });
      click();
      QVERIFY(shown);
      QCOMPARE(network->isKeyboardMouseEnabled(), QString::fromUtf8(action) == "确认开启");
    }
    click();
    QVERIFY(!network->isKeyboardMouseEnabled());
    QVERIFY(!settings->rootObject()->property("keyboardMouseEnabled").toBool());
  }

  void testKeyboardMouseBrokerAndHud() {
    const QString exe = qEnvironmentVariable("RM_TEST_MOSQUITTO_EXE");
    if (exe.isEmpty())
      QSKIP("Set RM_TEST_MOSQUITTO_EXE for keyboard/mouse loopback checks");
    QTcpServer probe;
    QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
    const auto port = QByteArray::number(probe.serverPort());
    probe.close();
    const auto oldHost = qgetenv("RM_MQTT_BROKER");
    const auto oldPort = qgetenv("RM_MQTT_PORT");
    const auto restore = qScopeGuard([&]() {
      if (oldHost.isNull())
        qunsetenv("RM_MQTT_BROKER");
      else
        qputenv("RM_MQTT_BROKER", oldHost);
      if (oldPort.isNull())
        qunsetenv("RM_MQTT_PORT");
      else
        qputenv("RM_MQTT_PORT", oldPort);
    });
    qputenv("RM_MQTT_BROKER", "127.0.0.1");
    qputenv("RM_MQTT_PORT", port);
    QProcess broker;
    broker.start(exe, {"-p", QString::fromLatin1(port)});
    QVERIFY(broker.waitForStarted());
    const auto stop = qScopeGuard([&]() { broker.kill(); broker.waitForFinished(); });
    const auto uri = QStringLiteral("tcp://127.0.0.1:") + QString::fromLatin1(port);
    MqttManager observer;
    QSignalSpy frames(&observer, &MqttManager::messageReceived);
    QSignalSpy times(&observer, &MqttManager::messageObserved);
    observer.connectToBrokerAsync(uri, "input-observer", {"KeyboardMouseControl"});
    QTRY_VERIFY(observer.isConnected());

    RM::MainWindow window(nullptr, false);
    auto *network = window.findChild<RM::NetworkManager *>();
    auto *badge = window.findChild<QLabel *>("keyboardMouseBadge");
    QVERIFY(network && badge);
    QCOMPARE(badge->text(), "网络断开");
    QVERIFY(!network->isKeyboardMouseEnabled());
    window.resize(1600, 900);
    window.show();
    window.activateWindow();
    QTRY_VERIFY(window.isActiveWindow());
    QVERIFY(QMetaObject::invokeMethod(&window, "onSettingsLoginRequested",
                                     Q_ARG(QString, QStringLiteral("R3 - Standard"))));
    auto stage = [&](int value) {
      robomaster::GameStatus status;
      if (value >= 0)
        status.set_current_stage(value);
      status.set_stage_countdown_sec(0);
      QVERIFY(observer.publish("GameStatus", QByteArray::fromStdString(status.SerializeAsString()), 0));
    };
    QTRY_COMPARE(badge->text(), "阶段未知·只读");
    const auto dir = qEnvironmentVariable("RM_TEST_INPUT_SCREENSHOTS");
    if (!dir.isEmpty())
      window.grab().save(dir + "/unknown.png");
    stage(4);
    QTRY_COMPARE(badge->text(), "键鼠只读");
    if (!dir.isEmpty())
      window.grab().save(dir + "/tactical.png");
    QTest::keyClick(&window, Qt::Key_T, Qt::ControlModifier);
    auto *hint = window.findChild<QLabel *>("exchangeHint");
    auto *gameState = window.findChild<GameData *>();
    QVERIFY(hint && gameState);
    QTRY_VERIFY(hint->isVisible());
    {
      struct Restacks final : QObject {
        int count = 0;
        bool eventFilter(QObject *, QEvent *event) override {
          if (event->type() == QEvent::ZOrderChange)
            ++count;
          return false;
        }
      } restacks;
      hint->installEventFilter(&restacks);
      auto &robot = gameState->getRobotDataRef(gameState->currentRobotId());
      const auto savedHeal = robot.canRemoteHeal;
      const auto savedAmmo = robot.canRemoteAmmo;
      robot.canRemoteHeal = robot.canRemoteAmmo = false;
      emit gameState->myRobotUpdated();
      const auto disabledHint = hint->text();
      restacks.count = 0;
      emit gameState->myRobotUpdated();
      QCOMPARE(restacks.count, 0);
      robot.canRemoteHeal = robot.canRemoteAmmo = true;
      emit gameState->myRobotUpdated();
      QVERIFY(hint->text() != disabledHint);
      restacks.count = 0;
      emit gameState->myRobotUpdated();
      QCOMPARE(restacks.count, 0);
      robot.canRemoteHeal = savedHeal;
      robot.canRemoteAmmo = savedAmmo;
      emit gameState->myRobotUpdated();
    }
    if (!dir.isEmpty()) {
      window.toggleSettingsPanel();
      QTest::qWait(40);
      window.grab().save(dir + "/readonly.png");
      window.toggleSettingsPanel();
    }
    QTest::keyPress(&window, Qt::Key_W);
    QTest::mouseMove(&window, QPoint(100, 100));
    QTest::mouseMove(&window, QPoint(120, 120));
    QTest::qWait(80);
    QTest::keyRelease(&window, Qt::Key_W);
    QCOMPARE(frames.size(), 0);
    network->setKeyboardMouseEnabled(true);
    QTRY_COMPARE(badge->text(), "键鼠已接管");
    if (!dir.isEmpty())
      window.grab().save(dir + "/operation.png");
    QTest::keyPress(&window, Qt::Key_W);
    QTRY_VERIFY(frames.size() >= 3);
    robomaster::KeyboardMouseControl first;
    QVERIFY(first.ParseFromString(frames.first().at(1).toByteArray().toStdString()));
    QCOMPARE(first.keyboard_value(), 1u);
    QEvent deactivate(QEvent::WindowDeactivate);
    QApplication::sendEvent(&window, &deactivate);
    QTest::qWait(100);
    auto checkRelease = [&]() {
      QVERIFY(!frames.isEmpty());
      robomaster::KeyboardMouseControl msg;
      QVERIFY(msg.ParseFromString(frames.last().at(1).toByteArray().toStdString()));
      QCOMPARE(msg.keyboard_value(), 0u);
      QVERIFY(!msg.left_button_down() && !msg.right_button_down() && !msg.mid_button_down());
      QVERIFY(!msg.mouse_x() && !msg.mouse_y() && !msg.mouse_z());
    };
    checkRelease();
    auto count = frames.size();
    QEvent activate(QEvent::WindowActivate);
    QApplication::sendEvent(&window, &activate);
    QTest::qWait(80);
    QCOMPARE(frames.size(), count);
    QTest::keyRelease(&window, Qt::Key_W);

    QTest::keyPress(&window, Qt::Key_A);
    QTRY_VERIFY(frames.size() > count);
    stage(3);
    QTRY_COMPARE(badge->text(), "控制闭锁");
    if (!dir.isEmpty())
      window.grab().save(dir + "/locked.png");
    QTest::qWait(80);
    count = frames.size();
    stage(-1);
    stage(99);
    QTest::keyClick(&window, Qt::Key_W);
    QTest::qWait(100);
    QCOMPARE(badge->text(), "控制闭锁");
    QVERIFY(!network->sendKeyboardMouseControl(0, 0, 0, false, false, false, 1));
    stage(4);
    QTRY_COMPARE(badge->text(), "键鼠已接管");
    QTest::qWait(80);
    QCOMPARE(frames.size(), count);

    // 即使阶段数值相同，重新收到有效阶段也必须从过期恢复，且不恢复旧输入。
    QTRY_COMPARE(badge->text(), "阶段过期·只读");
    if (!dir.isEmpty())
      window.grab().save(dir + "/stale.png");
    QTest::keyClick(&window, Qt::Key_W);
    stage(-1);
    stage(99);
    QTest::qWait(100);
    QCOMPARE(badge->text(), "阶段过期·只读");
    stage(4);
    QTRY_COMPARE(badge->text(), "键鼠已接管");
    QTest::qWait(80);
    QCOMPARE(frames.size(), count);
    QTimer heartbeat;
    connect(&heartbeat, &QTimer::timeout, &window, [&]() { stage(4); });
    heartbeat.start(400);

    // 高频调用实际发布入口，紧接着要求全零释放。观察者计入所有清理帧。
    QElapsedTimer elapsed;
    elapsed.start();
    int accepted = 0;
    while (elapsed.elapsed() < 2200) {
      if (network->sendKeyboardMouseControl(0, 0, 0, true, false, false, 1)) {
        ++accepted;
        if (accepted % 8 == 0)
          network->releaseKeyboardMouse();
      }
      QTest::qWait(1);
    }
    network->setKeyboardMouseEnabled(false);
    QTest::qWait(120);
    checkRelease();
    QVERIFY(accepted > 20);
    QCOMPARE(badge->text(), "键鼠只读");
    QCOMPARE(frames.size(), times.size());
    QCOMPARE(quint64(frames.size()), network->totalKeyboardMouseControlSent());
    int peak = 0, releases = 0;
    for (int i = 0, start = 0; i < times.size(); ++i) {
      const auto ms = times.at(i).at(3).toLongLong();
      while (ms - times.at(start).at(3).toLongLong() >= 1000)
        ++start;
      peak = qMax(peak, i - start + 1);
      robomaster::KeyboardMouseControl msg;
      QVERIFY(msg.ParseFromString(frames.at(i).at(1).toByteArray().toStdString()));
      if (!msg.keyboard_value() && !msg.left_button_down())
        ++releases;
    }
    qInfo() << "KeyboardMouseControl frames" << frames.size() << "releases" << releases
            << "peak_1s" << peak;
    QVERIFY(releases >= accepted / 8 + 1);
    QVERIFY(peak <= 75);
    count = frames.size();
    network->setKeyboardMouseEnabled(true);
    QTest::qWait(80);
    QCOMPARE(frames.size(), count);
    QTest::keyPress(&window, Qt::Key_W);
    QTRY_VERIFY(frames.size() > count);
    heartbeat.stop();
    network->stopMqtt();
    QTRY_COMPARE(badge->text(), "网络断开");
    if (!dir.isEmpty())
      window.grab().save(dir + "/offline.png");
    QTest::qWait(80);
    count = frames.size();
    network->startMqtt(uri, "3");
    QTRY_COMPARE(badge->text(), "阶段未知·只读");
    stage(4);
    QTRY_COMPARE(badge->text(), "键鼠已接管");
    QTest::qWait(100);
    QCOMPARE(frames.size(), count);
    QTest::keyPress(&window, Qt::Key_D);
    QTRY_VERIFY(frames.size() > count);
    robomaster::KeyboardMouseControl resumed;
    QVERIFY(resumed.ParseFromString(frames.last().at(1).toByteArray().toStdString()));
    QCOMPARE(resumed.keyboard_value(), 8u); // 只有 D，断线前的 W 未恢复。
    window.close();
    QTest::qWait(100);
    checkRelease();
    QVERIFY(!network->isKeyboardMouseEnabled());
    network->stopMqtt();
    observer.disconnect();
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
