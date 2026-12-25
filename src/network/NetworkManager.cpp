// SPDX-License-Identifier: MIT
/**
 * @file NetworkManager.cpp
 * @brief 网络通信管理器实现文件
 * @details 本文件实现了 NetworkManager 类的所有成员函数。
 *          主要包括 UDP 套接字的初始化、数据收发、以及数据解析分发逻辑。
 *
 * @author Clear
 * @date 2025-11-29
 * @copyright Copyright (c) 2025 Fudan University EGA Team (复旦大学星云 EGA 机器人战队).
 */

// --- 头文件包含 ---
#include "NetworkManager.h"
#include "MapClickProtocol.h"
#include "../core/CustomDataTypes.h"  // 自定义数据结构定义
#include "../core/LogFileNaming.h"
#include "../config/ConfigManager.h" // 配置管理器，获取服务器 IP 和端口
#include "MqttLogger.h"
#include "robomaster.pb.h" // Protobuf 生成的消息类
#include <QCoreApplication>
#include <QDebug>                    // Qt 调试输出
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QMutex>
#include <QMutexLocker>
#include <QNetworkProxy>
#include <QThread>
#include <cstring>
#include <QDateTime>
#include <algorithm>
#include <utility>

namespace RM {

#ifdef RM_HAS_MQTT
namespace {
constexpr int kCustomByteBlockMaxBytes = 300;
constexpr int kCustomControlMaxBytes = 60;
constexpr int kLegacyVideoPrefixBytes = 3;

bool verboseVideoLogEnabled() {
  static const bool enabled = qEnvironmentVariableIsSet("RM_VERBOSE_VIDEO_LOG");
  return enabled;
}

bool isHighRateVideoMessage(const QString &topic, const QByteArray &payload) {
  return topic == QLatin1String("CustomByteBlock") && payload.size() > 100;
}

template <typename RepeatedFieldT>
QJsonArray repeatedFieldToJsonArray(const RepeatedFieldT &field) {
  QJsonArray array;
  for (const auto value : field) {
    array.append(static_cast<int>(value));
  }
  return array;
}

template <typename MessageT>
QByteArray serializeMessage(const MessageT &message) {
  std::string buffer;
  if (!message.SerializeToString(&buffer)) {
    return {};
  }
  return QByteArray(buffer.data(), static_cast<int>(buffer.size()));
}

QString mqttTopicForMessage(const robomaster::RoboMasterMessage &message) {
  switch (message.payload_case()) {
  case robomaster::RoboMasterMessage::kMapClick:
    return QStringLiteral("MapClickCmd");
  case robomaster::RoboMasterMessage::kCommonCommand:
    return QStringLiteral("CommonCommand");
  default:
    return {};
  }
}

QString assemblyOperationName(int operation) {
  switch (operation) {
  case 0:
    return QStringLiteral("start_exchange");
  case 1:
    return QStringLiteral("confirm_assembly");
  case 2:
    return QStringLiteral("cancel_assembly");
  default:
    return QStringLiteral("unknown");
  }
}

QString resolveRepoRootForMqttDump() {
  const QString overrideRoot =
      qEnvironmentVariable("RM_MQTT_DUMP_ROOT").trimmed();
  if (!overrideRoot.isEmpty()) {
    return overrideRoot;
  }

  QDir dir(QCoreApplication::applicationDirPath());
  for (int i = 0; i < 8; ++i) {
    const bool hasConfig = QFileInfo::exists(dir.filePath("config.json"));
    const bool hasSourceDir = QFileInfo(dir.filePath("src")).isDir();
    if (hasConfig && hasSourceDir) {
      return dir.absolutePath();
    }
    if (!dir.cdUp()) {
      break;
    }
  }

  return QDir::currentPath();
}

QString mqttDumpFilePath() {
  static const QString path = []() {
    QDir root(resolveRepoRootForMqttDump());
    root.mkpath(QStringLiteral("tmp/log"));
    return timestampedFilePath(
        root.filePath(QStringLiteral("tmp/log/mqtt_rx.log")));
  }();
  return path;
}

QJsonObject mqttDumpBase(const QString &stage, const QString &topic,
                         const QByteArray &payload, const GameData *gameData) {
  QJsonObject obj;
  obj.insert(QStringLiteral("ts"),
             QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
  obj.insert(QStringLiteral("stage"), stage);
  obj.insert(QStringLiteral("topic"), topic);
  obj.insert(QStringLiteral("bytes"), payload.size());
  obj.insert(QStringLiteral("prefix_hex"),
             QString::fromLatin1(payload.left(24).toHex()));
  if (gameData) {
    obj.insert(QStringLiteral("current_robot_id"), gameData->getMyRobotId());
  }
  return obj;
}

void appendMqttDump(QJsonObject obj) {
  static QMutex mutex;
  QMutexLocker locker(&mutex);

  const QString path = mqttDumpFilePath();
  QFileInfo info(path);
  QDir().mkpath(info.absolutePath());

  QFile file(path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
    qWarning() << "NetworkManager: failed to open MQTT dump file" << path;
    return;
  }

  file.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
  file.write("\n");
  file.flush();
}

void dumpMqttEvent(const QString &stage, const QString &topic,
                   const QByteArray &payload, const GameData *gameData,
                   const QString &summary = QString(),
                   const QJsonObject &extra = QJsonObject()) {
  // 视频分片每秒可达数百条。默认禁止逐片 open/write/flush；需要抓取完整
  // 诊断证据时显式设置 RM_VERBOSE_VIDEO_LOG=1。
  if (isHighRateVideoMessage(topic, payload) && !verboseVideoLogEnabled()) {
    return;
  }
  QJsonObject obj = mqttDumpBase(stage, topic, payload, gameData);
  if (!summary.isEmpty()) {
    obj.insert(QStringLiteral("summary"), summary);
  }
  for (auto it = extra.begin(); it != extra.end(); ++it) {
    obj.insert(it.key(), it.value());
  }
  appendMqttDump(obj);
}
} // namespace
#endif

// --- 构造与析构 ---

/**
 * @brief 构造函数实现
 * @details 执行以下初始化步骤：
 *          1. 调用父类构造函数
 *          2. 保存 GameData 指针
 *          3. 创建 QUdpSocket 实例
 *          4. 连接 readyRead 信号到 onReadyRead 槽
 *
 * @param gameData 比赛数据中心指针
 * @param parent   Qt 父对象
 */
NetworkManager::NetworkManager(GameData *gameData, QObject *parent)
    : QObject(parent), m_gameData(gameData) {
  m_keyboardMouseReleaseTimer.setSingleShot(true);
  m_keyboardMouseReleaseTimer.setTimerType(Qt::PreciseTimer);
  connect(&m_keyboardMouseReleaseTimer, &QTimer::timeout, this,
          &NetworkManager::releaseKeyboardMouse);
  if (m_gameData) {
    m_lastNotifiedGate = controlGate();
    connect(m_gameData, &GameData::mqttStageChanged, this, [this]() {
      qInfo().noquote() << QStringLiteral("[GameStatus] current_stage=%1")
                               .arg(int(*m_gameData->getGameState().lastMqttStage));
      refreshControlGate();
    });
    connect(m_gameData, &GameData::dataFreshnessChanged,
            this, &NetworkManager::refreshControlGate);
  }

  // 创建 UDP 套接字，设置 this 为父对象以便自动内存管理
  m_udpSocket = new QUdpSocket(this);
  // 环境里可能存在 HTTP/SOCKS 代理；UDP bind 在代理模式下会失败。
  m_udpSocket->setProxy(QNetworkProxy::NoProxy);

  // 连接信号槽：当有数据可读时调用 onReadyRead
  connect(m_udpSocket, &QUdpSocket::readyRead, this,
          &NetworkManager::onReadyRead);
}

/**
 * @brief 析构函数实现
 * @details 确保在对象销毁前调用 stopListening 关闭套接字。
 *          QUdpSocket 由于设置了父对象，会在父对象销毁时自动删除。
 */
NetworkManager::~NetworkManager() { stopListening(); }

// --- 连接控制函数 ---

/**
 * @brief 启动 UDP 监听
 * @details 尝试将 UDP 套接字绑定到指定端口。
 *
 *          绑定过程：
 *          1. 调用 QUdpSocket::bind(QHostAddress::Any, port)
 *          2. QHostAddress::Any 表示监听所有可用网络接口
 *          3. 成功则输出调试信息，失败则发送错误信号
 *
 * @param port 要监听的端口号
 * @return true 绑定成功，false 绑定失败
 */
bool NetworkManager::startListening(quint16 port) {
  if (!m_udpSocket) {
    qCritical() << "NetworkManager: UDP socket is null";
    emit errorOccurred(QStringLiteral("UDP socket is null"));
    return false;
  }

  if (m_udpSocket->state() != QAbstractSocket::UnconnectedState ||
      m_udpSocket->localPort() != 0) {
    qInfo() << "NetworkManager: closing stale UDP socket before rebinding"
            << "state=" << m_udpSocket->state()
            << "localPort=" << m_udpSocket->localPort();
    m_udpSocket->close();
  }

  // 尝试绑定端口
  if (m_udpSocket->bind(QHostAddress::Any, port,
                        QUdpSocket::ShareAddress |
                            QUdpSocket::ReuseAddressHint)) {
    qDebug() << "NetworkManager: Listening on port" << port;
    return true;
  } else {
    // 绑定失败，输出错误日志并发送信号
    qCritical() << "NetworkManager: Failed to bind port" << port
                << "error=" << m_udpSocket->errorString();
    emit errorOccurred(m_udpSocket->errorString());
    return false;
  }
}

/**
 * @brief 停止 UDP 监听
 * @details 如果套接字当前处于已连接状态，则关闭它。
 *          检查状态避免重复关闭导致的警告。
 */
void NetworkManager::stopListening() {
  // 只有在套接字未处于未连接状态时才需要关闭
  if (m_udpSocket->state() != QAbstractSocket::UnconnectedState) {
    m_udpSocket->close();
    qDebug() << "NetworkManager: Stopped listening";
  }
}

/**
bool NetworkManager::isUdpListening() const {
  return m_udpSocket && m_udpSocket->state() == QAbstractSocket::BoundState;
}

quint16 NetworkManager::listeningPort() const {
  return m_udpSocket ? m_udpSocket->localPort() : 0;
}
*/
bool NetworkManager::isUdpListening() const {
  return m_udpSocket && m_udpSocket->state() == QAbstractSocket::BoundState;
}

quint16 NetworkManager::listeningPort() const {
  return m_udpSocket ? m_udpSocket->localPort() : 0;
}

// --- 数据发送函数 ---

#ifdef RM_HAS_MQTT
bool NetworkManager::sendCustomControl(const QByteArray &data) {
  if (data.isEmpty() || data.size() > kCustomControlMaxBytes) {
    qWarning() << "CustomControl: invalid data length" << data.size();
    return false;
  }
  robomaster::CustomControl message;
  message.set_data(data.constData(), static_cast<size_t>(data.size()));
  const QByteArray payload = serializeMessage(message);
  if (payload.isEmpty() ||
      !publishControl(QStringLiteral("CustomControl"), payload)) {
    return false;
  }
  emit dataSent(payload);
  return true;
}
#endif

void NetworkManager::sendData(const QByteArray &data,
                              const QHostAddress &address, quint16 port) {
#ifdef RM_HAS_MQTT
  Q_UNUSED(address);
  Q_UNUSED(port);
  sendCustomControl(data);
#else
  writeControlDatagram(QStringLiteral("CustomControl"), data, address, port);
#endif
}

/**
 * @brief 发送 Protobuf 消息
 * @details 将 RoboMasterMessage 对象序列化为字节数组后发送。
 *          目标服务器地址从 ConfigManager 单例获取。
 *
 *          发送流程：
 *          1. 调用 Protocol::serializePacket 序列化消息
 *          2. 检查序列化结果是否为空
 *          3. 从 ConfigManager 获取服务器 IP 和端口
 *          4. 发送数据包
 *
 * @param message 待发送的 Protobuf 消息
 * @param address 目标地址（实际不使用，保留用于接口一致性）
 * @param port    目标端口（实际不使用，保留用于接口一致性）
 */
void NetworkManager::sendData(const robomaster::RoboMasterMessage &message,
                              const QHostAddress &address, quint16 port) {
#ifdef RM_HAS_MQTT
  Q_UNUSED(address);
  Q_UNUSED(port);
  {
    const QString topic = mqttTopicForMessage(message);
    if (topic.isEmpty()) {
      qWarning() << "NetworkManager: Unsupported official MQTT payload case:"
                 << message.payload_case();
      return;
    }

    QByteArray payload;
    switch (message.payload_case()) {
    case robomaster::RoboMasterMessage::kMapClick:
    {
      // 旧封装只作为调用入口，所有 MQTT 上行均重新编码为 MapClickCmd。
      const auto &legacy = message.map_click();
      QList<quint32> targets;
      if (legacy.robot_id().size() != 7 || legacy.is_send_all() > 2 ||
          (legacy.mode() != 1 && legacy.mode() != 2) ||
          (legacy.mode() == 2) != (legacy.enemy_id() != 0))
        return;
      for (unsigned char id : legacy.robot_id())
        if (id)
          targets.append(id);
      sendMapClickCommand(targets, legacy.map_x(), legacy.map_y(), legacy.type(),
                          legacy.ascii(), legacy.enemy_id(), legacy.is_send_all());
      return;
    }
    case robomaster::RoboMasterMessage::kCommonCommand:
      payload = serializeMessage(message.common_command());
      break;
    default:
      break;
    }

    if (payload.isEmpty()) {
      qWarning() << "NetworkManager: Failed to serialize message for MQTT topic"
                 << topic;
      return;
    }

    if (publishControl(topic, payload))
      emit dataSent(payload);
    return;
  }
#endif

  // 序列化 Protobuf 消息为字节数组
  QByteArray packet = Protocol::serializePacket(message);

  if (!packet.isEmpty()) {
    // 从配置中获取服务器地址
    QString serverIp = ConfigManager::instance().getServerIP();
    quint16 serverPort = ConfigManager::instance().getServerPort();

    // 发送到服务器
    if (message.has_client_status()) {
      if (m_udpSocket->writeDatagram(packet, QHostAddress(serverIp), serverPort) == packet.size())
        emit dataSent(packet);
    } else {
      const bool map = message.has_map_click() || message.has_map_marking();
      writeControlDatagram(map ? QStringLiteral("MapMarking") : QStringLiteral("RoboMasterMessage"),
                           packet, QHostAddress(serverIp), serverPort);
    }
  } else {
    // 序列化失败警告
    qWarning() << "NetworkManager: Failed to serialize message for sending";
  }
}

/**
 * @brief 发送地图标记消息
 * @details 旧版 UDP 接口。
 *          官方 V1.3.0 MQTT 模式下应改用 MapClickCmd。
 *
 * @param x    标记点 X 坐标
 * @param y    标记点 Y 坐标
 * @param type 标记类型（攻击/防守/其他）
 */
bool NetworkManager::sendMapMarking(float x, float y, int type) {
  if (!checkControlGate(QStringLiteral("MapMarking")))
    return false;
#ifdef RM_HAS_MQTT
  if (m_mqttManager) {
    qWarning() << "NetworkManager: MapMarking is a legacy UDP-only message and"
                  " is not part of the official MQTT custom client protocol";
    return false;
  }
#endif

  // 创建消息对象
  robomaster::RoboMasterMessage msg;

  // 设置 map_marking 字段
  auto *marking = msg.mutable_map_marking();
  marking->set_x(x);
  marking->set_y(y);
  marking->set_mark_type(type);

  // 序列化并发送
  QByteArray packet = Protocol::serializePacket(msg);
  if (!packet.isEmpty()) {
    QString serverIp = ConfigManager::instance().getServerIP();
    quint16 serverPort = ConfigManager::instance().getServerPort();
    return writeControlDatagram(QStringLiteral("MapMarking"), packet,
                                QHostAddress(serverIp), serverPort);
  } else {
    qWarning() << "NetworkManager: Failed to serialize map marking message";
  }
  return false;
}

/**
 * @brief 发送机器人控制指令
 * @details 旧版 UDP 接口。
 *          官方 V1.3.0 MQTT 模式下不再使用 RobotCommand。
 *
 * @param cmdType  指令类型编码
 * @param targetId 目标机器人 ID
 */
void NetworkManager::sendRobotCommand(int cmdType, int targetId) {
  if (!checkControlGate(QStringLiteral("RobotCommand")))
    return;
#ifdef RM_HAS_MQTT
  if (m_mqttManager) {
    qWarning() << "NetworkManager: RobotCommand is a legacy UDP-only message and"
                  " is not part of the official MQTT custom client protocol";
    return;
  }
#endif

  // 创建消息对象
  robomaster::RoboMasterMessage msg;

  // 设置 robot_cmd 字段
  auto *cmd = msg.mutable_robot_cmd();
  cmd->set_cmd_type(cmdType);
  cmd->set_target_id(targetId);

  // 序列化并发送
  QByteArray packet = Protocol::serializePacket(msg);
  if (!packet.isEmpty()) {
    QString serverIp = ConfigManager::instance().getServerIP();
    quint16 serverPort = ConfigManager::instance().getServerPort();
    writeControlDatagram(QStringLiteral("RobotCommand"), packet,
                         QHostAddress(serverIp), serverPort);
  } else {
    qWarning() << "NetworkManager: Failed to serialize robot command message";
  }
}

void NetworkManager::sendCommonCommand(int cmdType, int param) {
#ifdef RM_HAS_MQTT
  robomaster::CommonCommand message;
  message.set_cmd_type(static_cast<uint32_t>(cmdType));
  message.set_param(static_cast<uint32_t>(param));

  const QByteArray payload = serializeMessage(message);
  if (payload.isEmpty()) {
    qWarning() << "NetworkManager: Failed to serialize CommonCommand protobuf";
    return;
  }

  // 如果启用了 MQTT 支持，尝试通过 MQTT 发布；否则记录并丢弃命令
  if (publishControl(QStringLiteral("CommonCommand"), payload)) {
    qInfo() << "NetworkManager: Published CommonCommand via MQTT"
            << "cmdType=" << cmdType << "param=" << param
            << "bytes=" << payload.size();
    emit dataSent(payload);
    return;
  }

#else
  Q_UNUSED(cmdType);
  Q_UNUSED(param);
  qWarning() << "NetworkManager: MQTT not available in this build, dropping CommonCommand cmdType=" << cmdType << " param=" << param;
#endif
}

void NetworkManager::sendDartCommand(uint32_t targetId, bool open, bool launchConfirm) {
#ifdef RM_HAS_MQTT
  robomaster::DartCommand cmd;
  cmd.set_target_id(targetId);
  cmd.set_open(open);
  cmd.set_launch_confirm(launchConfirm);

  const QByteArray payload = serializeMessage(cmd);
  if (payload.isEmpty()) {
    qWarning() << "[DartDebug] NetworkManager: Failed to serialize DartCommand protobuf";
    return;
  }

  if (publishControl(QStringLiteral("DartCommand"), payload)) {
    qInfo() << "[DartDebug] NetworkManager: Published DartCommand via MQTT"
            << "targetId=" << targetId << "open=" << open << "launchConfirm=" << launchConfirm
            << "bytes=" << payload.size();
    emit dataSent(payload);
    return;
  }

#else
  Q_UNUSED(targetId);
  Q_UNUSED(open);
  Q_UNUSED(launchConfirm);
  qWarning() << "[DartDebug] NetworkManager: MQTT not available in this build, dropping DartCommand"
             << "targetId=" << targetId << "open=" << open << "launchConfirm=" << launchConfirm;
#endif
}

bool NetworkManager::keyboardMouseOnline() const {
#ifdef RM_HAS_MQTT
  return isMqttConnected();
#else
  return false;
#endif
}

NetworkManager::ControlGate NetworkManager::controlGate() const {
  // 不使用 UDP 阶段、剩余秒数或 UI 的刷新缓存来解锁。
  if (!m_gameData || !m_gameData->getGameState().lastMqttStage)
    return ControlGate::AwaitingStage;
  const auto freshness = m_gameData->mqttStageFreshness();
  if (freshness == TelemetryTiming::AwaitingData)
    return ControlGate::AwaitingStage;
  if (*m_gameData->getGameState().lastMqttStage == GameStage::COUNTDOWN)
    return ControlGate::Countdown;
  return freshness == TelemetryTiming::Fresh ? ControlGate::Open : ControlGate::Stale;
}

static QString gateReason(NetworkManager::ControlGate gate) {
  using Gate = NetworkManager::ControlGate;
  switch (gate) {
  case Gate::Countdown: return QStringLiteral("COUNTDOWN");
  case Gate::AwaitingStage: return QStringLiteral("STAGE_UNKNOWN");
  case Gate::Stale: return QStringLiteral("STAGE_STALE");
  case Gate::Open: return QStringLiteral("OPEN");
  }
  return QStringLiteral("STAGE_UNKNOWN");
}

void NetworkManager::refreshControlGate() {
  const auto gate = controlGate();
  if (gate == m_lastNotifiedGate)
    return;
  const auto previous = m_lastNotifiedGate;
  m_lastNotifiedGate = gate;
  if (gate != ControlGate::Open)
    discardKeyboardMouseState();
  QString message;
  switch (gate) {
  case ControlGate::Countdown: message = QStringLiteral("五秒倒计时，控制闭锁"); break;
  case ControlGate::AwaitingStage: message = QStringLiteral("等待比赛阶段，只读"); break;
  case ControlGate::Stale: message = QStringLiteral("比赛阶段已过期，只读"); break;
  case ControlGate::Open:
    message = previous == ControlGate::Countdown
                  ? QStringLiteral("五秒倒计时结束，解除阶段闭锁")
                  : QStringLiteral("比赛阶段有效，解除阶段只读");
    break;
  }
  qInfo().noquote() << "[Gate]" << message << gateReason(gate);
  emit controlGateChanged();
  emit keyboardMouseStateChanged();
}

bool NetworkManager::rejectControl(const QString &topic, const QString &reason) {
  qWarning().noquote() << QStringLiteral("[Gate] time=%1 topic=%2 控制消息已拒绝 reason=%3")
                              .arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs),
                                   topic, reason);
  emit controlRejected(topic, reason);
  return false;
}

