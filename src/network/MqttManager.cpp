// SPDX-License-Identifier: MIT
/**
 * @file MqttManager.cpp
 * @brief MQTT 客户端管理器实现
 * @details 封装 Eclipse Paho MQTT C 客户端，实现与裁判系统服务器的 MQTT 通信。
 * @author Clear
 * @date 2026-02-08
 * @copyright Copyright (c) 2026 Fudan University EGA Team (复旦大学星云 EGA 机器人战队).
 */

#include "MqttManager.h"
#include "MqttLogger.h"
#include <QCryptographicHash>
#include <QDebug>
#include <QDateTime>
#include <QMetaObject>
#include <QTcpSocket>
#include <QNetworkProxy>
#include <QThreadPool>
#include <QUrl>

namespace {

bool verboseVideoLogEnabled() {
  static const bool enabled = qEnvironmentVariableIsSet("RM_VERBOSE_VIDEO_LOG");
  return enabled;
}

bool isHighRateVideoMessage(const QString &topic, const QByteArray &payload) {
  return topic == QLatin1String("CustomByteBlock") && payload.size() > 100;
}

} // namespace

// ============================================================================
// 构造函数 / 析构函数
// ============================================================================

#ifdef RM_HAS_MQTT
// 工作线程在连接或等待 SUBACK 时保留句柄。切换身份不会销毁正在使用的句柄。
struct MqttManager::Session {
  MqttManager *owner;
  quint64 generation;
  std::atomic_bool cancelled{false};
  MQTTClient handle = nullptr;

  Session(MqttManager *owner, quint64 generation)
      : owner(owner), generation(generation) {}

  ~Session() {
    if (handle) {
      if (MQTTClient_isConnected(handle))
        MQTTClient_disconnect(handle, 100);
      MQTTClient_destroy(&handle);
    }
  }
};

namespace {
// Windows 对关闭端口的 TCP 连接可能等待数秒。只在后台做有界探测。
bool brokerPortReady(const QUrl &url) {
  if (url.scheme() != QStringLiteral("tcp") || url.port() <= 0)
    return true;
  QTcpSocket probe;
  probe.setProxy(QNetworkProxy::NoProxy);
  probe.connectToHost(url.host(), static_cast<quint16>(url.port()));
  return probe.waitForConnected(180);
}

int subscribeAll(MQTTClient handle, const QStringList &topics) {
  if (topics.isEmpty())
    return MQTTCLIENT_SUCCESS;

  // Paho 在返回时把每个主题的 SUBACK 授权结果写回 qos 数组。
  QList<QByteArray> names;
  QList<char *> pointers;
  QList<int> qos(topics.size(), 1);
  names.reserve(topics.size());
  for (const auto &topic : topics) {
    names.append(topic.toUtf8());
    pointers.append(names.last().data());
  }
  const int rc = MQTTClient_subscribeMany(handle, static_cast<int>(topics.size()),
                                          pointers.data(), qos.data());
  if (rc != MQTTCLIENT_SUCCESS) {
    qWarning() << "MqttManager: batch subscription failed, rc=" << rc;
    return rc == MQTT_BAD_SUBSCRIBE ? rc : MQTTCLIENT_FAILURE;
  }
  for (qsizetype i = 0; i < topics.size(); ++i) {
    if (qos[i] < 0 || qos[i] > 2) {
      qWarning() << "MqttManager: subscription refused" << topics[i] << qos[i];
      return MQTT_BAD_SUBSCRIBE;
    }
  }
  return MQTTCLIENT_SUCCESS;
}
} // namespace
#endif

MqttManager::MqttManager(QObject *parent) : QObject(parent) {
  m_connectPool.setMaxThreadCount(1);
  m_reconnectTimer = new QTimer(this);
  m_reconnectTimer->setSingleShot(true);
  m_reconnectTimer->setInterval(kReconnectIntervalMs);
#ifdef RM_HAS_MQTT
  connect(m_reconnectTimer, &QTimer::timeout, this, &MqttManager::tryReconnect);
#endif
}

MqttManager::~MqttManager() {
  disconnect();
  m_connectPool.waitForDone();
}

void MqttManager::connectToBrokerAsync(const QString &serverUri,
                                       const QString &clientId,
                                       const QStringList &topics) {
#ifdef RM_HAS_MQTT
  if (m_connecting || m_session || m_reconnectTimer->isActive())
    disconnect();
  m_serverUri = serverUri;
  m_clientId = clientId;
  m_topics = topics;
  m_topics.removeDuplicates();
  beginConnect();
#else
  Q_UNUSED(serverUri);
  Q_UNUSED(clientId);
  Q_UNUSED(topics);
  emit connectCompleted(false, QStringLiteral("MQTT disabled at compile time"));
#endif
}

#ifdef RM_HAS_MQTT
void MqttManager::beginConnect() {
  m_connecting = true;
  m_session = std::make_shared<Session>(this, ++m_generation);
  const auto session = m_session;
  qInfo() << "MqttManager: Using clientId=" << m_clientId;
  m_connectPool.start([this, session, uri = m_serverUri, id = m_clientId,
                       topics = m_topics]() {
    int rc = MQTTCLIENT_FAILURE;
    if (brokerPortReady(QUrl(uri)) && !session->cancelled) {
      MQTTClient_createOptions opts = MQTTClient_createOptions_initializer;
      opts.MQTTVersion = MQTTVERSION_3_1_1;
      rc = MQTTClient_createWithOptions(&session->handle, uri.toUtf8().constData(),
                                        id.toUtf8().constData(),
                                        MQTTCLIENT_PERSISTENCE_NONE, nullptr, &opts);
      if (rc == MQTTCLIENT_SUCCESS && !session->cancelled) {
        // 限制 Broker 接受连接却不回应订阅时的等待时间（Paho 最小值）。
        MQTTClient_setCommandTimeout(session->handle, 5000);
        rc = MQTTClient_setCallbacks(session->handle, session.get(),
                                     connectionLostCallback, messageArrivedCallback,
                                     deliveryCompleteCallback);
      }
      if (rc == MQTTCLIENT_SUCCESS && !session->cancelled) {
        MQTTClient_connectOptions options = MQTTClient_connectOptions_initializer;
        // 允许前一条 QoS 1 等待确认时发送下一条，避免键鼠被其他通道阻塞。
        options.reliable = 0;
        options.maxInflightMessages = 10;
        options.keepAliveInterval = 20;
        options.cleansession = 1;
        options.connectTimeout = 1;
        options.MQTTVersion = MQTTVERSION_3_1_1;
        rc = MQTTClient_connect(session->handle, &options);
      }
      if (rc == MQTTCLIENT_SUCCESS && !session->cancelled) {
        qInfo() << "MqttManager: Connected successfully, clientId=" << id;
        rc = subscribeAll(session->handle, topics);
      }
    }

    if (session->cancelled)
      return;
    QMetaObject::invokeMethod(this, [this, generation = session->generation, rc]() {
      if (generation == m_generation)
        onConnectCompleted(rc);
    }, Qt::QueuedConnection);
  });
  emit connectingStarted();
}
#endif

void MqttManager::disconnect() {
  m_reconnectTimer->stop();
  ++m_generation;
#ifdef RM_HAS_MQTT
  if (m_session)
    m_session->cancelled = true;
#endif
  m_connectPool.clear();
  m_connecting = false;
  const bool wasConnected = m_connected;
  m_connected = false;
  m_session.reset();
  if (wasConnected)
    emit connectionStateChanged(false);
}

bool MqttManager::isConnected() const {
#ifdef RM_HAS_MQTT
  return m_connected && m_session && MQTTClient_isConnected(m_session->handle);
#else
  return false;
#endif
}

// ============================================================================
// 订阅 / 发布
// ============================================================================

bool MqttManager::subscribe(const QString &topic, int qos) {
  if (!isConnected()) {
    qWarning() << "MqttManager: Cannot subscribe, not connected";
    return false;
  }

#ifdef RM_HAS_MQTT
  int rc = MQTTClient_subscribe(m_session->handle, topic.toUtf8().constData(), qos);
  if (rc != MQTTCLIENT_SUCCESS) {
    qWarning() << "MqttManager: Failed to subscribe to" << topic
               << ", rc=" << rc;
    emit errorOccurred(
        QString("Failed to subscribe to %1: %2").arg(topic).arg(rc));
    return false;
  }

  qDebug() << "MqttManager: Subscribed to" << topic;
  return true;
#else
  Q_UNUSED(topic);
  Q_UNUSED(qos);
  return false;
#endif
}