bool NetworkManager::checkControlGate(const QString &topic) {
  const auto gate = controlGate();
  return gate == ControlGate::Open || rejectControl(topic, gateReason(gate));
}

int NetworkManager::controlWaitMs(const QString &topic) const {
  return m_rateLimiter.waitMs(topic, m_gameData && m_gameData->isMapCommander(),
                              ControlRateLimiter::Clock::now());
}

bool NetworkManager::checkControlRate(const QString &topic) {
  const int wait = controlWaitMs(topic);
  if (wait == 0)
    return true;
  emit controlRateLimited(topic, wait);
  return rejectControl(topic, QStringLiteral("RATE_LIMIT"));
}

bool NetworkManager::writeControlDatagram(const QString &topic, const QByteArray &data,
                                          const QHostAddress &address, quint16 port) {
  if (!checkControlGate(topic) || !checkControlRate(topic))
    return false;
  if (m_udpSocket->writeDatagram(data, address, port) != data.size())
    return rejectControl(topic, QStringLiteral("PUBLISH_FAILED"));
  m_rateLimiter.recordPublished(topic, ControlRateLimiter::Clock::now());
  emit dataSent(data);
  return true;
}

#ifdef RM_HAS_MQTT
bool NetworkManager::publishControl(const QString &topic, const QByteArray &payload) {
  // 所有控制上行只在这里调用 MQTT。先拒发，再限频，不排队、不补发。
  if (!checkControlGate(topic))
    return false;
  if (!isMqttConnected())
    return rejectControl(topic, QStringLiteral("DISCONNECTED"));
  if (!checkControlRate(topic))
    return false;
  const bool keyboard = topic == "KeyboardMouseControl";
  // 保持原 QoS，成功表示交给 MQTT 库。主线程不等待 PUBACK，避免阻塞其他输入。
  if (!m_mqttManager->publish(topic, payload, keyboard ? 0 : 1, 0))
    return rejectControl(topic, QStringLiteral("PUBLISH_FAILED"));
  m_rateLimiter.recordPublished(topic, ControlRateLimiter::Clock::now());
  return true;
}
#endif

bool NetworkManager::canSendKeyboardMouse() const {
  return m_keyboardMouseEnabled && m_keyboardMouseInputActive &&
         !keyboardMouseLocked() && keyboardMouseOnline();
}

void NetworkManager::discardKeyboardMouseState() {
  m_keyboardMouseReleaseTimer.stop();
  m_keyboardMouseNeedsRelease = false;
  // 保留上一次发布时间，快速切换也不能绕过限频。
}

void NetworkManager::setKeyboardMouseEnabled(bool enabled) {
  if (enabled == m_keyboardMouseEnabled)
    return;
  if (!enabled && m_keyboardMouseNeedsRelease && keyboardMouseOnline() &&
      !keyboardMouseLocked()) {
    // 关闭/退出后不再排队。若刚发过按下帧，等到允许释放的时刻再撤销权限。
    const int wait = keyboardMouseWaitMs();
    if (wait > 0)
      QThread::msleep(wait);
    releaseKeyboardMouse();
  }
  discardKeyboardMouseState();
  m_keyboardMouseEnabled = enabled;
  emit keyboardMouseStateChanged();
}

void NetworkManager::setKeyboardMouseInputActive(bool active) {
  if (m_keyboardMouseInputActive == active)
    return;
  m_keyboardMouseInputActive = active;
  if (!active)
    releaseKeyboardMouse();
  emit keyboardMouseStateChanged();
}

int NetworkManager::keyboardMouseWaitMs() const {
  return controlWaitMs(QStringLiteral("KeyboardMouseControl"));
}

void NetworkManager::releaseKeyboardMouse() {
  if (!m_keyboardMouseNeedsRelease)
    return;
  if (!m_keyboardMouseEnabled || keyboardMouseLocked() || !keyboardMouseOnline()) {
    discardKeyboardMouseState();
    return;
  }
  // 失焦时只允许补一帧全零，不缓存移动、按键等旧动作。
  const int wait = keyboardMouseWaitMs();
  if (wait > 0) {
    m_keyboardMouseReleaseTimer.start(wait);
    return;
  }
  publishKeyboardMouse(0, 0, 0, false, false, false, 0);
}