bool MqttManager::publish(const QString &topic, const QByteArray &payload,
                          int qos, int waitForCompletionMs) {
  const qint64 publishStartMs = QDateTime::currentMSecsSinceEpoch();
  if (!isConnected()) {
    qWarning() << "MqttManager: Cannot publish, not connected";
    const qint64 publishDoneMs = QDateTime::currentMSecsSinceEpoch();
    qInfo().noquote()
        << QStringLiteral(
               "RM26_COMMAND_TIMING direction=tx topic=%1 start_ms=%2 "
               "queued_ms=%3 done_ms=%4 publish_call_ms=%5 wait_ms=%6 "
               "qos=%7 bytes=%8 ok=0 error=not_connected")
               .arg(topic)
               .arg(publishStartMs)
               .arg(-1)
               .arg(publishDoneMs)
               .arg(-1)
               .arg(-1)
               .arg(qos)
               .arg(payload.size());
    return false;
  }

#ifdef RM_HAS_MQTT
  MQTTClient_message pubmsg = MQTTClient_message_initializer;
  pubmsg.payload = (void *)payload.constData();
  pubmsg.payloadlen = payload.size();
  pubmsg.qos = qos;
  pubmsg.retained = 0;

  MQTTClient_deliveryToken token;
  int rc = MQTTClient_publishMessage(m_session->handle, topic.toUtf8().constData(),
                                     &pubmsg, &token);
  const qint64 publishQueuedMs = QDateTime::currentMSecsSinceEpoch();
  if (rc != MQTTCLIENT_SUCCESS) {
    qWarning() << "MqttManager: Failed to publish to" << topic << ", rc=" << rc;
    const qint64 publishDoneMs = QDateTime::currentMSecsSinceEpoch();
    qInfo().noquote()
        << QStringLiteral(
               "RM26_COMMAND_TIMING direction=tx topic=%1 start_ms=%2 "
               "queued_ms=%3 done_ms=%4 publish_call_ms=%5 wait_ms=%6 "
               "qos=%7 bytes=%8 ok=0 rc=%9")
               .arg(topic)
               .arg(publishStartMs)
               .arg(publishQueuedMs)
               .arg(publishDoneMs)
               .arg(publishQueuedMs - publishStartMs)
               .arg(-1)
               .arg(qos)
               .arg(payload.size())
               .arg(rc);
    return false;
  }

  qint64 waitMs = 0;
  if (waitForCompletionMs > 0) {
    const qint64 waitStartMs = QDateTime::currentMSecsSinceEpoch();
    rc = MQTTClient_waitForCompletion(m_session->handle, token,
                                      static_cast<unsigned long>(waitForCompletionMs));
    waitMs = QDateTime::currentMSecsSinceEpoch() - waitStartMs;
    if (rc != MQTTCLIENT_SUCCESS) {
      qWarning() << "MqttManager: Message delivery timeout for" << topic;
      const qint64 publishDoneMs = QDateTime::currentMSecsSinceEpoch();
      qInfo().noquote()
          << QStringLiteral(
                 "RM26_COMMAND_TIMING direction=tx topic=%1 start_ms=%2 "
                 "queued_ms=%3 done_ms=%4 publish_call_ms=%5 wait_ms=%6 "
                 "qos=%7 bytes=%8 ok=0 rc=%9")
                 .arg(topic)
                 .arg(publishStartMs)
                 .arg(publishQueuedMs)
                 .arg(publishDoneMs)
                 .arg(publishQueuedMs - publishStartMs)
                 .arg(waitMs)
                 .arg(qos)
                 .arg(payload.size())
                 .arg(rc);
      return false;
    }
  }

  const qint64 publishDoneMs = QDateTime::currentMSecsSinceEpoch();
  qInfo().noquote()
      << QStringLiteral(
             "RM26_COMMAND_TIMING direction=tx topic=%1 start_ms=%2 "
             "queued_ms=%3 done_ms=%4 publish_call_ms=%5 wait_ms=%6 "
             "qos=%7 bytes=%8 ok=1 rc=0")
             .arg(topic)
             .arg(publishStartMs)
             .arg(publishQueuedMs)
             .arg(publishDoneMs)
             .arg(publishQueuedMs - publishStartMs)
             .arg(waitMs)
             .arg(qos)
             .arg(payload.size());

  MqttLogger::instance()->logTx(topic, payload);
  return true;
#else
  Q_UNUSED(topic);
  Q_UNUSED(payload);
  Q_UNUSED(qos);
  Q_UNUSED(waitForCompletionMs);
  return false;
#endif
}