bool NetworkManager::sendKeyboardMouseControl(
    int mouseX, int mouseY, int mouseZ, bool leftButtonDown,
    bool rightButtonDown, bool midButtonDown, quint32 keyboardValue) {
  if (!checkControlGate(QStringLiteral("KeyboardMouseControl")))
    return false;
  if (!canSendKeyboardMouse() || m_keyboardMouseReleaseTimer.isActive())
    return false;
  if (keyboardMouseWaitMs() > 0) {
    if (!mouseX && !mouseY && !mouseZ && !leftButtonDown && !rightButtonDown &&
        !midButtonDown && !keyboardValue)
      releaseKeyboardMouse();
    return false;
  }
  return publishKeyboardMouse(mouseX, mouseY, mouseZ, leftButtonDown,
                              rightButtonDown, midButtonDown, keyboardValue);
}

bool NetworkManager::publishKeyboardMouse(
    int mouseX, int mouseY, int mouseZ, bool leftButtonDown,
    bool rightButtonDown, bool midButtonDown, quint32 keyboardValue) {
#ifdef RM_HAS_MQTT
  const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
  m_lastKeyboardMouseControlAttemptMs = nowMs;

  m_lastKeyboardMouseX = mouseX;
  m_lastKeyboardMouseY = mouseY;
  m_lastKeyboardMouseZ = mouseZ;
  m_lastKeyboardMouseLeftButtonDown = leftButtonDown;
  m_lastKeyboardMouseRightButtonDown = rightButtonDown;
  m_lastKeyboardMouseMidButtonDown = midButtonDown;
  m_lastKeyboardMouseKeyboardValue = keyboardValue;

  robomaster::KeyboardMouseControl message;
  message.set_mouse_x(mouseX);
  message.set_mouse_y(mouseY);
  message.set_mouse_z(mouseZ);
  message.set_left_button_down(leftButtonDown);
  message.set_right_button_down(rightButtonDown);
  message.set_mid_button_down(midButtonDown);
  message.set_keyboard_value(keyboardValue);

  std::string buffer;
  if (!message.SerializeToString(&buffer)) {
    ++m_totalKeyboardMouseControlDropped;
    m_lastKeyboardMouseControlPublishOk = false;
    qWarning() << "NetworkManager: Failed to serialize KeyboardMouseControl protobuf";
    return false;
  }
  const QByteArray payload(buffer.data(), static_cast<int>(buffer.size()));

  if (m_mqttManager && m_mqttManager->isConnected()) {
    // QoS 0、非保留消息，避免断线后重传旧动作。
    const bool published =
        publishControl(QStringLiteral("KeyboardMouseControl"), payload);
    if (published) {
      m_keyboardMouseReleaseTimer.stop();
      m_keyboardMouseNeedsRelease = leftButtonDown || rightButtonDown ||
                                    midButtonDown || keyboardValue != 0;
    }
    if (qEnvironmentVariableIsSet("RM_KEYBOARD_MOUSE_TRACE")) {
      qInfo() << "[keyboard-mouse-trace] stage=mqtt-publish"
              << "topic=KeyboardMouseControl"
              << "connected=true"
              << "published=" << published
              << "payloadBytes=" << payload.size()
              << "mouseX=" << mouseX << "mouseY=" << mouseY
              << "mouseZ=" << mouseZ
              << "left=" << leftButtonDown << "right=" << rightButtonDown
              << "middle=" << midButtonDown
              << "keyboardValue=" << Qt::hex << keyboardValue << Qt::dec;
    }
    m_lastKeyboardMouseControlPublishOk = published;
    if (published) {
      ++m_totalKeyboardMouseControlSent;
      m_lastKeyboardMouseControlSentMs = nowMs;
      emit dataSent(payload);
      return true;
    }
  }

  ++m_totalKeyboardMouseControlDropped;
  m_lastKeyboardMouseControlPublishOk = false;
  if (qEnvironmentVariableIsSet("RM_KEYBOARD_MOUSE_TRACE")) {
    qInfo() << "[keyboard-mouse-trace] stage=mqtt-drop"
            << "connected="
            << (m_mqttManager && m_mqttManager->isConnected())
            << "mouseX=" << mouseX << "mouseY=" << mouseY
            << "mouseZ=" << mouseZ
            << "keyboardValue=" << Qt::hex << keyboardValue << Qt::dec;
  }
  if (nowMs - m_lastKeyboardMouseControlDropLogMs > 1000) {
    m_lastKeyboardMouseControlDropLogMs = nowMs;
    qWarning() << "NetworkManager: MQTT not connected, dropping KeyboardMouseControl"
               << "keyboardValue=" << keyboardValue;
  }
  return false;
#else
  Q_UNUSED(mouseX);
  Q_UNUSED(mouseY);
  Q_UNUSED(mouseZ);
  Q_UNUSED(leftButtonDown);
  Q_UNUSED(rightButtonDown);
  Q_UNUSED(midButtonDown);
  Q_UNUSED(keyboardValue);
  qWarning() << "NetworkManager: MQTT not available in this build, dropping KeyboardMouseControl";
  return false;
#endif
}

bool NetworkManager::sendMapClickInfo(quint32 targetRobotId, float x, float y,
                                      int type, int ascii, int enemyId,
                                      bool sendAll) {
  const bool broadcast = sendAll || targetRobotId == 0;
  return sendMapClickCommand(broadcast ? QList<quint32>{} : QList<quint32>{targetRobotId},
                             x, y, type, ascii, enemyId, broadcast ? 1 : 0);
}

bool NetworkManager::sendMapClickCommand(const QList<quint32> &targets,
                                         float x, float y, int type, int ascii,
                                         int enemyId, int scope) {
  if (targets.size() > 7)
    return false;
  std::string ids(7, 0);
  for (int i = 0; i < targets.size(); ++i) {
    if (!MapClickProtocol::validId(targets[i]))
      return false;
    ids[i] = static_cast<char>(targets[i]);
  }
  robomaster::MapClickCmd cmd;
  cmd.set_is_send_all(scope);
  cmd.set_robot_id(ids);
  cmd.set_mode(enemyId != 0 ? 2 : 1);
  cmd.set_enemy_id(enemyId);
  cmd.set_ascii(ascii);
  cmd.set_type(type);
  cmd.set_map_x(x);
  cmd.set_map_y(y);
  if (!MapClickProtocol::valid(cmd))
    return false;
#ifdef RM_HAS_MQTT
  const QByteArray payload = serializeMessage(cmd);
  if (!payload.isEmpty() && publishControl(QStringLiteral("MapClickCmd"), payload)) {
    emit dataSent(payload);
    return true;
  }
#endif
  return false;
}

void NetworkManager::sendAssemblyCommand(int operation, int difficulty) {
#ifdef RM_HAS_MQTT
  const QString topic = QStringLiteral("AssemblyCommand");
  const QString operationName = assemblyOperationName(operation);

  robomaster::AssemblyCommand cmd;
  cmd.set_operation(operation);
  cmd.set_difficulty(difficulty);

  const QByteArray payload = serializeMessage(cmd);
  if (payload.isEmpty()) {
    qWarning() << "NetworkManager: Failed to serialize AssemblyCommand protobuf"
               << "topic=" << topic << "operation=" << operation
               << "operationName=" << operationName
               << "difficulty=" << difficulty;
    return;
  }

  if (publishControl(topic, payload)) {
    emit dataSent(payload);
    qInfo() << "NetworkManager: AssemblyCommand publish queued"
            << "topic=" << topic << "operation=" << operation
            << "operationName=" << operationName
            << "difficulty=" << difficulty << "bytes=" << payload.size();
    return;
  }

#else
  Q_UNUSED(operation);
  Q_UNUSED(difficulty);
  qWarning() << "NetworkManager: MQTT not available in this build, dropping AssemblyCommand";
#endif
}

void NetworkManager::sendRobotPerformanceSelection(uint32_t shooter, uint32_t chassis, uint32_t sentryControl) {
#ifdef RM_HAS_MQTT
  robomaster::RobotPerformanceSelectionCommand cmd;
  cmd.set_shooter(shooter);
  cmd.set_chassis(chassis);
  cmd.set_sentry_control(sentryControl);

  const QByteArray payload = serializeMessage(cmd);
  if (payload.isEmpty()) {
    qWarning() << "NetworkManager: Failed to serialize RobotPerformanceSelectionCommand protobuf";
    return;
  }

  if (publishControl(QStringLiteral("RobotPerformanceSelectionCommand"), payload)) {
    emit dataSent(payload);
    qDebug() << "[NetworkManager] RobotPerformanceSelectionCommand sent:" << shooter << chassis << sentryControl;
    return;
  }

#else
  Q_UNUSED(shooter);
  Q_UNUSED(chassis);
  Q_UNUSED(sentryControl);
  qWarning() << "NetworkManager: MQTT not available in this build, dropping RobotPerformanceSelectionCommand";
#endif
}

bool NetworkManager::sendRuneActivate(uint32_t activate) {
#ifdef RM_HAS_MQTT
  robomaster::RuneActivateCommand cmd;
  cmd.set_activate(activate);

  const QByteArray payload = serializeMessage(cmd);
  if (payload.isEmpty()) {
    qWarning() << "NetworkManager: Failed to serialize RuneActivateCommand protobuf";
    return false;
  }

  if (publishControl(QStringLiteral("RuneActivateCommand"), payload)) {
    emit dataSent(payload);
    qDebug() << "[NetworkManager] RuneActivateCommand sent:" << activate;
    return true;
  }

#else
  Q_UNUSED(activate);
  qWarning() << "NetworkManager: MQTT not available in this build, dropping RuneActivateCommand";
#endif
  return false;
}

/**
 * @brief 发送客户端状态信息
 * @details 旧版 UDP 接口。
 *          官方 V1.3.0 MQTT 模式下不再使用 ClientStatus。
 *
 * @param volume     音量级别 (0-100)
 * @param resolution 分辨率字符串，如 "1920x1080"
 * @param fullscreen 是否全屏
 * @param crosshair  是否启用准星
 * @param minimap    是否启用小地图
 */
void NetworkManager::sendClientStatus(uint32_t volume,
                                      const QString &resolution,
                                      bool fullscreen, bool crosshair,
                                      bool minimap) {
#ifdef RM_HAS_MQTT
  if (m_mqttManager) {
    qWarning() << "NetworkManager: ClientStatus is a legacy UDP-only message and"
                  " is not part of the official MQTT custom client protocol";
    return;
  }
#endif

  // 创建消息对象
  robomaster::RoboMasterMessage message;

  // 设置 client_status 字段
  auto *status = message.mutable_client_status();
  status->set_volume(volume);
  status->set_resolution(resolution.toStdString());
  status->set_fullscreen(fullscreen);
  status->set_crosshair_enabled(crosshair);
  status->set_minimap_enabled(minimap);

  // 发送到服务器
  QString serverIp = ConfigManager::instance().getServerIP();
  quint16 serverPort = ConfigManager::instance().getServerPort();
  sendData(message, QHostAddress(serverIp), serverPort);
}

// --- 数据接收与处理 ---

/**
 * @brief UDP 数据就绪处理槽
 * @details 当 QUdpSocket 发出 readyRead 信号时调用。
 *          循环读取所有挂起的数据报直到队列为空。
 *
 *          处理流程：
 *          1. 检查是否有待处理的数据报
 *          2. 读取数据报到 QByteArray
 *          3. 同时获取发送方地址和端口
 *          4. 调用 processData 处理数据
 *          5. 发送 dataReceived 信号
 *          6. 继续循环直到队列为空
 */
void NetworkManager::onReadyRead() {
  // 循环处理所有挂起的数据报
  while (m_udpSocket->hasPendingDatagrams()) {
    // 准备接收缓冲区
    QByteArray datagram;
    datagram.resize(m_udpSocket->pendingDatagramSize());

    // 发送方信息
    QHostAddress sender;
    quint16 senderPort;

    // 读取数据报
    m_udpSocket->readDatagram(datagram.data(), datagram.size(), &sender,
                              &senderPort);
    ++m_totalUdpPacketsReceived;

            // 采样日志：记录接收时间戳与数据大小，便于链路延时分析
            qInfo() << "[RespawnDebug] NetworkManager: onReadyRead ts="
              << QDateTime::currentMSecsSinceEpoch() << "size=" << datagram.size();

    // 处理接收到的数据
    processData(datagram);

    // 发送信号通知外部
    emit dataReceived(datagram);
  }
}

/**
 * @brief 处理接收到的数据
 * @details 使用 Protocol 类解析数据包，并将解析后的消息
 *          传递给 GameData 进行状态更新。
 *
 *          处理流程：
 *          1. 创建 RoboMasterMessage 对象
 *          2. 调用 Protocol::parsePacket 解析数据
 *          3. 如果解析成功且 m_gameData 有效，调用其更新方法
 *          4. 解析失败则静默丢弃（不输出日志避免刷屏）
 *
 * @param data 原始字节数据
 *
 * @note 解析失败的数据包不会触发任何操作，这是正常现象
 *       （可能是其他应用的数据或损坏的数据包）
 */
void NetworkManager::processData(const QByteArray &data) {
  // 创建消息容器
  robomaster::RoboMasterMessage message;

  // 尝试解析数据包
  if (Protocol::parsePacket(data, message)) {
    // 解析成功，将数据传递给 GameData 处理
    if (m_gameData) {
            // 解析到有效消息时记录时间戳和 payload 类型，用于端到端延时对比
            qInfo() << "[RespawnDebug] NetworkManager: parsePacket OK ts=" << QDateTime::currentMSecsSinceEpoch()
              << "payload_case=" << static_cast<int>(message.payload_case());
#ifdef RM_HAS_MQTT
      if (message.has_game_info()) {
        auto *gameInfo = message.mutable_game_info();
        const auto &state = m_gameData->getGameState();
        // 仅已确认的 MQTT 字段优先，其余字段继续使用 UDP 数据。
        if (state.lastMqttStage.has_value()) {
          gameInfo->set_stage(static_cast<robomaster::GameStage>(*state.lastMqttStage));
        }
        if (state.lastMqttCountdownSec.has_value()) {
          gameInfo->set_time_remaining(*state.lastMqttCountdownSec);
        }
        if (state.lastMqttPaused.has_value()) {
          gameInfo->set_is_paused(*state.lastMqttPaused);
        }
      }
#endif
      m_gameData->processProtocolData(message);
    }
  } else {
    // 解析失败时静默丢弃。
  }
}

// ============================================================================
// MQTT 相关实现
// ============================================================================

#ifdef RM_HAS_MQTT

void NetworkManager::startMqtt(const QString &brokerUri,
                               const QString &clientId) {
  // 创建 MQTT 管理器
  if (!m_mqttManager) {
    m_mqttManager = new MqttManager(this);

    // 连接信号
    connect(m_mqttManager, &MqttManager::messageObserved, this,
            &NetworkManager::mqttMessageObserved);
    connect(m_mqttManager, &MqttManager::messageReceived, this,
            &NetworkManager::processMqttMessage);
    connect(
        m_mqttManager, &MqttManager::connectionStateChanged, this,
        [this](bool connected) {
          if (connected) {
            // 启动 MQTT 消息日志会话
            MqttLogger::instance()->startSession();
          } else {
            discardKeyboardMouseState();
            if (m_gameData)
              m_gameData->invalidateMqttStage();
            MqttLogger::instance()->stopSession();
          }
          emit keyboardMouseStateChanged();
        });
    connect(m_mqttManager, &MqttManager::errorOccurred, this,
            &NetworkManager::errorOccurred);
    // 转发异步连接结果
    connect(m_mqttManager, &MqttManager::connectCompleted, this,
            [this](bool success, const QString &error) {
              emit mqttConnectCompleted(success, error);
            });
  }

  // 异步连接到 Broker（非阻塞，结果通过 mqttConnectCompleted 信号通知）
  m_mqttManager->connectToBrokerAsync(brokerUri, clientId, mqttTopics());
}

void NetworkManager::stopMqtt() {
  if (m_mqttManager) {
    m_mqttManager->disconnect();
  }
}

bool NetworkManager::isMqttConnected() const {
  return m_mqttManager && m_mqttManager->isConnected();
}

QStringList NetworkManager::mqttTopics() {
  return {
      "GameStatus",             // 比赛全局状态
      "GlobalUnitStatus",       // 全局单位状态
      "GlobalLogisticsStatus",  // 全局后勤信息
      "GlobalSpecialMechanism", // 全局特殊机制
      "Event",                  // 事件通知
      "RobotInjuryStat",        // 伤害统计
      "RobotRespawnStatus",     // 复活状态
      "MapClickInfo",           // 地图指令下行
      "RobotStaticStatus",      // 机器人静态状态
      "RobotDynamicStatus",     // 机器人实时数据
      "RobotModuleStatus",      // 机器人模块状态
      "RobotPosition",          // 机器人位置
      "Buff",                   // Buff 信息
      "PenaltyInfo",            // 判罚信息同步
      "RobotPathPlanInfo",      // 哨兵轨迹规划信息
      "RadarInfoToClient",      // 雷达发送机器人位置信息
      "CustomByteBlock",        // 机器人自定义上传数据流
      "TechCoreMotionStateSync", // 科技核心运动状态同步
      "RobotPerformanceSelectionSync", // 性能体系状态同步
      "CustomRobotData",         // 自定义机器人数据
      "RuneStatusSync",         // 能量机关状态同步
      "SentryStatusSync",       // 哨兵姿态与弱化状态
      "DartSelectTargetStatusSync", // 飞镖目标选择状态同步
      "SentryCtrlResult",       // 哨兵控制结果
  };
}