// ============================================================================
// 回调函数
// ============================================================================

#ifdef RM_HAS_MQTT

int MqttManager::messageArrivedCallback(void *context, char *topicName,
                                        int topicLen,
                                        MQTTClient_message *message) {
  Q_UNUSED(topicLen);
  const auto *session = static_cast<Session *>(context);
  MqttManager *self = session ? session->owner : nullptr;
  if (!self || session->cancelled) {
    MQTTClient_freeMessage(&message);
    MQTTClient_free(topicName);
    return 1;
  }

  QString topic = QString::fromUtf8(topicName);
  QByteArray payload((const char *)message->payload, message->payloadlen);
  const qint64 receivedMs = QDateTime::currentMSecsSinceEpoch();
  const bool detailedTrace =
      !isHighRateVideoMessage(topic, payload) || verboseVideoLogEnabled();
  bool sampledVideoObservation = false;
  if (!detailedTrace) {
    qint64 lastObservedMs =
        self->m_lastVideoObservationMs.load(std::memory_order_relaxed);
    if (receivedMs - lastObservedMs >= 1000 &&
        self->m_lastVideoObservationMs.compare_exchange_strong(
            lastObservedMs, receivedMs, std::memory_order_relaxed)) {
      sampledVideoObservation = true;
    }
  }
  const bool observeMessage = detailedTrace || sampledVideoObservation;
  QString payloadSha1;
  if (observeMessage) {
    payloadSha1 = QString::fromLatin1(
        QCryptographicHash::hash(payload, QCryptographicHash::Sha1).toHex());
    if (detailedTrace) {
      qDebug() << "MqttManager: Message received on topic:" << topic
               << ", size:" << payload.size();
    }
    qInfo().noquote()
        << QStringLiteral(
               "RM26_MQTT_RX_TIMING direction=rx topic=%1 received_ms=%2 "
               "bytes=%3 sha1=%4")
               .arg(topic)
               .arg(receivedMs)
               .arg(payload.size())
               .arg(payloadSha1);
  }

  // 记录完整的 MQTT 消息到日志文件（排除视频帧）
  MqttLogger::instance()->logRx(topic, payload);

  QMetaObject::invokeMethod(
      self,
      [self, generation = session->generation, topic, payload, payloadSha1,
       receivedMs, observeMessage]() {
        if (generation != self->m_generation)
          return;
        if (observeMessage) {
          emit self->messageObserved(topic, payload.size(), payloadSha1,
                                     receivedMs);
        }
        emit self->messageReceived(topic, payload);
      },
      Qt::QueuedConnection);

  MQTTClient_freeMessage(&message);
  MQTTClient_free(topicName);
  return 1;
}

void MqttManager::connectionLostCallback(void *context, char *cause) {
  const auto *session = static_cast<Session *>(context);
  MqttManager *self = session ? session->owner : nullptr;
  if (!self || session->cancelled)
    return;

  QString reason = cause ? QString::fromUtf8(cause) : "Unknown";
  QMetaObject::invokeMethod(
      self,
      [self, generation = session->generation, reason]() {
        if (generation != self->m_generation || !self->m_connected)
          return;
        self->m_connected = false;
        self->m_reconnectTimer->start();
        qWarning() << "MqttManager: Connection lost, reason:" << reason;

        emit self->connectionStateChanged(false);
        emit self->errorOccurred(QString("Connection lost: %1").arg(reason));
      },
      Qt::QueuedConnection);
}

void MqttManager::deliveryCompleteCallback(void *context,
                                           MQTTClient_deliveryToken token) {
  Q_UNUSED(context);
  Q_UNUSED(token);
  // 消息发送完成，可用于日志或调试
}

// ============================================================================
// 异步连接完成处理（在主线程执行）
// ============================================================================