void NetworkManager::processMqttMessage(const QString &topic,
                                        const QByteArray &payload) {
  if (!m_gameData)
    return;

  const bool detailedVideoTrace =
      !isHighRateVideoMessage(topic, payload) || verboseVideoLogEnabled();
  if (detailedVideoTrace) {
    qDebug() << "NetworkManager: Processing MQTT message from topic:" << topic;
    emit dataReceived(QStringLiteral("MQTT RX topic=%1 bytes=%2")
                          .arg(topic)
                          .arg(payload.size())
                          .toUtf8());
  }
  dumpMqttEvent(QStringLiteral("received"), topic, payload, m_gameData);

  // 根据 Topic 解析对应的 Protobuf 消息
  if (topic == "GameStatus") {
    robomaster::GameStatus msg;
    if (!msg.ParseFromArray(payload.constData(), payload.size())) {
      return;
    }

    QJsonObject fields;
    if (msg.has_current_stage()) {
      fields.insert(QStringLiteral("current_stage"), static_cast<qint64>(msg.current_stage()));
    }
    if (msg.has_stage_countdown_sec()) {
      fields.insert(QStringLiteral("stage_countdown_sec"), msg.stage_countdown_sec());
    }
    if (msg.has_stage_elapsed_sec()) {
      fields.insert(QStringLiteral("stage_elapsed_sec"), msg.stage_elapsed_sec());
    }
    if (msg.has_is_paused()) {
      fields.insert(QStringLiteral("is_paused"), msg.is_paused());
    }
    dumpMqttEvent(QStringLiteral("parsed"), topic, payload, m_gameData,
                  QStringLiteral("GameStatus"), fields);
    m_gameData->updateGameStatus(msg);
  } else if (topic == "GlobalUnitStatus") {
      robomaster::GlobalUnitStatus msg;
      if (msg.ParseFromArray(payload.data(), payload.size())) {
        dumpMqttEvent(
            QStringLiteral("parsed"), topic, payload, m_gameData,
            QStringLiteral("GlobalUnitStatus robot_health=%1 robot_bullets=%2")
                .arg(QString::fromUtf8(
                    QJsonDocument(repeatedFieldToJsonArray(msg.robot_health()))
                        .toJson(QJsonDocument::Compact)))
                .arg(QString::fromUtf8(
                    QJsonDocument(repeatedFieldToJsonArray(msg.robot_bullets()))
                        .toJson(QJsonDocument::Compact))),
            QJsonObject{{QStringLiteral("robot_health"),
                         repeatedFieldToJsonArray(msg.robot_health())},
                        {QStringLiteral("robot_bullets"),
                         repeatedFieldToJsonArray(msg.robot_bullets())},
                        {QStringLiteral("robot_health_size"),
                         msg.robot_health_size()},
                        {QStringLiteral("robot_bullets_size"),
                         msg.robot_bullets_size()},
                        {QStringLiteral("base_health"),
                         static_cast<int>(msg.base_health())},
                        {QStringLiteral("enemy_base_health"),
                         static_cast<int>(msg.enemy_base_health())},
                        {QStringLiteral("outpost_R_health"),
                         static_cast<int>(msg.outpost_r_health())},
                        {QStringLiteral("outpost_B_health"),
                         static_cast<int>(msg.outpost_b_health())},
                        {QStringLiteral("base_status"),
                         static_cast<int>(msg.base_status())},
                        {QStringLiteral("enemy_base_status"),
                         static_cast<int>(msg.enemy_base_status())},
                        {QStringLiteral("outpost_R_status"),
                         static_cast<int>(msg.outpost_r_status())},
                        {QStringLiteral("outpost_B_status"),
                         static_cast<int>(msg.outpost_b_status())},
                        {QStringLiteral("base_shield"),
                         static_cast<int>(msg.base_shield())},
                        {QStringLiteral("enemy_base_shield"),
                         static_cast<int>(msg.enemy_base_shield())},
                        {QStringLiteral("total_damage_ally"),
                         static_cast<int>(msg.total_damage_ally())},
                        {QStringLiteral("total_damage_enemy"),
                         static_cast<int>(msg.total_damage_enemy())}});
        // 详细明文日志：打印所有字段
        QStringList rHp, rBul;
        for (int i = 0; i < msg.robot_health_size(); ++i) rHp << QString::number(msg.robot_health(i));
        for (int i = 0; i < msg.robot_bullets_size(); ++i) rBul << QString::number(msg.robot_bullets(i));
        qInfo().noquote()
            << QStringLiteral("[GlobalUnitStatus] base_hp=%1 base_status=%2 base_shield=%3 "
                              "outpost_R_hp=%4 outpost_R_status=%5 "
                              "enemy_base_hp=%6 enemy_base_status=%7 enemy_base_shield=%8 "
                              "outpost_B_hp=%9 outpost_B_status=%10 "
                              "robot_hp=[%11] robot_bullets=[%12] "
                              "dmg_ally=%13 dmg_enemy=%14")
                   .arg(msg.base_health()).arg(msg.base_status())
                   .arg(msg.base_shield()).arg(msg.outpost_r_health())
                   .arg(msg.outpost_r_status()).arg(msg.enemy_base_health())
                   .arg(msg.enemy_base_status()).arg(msg.enemy_base_shield())
                   .arg(msg.outpost_b_health()).arg(msg.outpost_b_status())
                   .arg(rHp.join(QStringLiteral(",")))
                   .arg(rBul.join(QStringLiteral(",")))
                   .arg(msg.total_damage_ally()).arg(msg.total_damage_enemy());
        // 统一交给 GameData 的状态入口处理。
        m_gameData->updateGlobalUnitStatus(msg);
      }
  } else if (topic == "GlobalLogisticsStatus") {
    robomaster::GlobalLogisticsStatus msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("GlobalLogisticsStatus remaining=%1 tech=%2 encryption=%3")
              .arg(msg.remaining_economy())
              .arg(msg.tech_level())
              .arg(msg.encryption_level()),
          QJsonObject{{QStringLiteral("remaining_economy"),
                       static_cast<int>(msg.remaining_economy())},
                      {QStringLiteral("tech_level"),
                       static_cast<int>(msg.tech_level())},
                      {QStringLiteral("encryption_level"),
                       static_cast<int>(msg.encryption_level())}});
      m_gameData->updateGlobalLogisticsStatus(msg);
    }
  } else if (topic == "GlobalSpecialMechanism") {
    robomaster::GlobalSpecialMechanism msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      m_gameData->updateGlobalSpecialMechanism(msg);
    }
  } else if (topic == "RobotInjuryStat") {
    robomaster::RobotInjuryStat msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RobotInjuryStat killer_id=%1 total_damage=%2")
              .arg(msg.killer_id())
              .arg(msg.total_damage()),
          QJsonObject{{QStringLiteral("killer_id"),
                       static_cast<int>(msg.killer_id())},
                      {QStringLiteral("total_damage"),
                       static_cast<int>(msg.total_damage())}});
      m_gameData->updateRobotInjury(msg);
    }
  } else if (topic == "RobotPerformanceSelectionSync") {
    robomaster::RobotPerformanceSelectionSync msg;
    if (msg.ParseFromArray(payload.constData(), payload.size()))
      m_gameData->updatePerformanceSelection(msg);
    else
      qWarning() << "Invalid RobotPerformanceSelectionSync payload";
  } else if (topic == "MapClickInfo") {
    robomaster::MapClickInfo msg;
    if (!msg.ParseFromArray(payload.constData(), payload.size()) ||
        !m_gameData->updateMapClick(msg))
      qWarning() << "Ignored invalid or unlocatable MapClickInfo";
  } else if (topic == "RobotStaticStatus") {
    robomaster::RobotStaticStatus msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RobotStaticStatus robot_id=%1 connection=%2 field=%3 alive=%4")
              .arg(msg.robot_id())
              .arg(msg.connection_state())
              .arg(msg.field_state())
              .arg(msg.alive_state()),
          QJsonObject{{QStringLiteral("robot_id"),
                       static_cast<int>(msg.robot_id())},
                      {QStringLiteral("robot_type"),
                       static_cast<int>(msg.robot_type())},
                      {QStringLiteral("connection_state"),
                       static_cast<int>(msg.connection_state())},
                      {QStringLiteral("field_state"),
                       static_cast<int>(msg.field_state())},
                      {QStringLiteral("alive_state"),
                       static_cast<int>(msg.alive_state())},
                      {QStringLiteral("level"),
                       static_cast<int>(msg.level())}});
      qInfo().noquote()
          << QStringLiteral("[RobotStaticStatus] robot_id=%1 type=%2 "
                            "conn=%3 field=%4 alive=%5 "
                            "perf_shooter=%6 perf_chassis=%7 "
                            "level=%8 max_hp=%9 max_heat=%10 cool_rate=%11 "
                            "max_power=%12 max_buf_energy=%13 max_chassis_energy=%14")
                 .arg(msg.robot_id()).arg(msg.robot_type())
                 .arg(msg.connection_state()).arg(msg.field_state())
                 .arg(msg.alive_state()).arg(msg.performance_system_shooter())
                 .arg(msg.performance_system_chassis()).arg(msg.level())
                 .arg(msg.max_health()).arg(msg.max_heat())
                 .arg(msg.heat_cooldown_rate()).arg(msg.max_power())
                 .arg(msg.max_buffer_energy()).arg(msg.max_chassis_energy());
      m_gameData->updateRobotStaticStatus(msg);
    }
  } else if (topic == "RobotDynamicStatus") {
    robomaster::RobotDynamicStatus msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RobotDynamicStatus has_no_robot_id current_health=%1 remaining_ammo=%2")
              .arg(msg.current_health())
              .arg(msg.remaining_ammo()),
          QJsonObject{{QStringLiteral("protocol_has_robot_id"), false},
                      {QStringLiteral("current_health"),
                       static_cast<int>(msg.current_health())},
                      {QStringLiteral("current_heat"), msg.current_heat()},
                      {QStringLiteral("remaining_ammo"),
                       static_cast<int>(msg.remaining_ammo())},
                      {QStringLiteral("can_remote_heal"),
                       msg.can_remote_heal()},
                      {QStringLiteral("can_remote_ammo"),
                       msg.can_remote_ammo()}});
      qInfo().noquote()
          << QStringLiteral("[RobotDynamicStatus] hp=%1 heat=%2 fire_rate=%3 "
                            "buf_energy=%4 exp=%5 exp_up=%6 fired=%7 ammo=%8 "
                            "out_of_combat=%9 combat_countdown=%10 "
                            "remote_heal=%11 remote_ammo=%12")
                 .arg(msg.current_health()).arg(msg.current_heat())
                 .arg(msg.last_projectile_fire_rate())
                 .arg(msg.current_buffer_energy())
                 .arg(msg.current_experience()).arg(msg.experience_for_upgrade())
                 .arg(msg.total_projectiles_fired()).arg(msg.remaining_ammo())
                 .arg(msg.is_out_of_combat())
                 .arg(msg.out_of_combat_countdown())
                 .arg(msg.can_remote_heal()).arg(msg.can_remote_ammo());
      m_gameData->updateRobotDynamicStatus(msg);
    }
  } else if (topic == "RobotPosition") {
    robomaster::RobotPosition msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RobotPosition robot_id=%1 x=%2 y=%3 yaw=%4")
              .arg(msg.robot_id())
              .arg(msg.x(), 0, 'f', 2)
              .arg(msg.y(), 0, 'f', 2)
              .arg(msg.yaw(), 0, 'f', 2),
          QJsonObject{{QStringLiteral("robot_id"),
                       static_cast<int>(msg.robot_id())},
                      {QStringLiteral("x"), msg.x()},
                      {QStringLiteral("y"), msg.y()},
                      {QStringLiteral("z"), msg.z()},
                      {QStringLiteral("yaw"), msg.yaw()}});
      m_gameData->updateRobotPosition(msg);
    }
  } else if (topic == "Event") {
    robomaster::Event msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("Event event_id=%1 param=%2")
              .arg(msg.event_id())
              .arg(QString::fromStdString(msg.param())),
          QJsonObject{{QStringLiteral("event_id"),
                       static_cast<int>(msg.event_id())},
                      {QStringLiteral("param"),
                       QString::fromStdString(msg.param())}});
      robomaster::RoboMasterMessage wrapper;
      *wrapper.mutable_event() = msg;
      m_gameData->processProtocolData(wrapper);
    }
  } else if (topic == "Buff") {
    robomaster::Buff msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("Buff robot_id=%1 buff_type=%2 buff_level=%3")
              .arg(msg.robot_id())
              .arg(msg.buff_type())
              .arg(msg.buff_level()),
          QJsonObject{{QStringLiteral("robot_id"),
                       static_cast<int>(msg.robot_id())},
                      {QStringLiteral("buff_type"),
                       static_cast<int>(msg.buff_type())},
                      {QStringLiteral("buff_level"),
                       static_cast<int>(msg.buff_level())}});
      m_gameData->updateBuff(msg);
    }
  } else if (topic == "RobotModuleStatus") {
    robomaster::RobotModuleStatus msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RobotModuleStatus main_controller=%1 video=%2")
              .arg(msg.main_controller())
              .arg(msg.video_transmission()),
          QJsonObject{{QStringLiteral("main_controller"),
                       static_cast<int>(msg.main_controller())},
                      {QStringLiteral("video_transmission"),
                       static_cast<int>(msg.video_transmission())},
                      {QStringLiteral("rfid"), static_cast<int>(msg.rfid())},
                      {QStringLiteral("uwb"), static_cast<int>(msg.uwb())}});
      m_gameData->updateRobotModuleStatus(msg);
    }
  } else if (topic == "RuneStatusSync") {
    robomaster::RuneStatusSync msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RuneStatusSync status=%1 arms=%2")
              .arg(msg.rune_status())
              .arg(msg.activated_arms()),
          QJsonObject{{QStringLiteral("rune_status"),
                       static_cast<int>(msg.rune_status())},
                      {QStringLiteral("activated_arms"),
                       static_cast<int>(msg.activated_arms())},
                      {QStringLiteral("average_rings"), msg.average_rings()}});
      m_gameData->updateRuneStatusSync(msg);
    }
  } else if (topic == "DartSelectTargetStatusSync") {
    robomaster::DartSelectTargetStatusSync msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("DartSelectTargetStatusSync target_id=%1 open=%2")
              .arg(msg.target_id())
              .arg(msg.open()),
          QJsonObject{{QStringLiteral("target_id"),
                       static_cast<int>(msg.target_id())},
                      {QStringLiteral("open"), static_cast<int>(msg.open())}});
      qInfo() << "[DartDebug] NetworkManager: RX DartSelectTargetStatusSync"
              << "targetId=" << msg.target_id()
              << "open=" << msg.open()
              << "bytes=" << payload.size();
      m_gameData->updateSiloStatusFromSync(static_cast<int>(msg.target_id()),
                                           static_cast<int>(msg.open()));
    } else {
      qWarning() << "[DartDebug] NetworkManager: Failed to parse DartSelectTargetStatusSync"
                 << "bytes=" << payload.size();
    }
  } else if (topic == "RadarInfoToClient") {
    robomaster::RadarInfoToClient msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RadarInfoToClient robot_info_size=%1")
              .arg(msg.robot_info_size()),
          QJsonObject{{QStringLiteral("robot_info_size"),
                       msg.robot_info_size()}});
      m_gameData->updateRadarInfo(msg);
    }
  } else if (topic == "TechCoreMotionStateSync") {
    robomaster::TechCoreMotionStateSync msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("TechCoreMotionStateSync max=%1 basic=%2 putin=%3 move=%4 rotate=%5 enemy=%6 remain_all=%7 remain_step=%8")
              .arg(msg.maximum_difficulty_level())
              .arg(msg.basic_state())
              .arg(msg.putin_state())
              .arg(msg.move_state())
              .arg(msg.rotate_state())
              .arg(msg.enemy_core_status())
              .arg(msg.remain_time_all())
              .arg(msg.remain_time_step()),
          QJsonObject{
              {QStringLiteral("maximum_difficulty_level"),
               static_cast<int>(msg.maximum_difficulty_level())},
              {QStringLiteral("basic_state"), static_cast<int>(msg.basic_state())},
              {QStringLiteral("putin_state"), static_cast<int>(msg.putin_state())},
              {QStringLiteral("move_state"), static_cast<int>(msg.move_state())},
              {QStringLiteral("rotate_state"), static_cast<int>(msg.rotate_state())},
              {QStringLiteral("enemy_core_status"),
               static_cast<int>(msg.enemy_core_status())},
              {QStringLiteral("remain_time_all"),
               static_cast<int>(msg.remain_time_all())},
              {QStringLiteral("remain_time_step"),
               static_cast<int>(msg.remain_time_step())}});
      emit dataReceived(QStringLiteral("MQTT TechCoreMotionStateSync max=%1 basic=%2 putin=%3 move=%4 rotate=%5 enemy=%6 remain_all=%7 remain_step=%8")
                            .arg(msg.maximum_difficulty_level())
                            .arg(msg.basic_state())
                            .arg(msg.putin_state())
                            .arg(msg.move_state())
                            .arg(msg.rotate_state())
                            .arg(msg.enemy_core_status())
                            .arg(msg.remain_time_all())
                            .arg(msg.remain_time_step())
                            .toUtf8());
      m_gameData->updateTechCoreMotionStateSync(msg);
    }
  } else if (topic == "CustomByteBlock") {
    robomaster::CustomByteBlock msg;
    if (!msg.ParseFromArray(payload.constData(), payload.size())) {
      dumpMqttEvent(QStringLiteral("parse_failed"), topic, payload, m_gameData,
                    QStringLiteral("CustomByteBlock payload is not valid protobuf"));
      qWarning() << "CustomByteBlock: invalid protobuf";
      return;
    }
    const auto &bytes = msg.data();
    if (!msg.has_data() || bytes.empty()) {
      qWarning() << "CustomByteBlock: missing or empty data";
      return;
    }

    // 仅兼容原图传的双层封装，剥头后直接送视频，禁止借此放宽队内包上限。
    if (bytes.size() == kCustomByteBlockMaxBytes + kLegacyVideoPrefixBytes &&
        bytes.compare(0, kLegacyVideoPrefixBytes, "\x0a\xac\x02") == 0) {
      emit customVideoPayloadReceived(
          QByteArray(bytes.data() + kLegacyVideoPrefixBytes, kCustomByteBlockMaxBytes));
      return;
    }
    if (bytes.size() > kCustomByteBlockMaxBytes) {
      qWarning() << "CustomByteBlock: oversized data" << bytes.size();
      return;
    }

    const QByteArray data(bytes.data(), static_cast<int>(bytes.size()));
    if (detailedVideoTrace) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("CustomByteBlock wrapper_bytes=%1 data_bytes=%2")
              .arg(payload.size()).arg(data.size()),
          QJsonObject{{QStringLiteral("wrapper_parsed"), true},
                      {QStringLiteral("data_bytes"), data.size()}});
    }
    routeCustomByteBlock(data);
    return;
  } else if (topic == "RobotPathPlanInfo") {
    robomaster::RobotPathPlanInfo msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RobotPathPlanInfo sender_id=%1 intention=%2")
              .arg(msg.sender_id())
              .arg(msg.intention()),
          QJsonObject{{QStringLiteral("sender_id"),
                       static_cast<int>(msg.sender_id())},
                      {QStringLiteral("intention"),
                       static_cast<int>(msg.intention())}});
      m_gameData->updateSentryPath(msg);
    }
  } else if (topic == "PenaltyInfo") {
    robomaster::PenaltyInfo msg;
    if (msg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("PenaltyInfo type=%1 effect_sec=%2 total_penalty_num=%3")
              .arg(msg.penalty_type())
              .arg(msg.penalty_effect_sec())
              .arg(msg.total_penalty_num()),
          QJsonObject{{QStringLiteral("penalty_type"),
                       static_cast<int>(msg.penalty_type())},
                      {QStringLiteral("penalty_effect_sec"),
                       static_cast<int>(msg.penalty_effect_sec())},
                      {QStringLiteral("total_penalty_num"),
                       static_cast<int>(msg.total_penalty_num())}});
      const QByteArray debugLog =
          QStringLiteral("MQTT RX PenaltyInfo penaltyType=%1 "
                         "effectSec=%2 totalPenaltyNum=%3 currentRobotId=%4")
              .arg(msg.penalty_type())
              .arg(msg.penalty_effect_sec())
              .arg(msg.total_penalty_num())
              .arg(m_gameData ? m_gameData->getMyRobotId() : 0)
              .toUtf8();
      qInfo() << "NetworkManager:" << debugLog;
      emit dataReceived(debugLog);
      m_gameData->updatePenalty(msg);
    }
  }

  // 其他 Topic 可以后续添加处理逻辑

  // 处理 RobotRespawnStatus（单一 topic）
  if (topic.startsWith("RobotRespawnStatus")) {
    qDebug() << "NetworkManager: RobotRespawnStatus payload size" << payload.size() << "topic" << topic;

    robomaster::RobotRespawnStatus respMsg;
    if (respMsg.ParseFromArray(payload.data(), payload.size())) {
      dumpMqttEvent(
          QStringLiteral("parsed"), topic, payload, m_gameData,
          QStringLiteral("RobotRespawnStatus pending=%1 current=%2 total=%3")
              .arg(respMsg.is_pending_respawn())
              .arg(respMsg.current_respawn_progress())
              .arg(respMsg.total_respawn_progress()),
          QJsonObject{{QStringLiteral("is_pending_respawn"),
                       respMsg.is_pending_respawn()},
                      {QStringLiteral("current_respawn_progress"),
                       static_cast<int>(respMsg.current_respawn_progress())},
                      {QStringLiteral("total_respawn_progress"),
                       static_cast<int>(respMsg.total_respawn_progress())}});
      qDebug() << "NetworkManager: RobotRespawnStatus parsed as protobuf";
      QVariantMap map;
      // 始终传递 is_pending_respawn（用于显示/隐藏复活读条）
      map["is_pending_respawn"] = respMsg.is_pending_respawn();

      // 仅在 protobuf 中包含非零进度或处于 pending 状态时才传递进度字段，避免将缺省 0 值当作有效更新覆盖本地进度
      // 否则让 GameData::processRobotRespawnStatusMap 使用上次缓存的值
      if (respMsg.total_respawn_progress() > 0 || respMsg.is_pending_respawn()) {
        map["total_respawn_progress"] = static_cast<uint32_t>(respMsg.total_respawn_progress());
      }
      if (respMsg.current_respawn_progress() > 0 || respMsg.is_pending_respawn()) {
        map["current_respawn_progress"] = static_cast<uint32_t>(respMsg.current_respawn_progress());
      }

      // 布尔/费用字段始终透传，确保客户端状态严格跟随上游消息。
      map["can_free_respawn"] = respMsg.can_free_respawn();
      map["gold_cost_for_respawn"] = static_cast<uint32_t>(respMsg.gold_cost_for_respawn());
      map["can_pay_for_respawn"] = respMsg.can_pay_for_respawn();

      // robot_id 优先使用本地已知 myRobotId（避免 protobuf 默认 0 覆盖）
      int myRobotId = m_gameData ? m_gameData->getMyRobotId() : 0;
      if (myRobotId > 0) map["robot_id"] = QString::number(myRobotId);
      m_gameData->processRobotRespawnStatusMap(map);
    } else {
        dumpMqttEvent(
            QStringLiteral("parse_failed"), topic, payload, m_gameData,
            QStringLiteral("RobotRespawnStatus parse failed"));
        qWarning() << "NetworkManager: Failed to parse RobotRespawnStatus as protobuf";
    }
  }

  dumpMqttEvent(QStringLiteral("completed"), topic, payload, m_gameData,
                QStringLiteral("Topic processing finished"));
}

// ==================== 自定义 UI 数据解析 (CustomByteBlock) ====================

void NetworkManager::setCustomBlockClassifier(CustomBlockClassifier classifier) {
  m_customBlockClassifier = std::move(classifier);
}

void NetworkManager::routeCustomByteBlock(const QByteArray &data) {
  // 50 Hz 是下发频率。逐包分发，不因网络抖动丢弃间隔不足 20 ms 的包。
  if (m_customBlockClassifier) {
    switch (m_customBlockClassifier(data)) {
    case CustomBlockRoute::Team:
      emit customByteBlockReceived(data);
      return;
    case CustomBlockRoute::Video:
      emit customVideoPayloadReceived(data);
      return;
    case CustomBlockRoute::LegacyStatus:
      parseCustomByteBlock(data);
      return;
    case CustomBlockRoute::Reject:
      return;
    }
  }

  // 未约定队内格式时，保留旧版行为。H.264 任意分片不保证带起始码。
  emit customVideoPayloadReceived(data);
  if (data.size() >= static_cast<int>(sizeof(RobotCustomStatus)) &&
      data.size() <= 100) {
    parseCustomByteBlock(data);
  }
}

void NetworkManager::parseCustomByteBlock(const QByteArray &data) {
    if (data.size() < sizeof(RobotCustomStatus)) {
        qWarning() << "NetworkManager: CustomByteBlock data too small:" << data.size()
                   << "expected at least" << sizeof(RobotCustomStatus);
        return;
    }

    RobotCustomStatus status;
    // 使用 memcpy 拷贝到本地结构以避免对齐/别名问题
    std::memcpy(&status, data.constData(), sizeof(RobotCustomStatus));

    if (!m_gameData) {
        return;
    }

    // 获取当前机器人ID
    quint8 robotId = m_gameData->getMyRobotId();
    if (robotId == 0 && !m_gameData->getAllRobots().isEmpty()) {
        robotId = m_gameData->getAllRobots().first().robotId;
    }
    if (robotId == 0) {
        return;
    }

    RobotData& robot = m_gameData->getRobotDataRef(robotId);

    // 解析摩擦轮/拨弹轮状态
    robot.fricEnabled = status.friction_status.bits.fric_enabled;
    robot.rammerEnabled = status.friction_status.bits.rammer_enabled;

    // 解析底盘状态
    robot.chassisMode = status.chassis_status.bits.chassis_mode;
    robot.spinMode = status.chassis_status.bits.spin_mode;
    robot.followMode = status.chassis_status.bits.follow_mode;
    robot.chassisProtect = status.chassis_status.bits.chassis_protect;
    robot.chassisWarning = status.chassis_status.bits.chassis_warning;

    // 解析超级电容 (0.1% 精度)
    if (status.super_cap_max > 0) {
      robot.superCapEnergyPercent =
        (status.super_cap_energy * 100.0f) / status.super_cap_max;
    } else {
        robot.superCapEnergyPercent = 0.0f;
    }

    // 解析云台底盘角度 (0.1度精度)
    robot.gimbalChassisAngle = status.gimbal_chassis_angle / 10.0f;

    // 解析目标数据
    robot.targetDistance = status.target_distance_dm;
    robot.ballisticCompensation = status.ballistic_compensation;

    // 发射信号通知 UI 更新
    emit m_gameData->robotCustomDataUpdated(robotId);

    qDebug() << "NetworkManager: Parsed custom data for robot" << robotId
             << "fric=" << robot.fricEnabled
             << "cap=" << robot.superCapEnergyPercent << "%"
             << "angle=" << robot.gimbalChassisAngle;
}

#endif // RM_HAS_MQTT

} // namespace RM