void MqttManager::onConnectCompleted(int rc) {
  m_connecting = false;
  m_reconnectTimer->stop();
  if (rc == MQTTCLIENT_SUCCESS &&
      (!m_session || !MQTTClient_isConnected(m_session->handle)))
    rc = MQTTCLIENT_FAILURE;

  if (rc != MQTTCLIENT_SUCCESS) {
    qWarning() << "MqttManager: Failed to connect, rc=" << rc;
    QString errorDetail =
        QStringLiteral("MQTT connect failed (rc=%1, clientId=%2, broker=%3)")
            .arg(rc)
            .arg(m_clientId, m_serverUri);
    // 仅传输失败和服务器暂不可用时重试。身份、凭据和权限错误需修正配置。
    const bool shouldRetry = rc == MQTTCLIENT_FAILURE ||
                             rc == MQTTCLIENT_DISCONNECTED || rc == 3 || rc == 136;

    // CONNACK 错误码诊断 (Paho MQTT C 返回码 1-5 表示 broker 拒绝)
    if (rc == 1) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(1): Bad protocol version";
      errorDetail = QStringLiteral("MQTT CONNACK(1): bad protocol version");
    } else if (rc == 2) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(2): Identifier rejected - clientId '"
                 << m_clientId << "' was rejected by broker";
      qWarning() << "MqttManager: [SUGGESTION] Override with RM_CLIENT_ROBOT_ID=<new_id>"
                 << "(PowerShell: $env:RM_CLIENT_ROBOT_ID=<new_id>)";
      qWarning() << "MqttManager: [SUGGESTION] If the selected robot ID is correct,"
                 << "check the engine custom-client registration/IP whitelist and"
                 << "verify RM_MQTT_BROKER/RM_MQTT_PORT point to the active engine broker";
      errorDetail =
          QStringLiteral("MQTT CONNACK(2): identifier rejected for clientId=%1 "
                         "(broker=%2). Check network.client_robot_id/RM_CLIENT_ROBOT_ID; "
                         "if the ID is correct, check engine custom-client registration, "
                         "client IP whitelist, or active broker address.")
              .arg(m_clientId, m_serverUri);
    } else if (rc == 3) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(3): Server unavailable";
      errorDetail = QStringLiteral("MQTT CONNACK(3): server unavailable");
    } else if (rc == 4) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(4): Bad username or password";
      errorDetail = QStringLiteral("MQTT CONNACK(4): bad username or password");
    } else if (rc == 5) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(5): Not authorized";
      errorDetail = QStringLiteral("MQTT CONNACK(5): not authorized");
    } else if (rc == 133) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(133): Client identifier not valid - clientId '"
                 << m_clientId << "' was rejected by broker";
      qWarning() << "MqttManager: [SUGGESTION] Use the robot ID accepted by the current field broker"
                 << "(override with RM_CLIENT_ROBOT_ID=<id>)";
      errorDetail =
          QStringLiteral("MQTT CONNACK(133): clientId=%1 not valid for broker=%2. "
                         "Check network.client_robot_id or RM_CLIENT_ROBOT_ID.")
              .arg(m_clientId, m_serverUri);
    } else if (rc == 134) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(134): Bad username or password";
      errorDetail = QStringLiteral("MQTT CONNACK(134): bad username or password");
    } else if (rc == 135) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(135): Not authorized";
      errorDetail = QStringLiteral("MQTT CONNACK(135): not authorized");
    } else if (rc == 136) {
      qWarning() << "MqttManager: [DIAGNOSIS] CONNACK(136): Server unavailable";
      errorDetail = QStringLiteral("MQTT CONNACK(136): server unavailable");
    } else if (rc == MQTT_BAD_SUBSCRIBE) {
      errorDetail = QStringLiteral("MQTT subscription refused by broker");
    } else if (rc < 0) {
      errorDetail = QStringLiteral("MQTT transport error (rc=%1)").arg(rc);
    }

    ++m_generation;
    m_session.reset();
    if (shouldRetry)
      m_reconnectTimer->start();

    const auto generation = m_generation;
    emit errorOccurred(errorDetail);
    if (generation == m_generation)
      emit connectCompleted(false, errorDetail);
    return;
  }

  m_connected = true;
  for (const auto &topic : m_topics)
    qDebug() << "MqttManager: Subscribed to" << topic;
  qInfo() << "MqttManager: subscriptions ready, count=" << m_topics.size()
          << "clientId=" << m_clientId;
  const auto generation = m_generation;
  emit connectionStateChanged(true);
  if (generation == m_generation)
    emit connectCompleted(true, QString());
}

void MqttManager::tryReconnect() {
  if (m_connecting || isConnected() || m_serverUri.isEmpty())
    return;
  qDebug() << "MqttManager: Attempting to reconnect...";
  beginConnect();
}
#endif // RM_HAS_MQTT
