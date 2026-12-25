// SPDX-License-Identifier: MIT
/**
 * @file main.cpp
 * @brief 应用程序入口文件
 * @details 初始化Qt应用程序，设置全局样式，创建并显示主窗口。
 * @author Clear
 * @date 2025-11-09
 * @copyright Copyright (c) 2025 Fudan University EGA Team (复旦大学星云 EGA 机器人战队).
 */

#ifdef RM_RELEASE_WITHOUT_FFMPEG
#error Release requires RM_WITH_FFMPEG=ON for HEVC video
#endif

#include "ui/MainWindow.h"
#include "ui/RenderStartup.h"
#include <QProcess>
#include <QQmlComponent>
#include <QQuickWidget>
#include <QQuickItem>
#include <QElapsedTimer>
#include <QThread>
#include <cstring>
#include "config/ConfigManager.h"
#include "core/LogFileNaming.h"
#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QQuickWindow>
#include <QQuickStyle>
#include <QStyleFactory>
#include <QSurfaceFormat>
#include <QtGlobal>
#include <cstdlib>
#include <cstdio>

namespace {

QMutex g_runtimeLogMutex;
QFile *g_runtimeLogFile = nullptr;
QFile *g_timelineFile = nullptr;
QtMessageHandler g_previousMessageHandler = nullptr;
QString g_runtimeLogPath;
QString g_timelinePath;
int g_runtimeLogWriteCount = 0;
QString g_runTimestamp; // 本次运行的时间戳，用于统一文件命名

QString messageTypeName(QtMsgType type) {
  switch (type) {
  case QtDebugMsg:
    return QStringLiteral("DEBUG");
  case QtInfoMsg:
    return QStringLiteral("INFO");
  case QtWarningMsg:
    return QStringLiteral("WARN");
  case QtCriticalMsg:
    return QStringLiteral("CRITICAL");
  case QtFatalMsg:
    return QStringLiteral("FATAL");
  }
  return QStringLiteral("UNKNOWN");
}

// 以 mono_ms 为排序键，只保留 MQTT_RX 和 VIDEO_* 事件的精简行
static bool isTimelineEvent(const QString &msg) {
  return msg.contains(QStringLiteral("RM26_MQTT_RX_TIMING")) ||
         msg.contains(QStringLiteral("RM26_VIDEO_FRAME_TIMING")) ||
         msg.contains(QStringLiteral("RM26_VIDEO_FRAME_SUMMARY")) ||
         msg.contains(QStringLiteral("RM26_H264_FRAGMENT_SUMMARY")) ||
         msg.contains(QStringLiteral("RM26_VIDEO_STALL"));
}

QString defaultRuntimeLogPath() {
  const QString fromEnv = qEnvironmentVariable("RM_RUNTIME_LOG_PATH");
  if (!fromEnv.trimmed().isEmpty()) {
    return RM::timestampedFilePath(
        fromEnv, QDateTime::fromString(g_runTimestamp,
                                       QStringLiteral("yyyyMMdd-HHmmss")));
  }
  return QDir::current().absoluteFilePath(
      QStringLiteral("tmp/runtime_%1/runtime.log").arg(g_runTimestamp));
}

QString defaultTimelinePath() {
  const QString fromEnv = qEnvironmentVariable("RM_RUNTIME_LOG_PATH");
  if (!fromEnv.trimmed().isEmpty()) {
    // 如果有自定义日志路径，时间线文件放在同目录下
    QFileInfo fi(fromEnv);
    return RM::timestampedFilePath(
        fi.absolutePath() + QStringLiteral("/timeline.log"),
        QDateTime::fromString(g_runTimestamp,
                              QStringLiteral("yyyyMMdd-HHmmss")));
  }
  return QDir::current().absoluteFilePath(
      QStringLiteral("tmp/runtime_%1/timeline.log").arg(g_runTimestamp));
}

void runtimeMessageHandler(QtMsgType type, const QMessageLogContext &context,
                           const QString &msg) {
  const QString timestamp =
      QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
  QString line = QStringLiteral("%1 %2 %3")
                     .arg(timestamp, messageTypeName(type), msg);
  if (context.file && context.line > 0) {
    line += QStringLiteral(" [%1:%2]").arg(context.file).arg(context.line);
  }

  bool wroteToFile = false;
  {
    QMutexLocker locker(&g_runtimeLogMutex);

    // 写入完整日志
    if (g_runtimeLogFile && g_runtimeLogFile->isOpen()) {
      g_runtimeLogFile->write(line.toUtf8());
      g_runtimeLogFile->write("\n");
      wroteToFile = true;
      ++g_runtimeLogWriteCount;
      // Keep the one-second video sample visible even when detailed logs are off.
      if (g_runtimeLogWriteCount % 64 == 0 || msg.startsWith(QStringLiteral("[VideoPerf]")) ||
          msg.startsWith(QStringLiteral("[VideoStats]")) ||
          type == QtWarningMsg ||
          type == QtCriticalMsg || type == QtFatalMsg) {
        g_runtimeLogFile->flush();
      }
    }

    // 事件时间线：只写入 MQTT 和图传关键事件
    if (g_timelineFile && g_timelineFile->isOpen() && isTimelineEvent(msg)) {
      // 时间线格式: mono_ms|event_prefix|payload
      // 提取 mono_ms 或 wall_ms 作为排序键
      QString tlLine;
      int monoIdx = msg.indexOf(QStringLiteral("mono_ms="));
      if (monoIdx >= 0) {
        int endIdx = msg.indexOf(QStringLiteral(" "), monoIdx);
        if (endIdx < 0) endIdx = msg.length();
        tlLine = msg.mid(monoIdx, endIdx - monoIdx) + QStringLiteral("|") + msg;
      } else {
        // 无 mono_ms 时用 wall_ms 或置 0
        int wallIdx = msg.indexOf(QStringLiteral("wall_ms="));
        if (wallIdx >= 0) {
          int endIdx = msg.indexOf(QStringLiteral(" "), wallIdx);
          if (endIdx < 0) endIdx = msg.length();
          tlLine = msg.mid(wallIdx, endIdx - wallIdx) + QStringLiteral("|") + msg;
        } else {
          tlLine = QStringLiteral("mono_ms=0|") + msg;
        }
      }
      g_timelineFile->write(tlLine.toUtf8());
      g_timelineFile->write("\n");
    }
  }

  static const bool mirrorAll = qEnvironmentVariableIsSet("RM_RUNTIME_LOG_STDERR");
  const bool shouldMirrorToStderr =
      mirrorAll || !wroteToFile || type == QtWarningMsg ||
      type == QtCriticalMsg || type == QtFatalMsg;
  if (shouldMirrorToStderr) {
    const QByteArray localLine = line.toLocal8Bit();
    std::fprintf(stderr, "%s\n", localLine.constData());
    if (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg) {
      std::fflush(stderr);
    }
  }

  if (type == QtFatalMsg) {
    std::abort();
  }
}

void installRuntimeLogHandler() {
  g_runTimestamp =
      QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
  g_runtimeLogPath = defaultRuntimeLogPath();
  g_timelinePath = defaultTimelinePath();

  QFileInfo logInfo(g_runtimeLogPath);
  QDir().mkpath(logInfo.absolutePath());

  auto *file = new QFile(g_runtimeLogPath);
  if (file->open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
    QMutexLocker locker(&g_runtimeLogMutex);
    g_runtimeLogFile = file;
  } else {
    delete file;
    g_runtimeLogFile = nullptr;
  }

  auto *tlFile = new QFile(g_timelinePath);
  if (tlFile->open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
    QMutexLocker locker(&g_runtimeLogMutex);
    g_timelineFile = tlFile;
  } else {
    delete tlFile;
    g_timelineFile = nullptr;
  }

  g_previousMessageHandler = qInstallMessageHandler(runtimeMessageHandler);
}

void shutdownRuntimeLogHandler() {
  qInstallMessageHandler(g_previousMessageHandler);
  QMutexLocker locker(&g_runtimeLogMutex);
  if (g_runtimeLogFile) {
    g_runtimeLogFile->flush();
    g_runtimeLogFile->close();
    delete g_runtimeLogFile;
    g_runtimeLogFile = nullptr;
  }
  if (g_timelineFile) {
    g_timelineFile->flush();
    g_timelineFile->close();
    delete g_timelineFile;
    g_timelineFile = nullptr;
  }
}

QSGRendererInterface::GraphicsApi graphicsApiFor(const QString &backend) {
  if (backend == "d3d11")
    return QSGRendererInterface::Direct3D11;
  if (backend == "opengl")
    return QSGRendererInterface::OpenGL;
  return QSGRendererInterface::Software;
}

// 独立进程验证实际 Qt Quick 首帧。驱动崩溃、卡死或黑屏均不会阻止下一候选。
int probeQuickFrame(const QString &backend) {
  if (backend != "d3d11" && backend != "opengl" && backend != "software")
    return 2;
  const auto api = graphicsApiFor(backend);
  QQuickWindow::setGraphicsApi(api);
  bool failed = false;
  QQuickWidget view;
  view.setAttribute(Qt::WA_DontShowOnScreen);
  view.resize(48, 48);
  QObject::connect(&view, &QQuickWidget::sceneGraphError, &view,
                   [&](auto, const QString &error) {
                     failed = true;
                     qWarning() << error;
                   });
  QQmlComponent component(view.engine());
  component.setData(R"(import QtQuick
Rectangle { width: 48; height: 48; color: "#35b76e" })", QUrl());
  if (!component.isReady()) {
    qWarning() << component.errors();
    return 3;
  }
  auto *item = component.create();
  if (!item)
    return 4;
  view.setContent(QUrl(), &component, item);
  view.show();
  QElapsedTimer timer;
  timer.start();
  while (!failed && timer.elapsed() < 1500) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    const auto image = view.grabFramebuffer();
    if (!image.isNull() && view.quickWindow()->rendererInterface()->graphicsApi() == api) {
      const auto pixel = image.pixelColor(image.width() / 2, image.height() / 2);
      if (qAbs(pixel.red() - 53) <= 5 && qAbs(pixel.green() - 183) <= 5 &&
          qAbs(pixel.blue() - 110) <= 5)
        return 0;
    }
    QThread::msleep(10);
  }
  return 5;
}

#ifdef Q_OS_WIN
bool probeInChild(const QString &backend) {
  QProcess child;
  child.setProcessChannelMode(QProcess::MergedChannels);
  child.start(QCoreApplication::applicationFilePath(), {"--rm-probe-render", backend});
  const bool finished = child.waitForStarted(2000) && child.waitForFinished(5000);
  if (!finished && child.state() != QProcess::NotRunning) {
    child.kill();
    child.waitForFinished(1000);
  }
  const bool ok = finished && child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0;
  qInfo().noquote() << QStringLiteral("RM26_RENDER_PROBE backend=%1 ok=%2 exit=%3")
                           .arg(backend, ok ? "true" : "false").arg(child.exitCode());
  if (!ok)
    qWarning() << "Render probe failed" << backend << child.errorString() << child.readAll().left(1024);
  return ok;
}
#endif

bool configureQuickGraphicsApi(const ConfigManager &config) {
  const QString envBackend =
      qEnvironmentVariable("RM_QT_QUICK_BACKEND").trimmed().toLower();
  bool fromConfig = false;
  QString requested;
  QString source;
  if (ConfigManager::isValidRenderBackend(envBackend)) {
    requested = envBackend;
    source = QStringLiteral("RM_QT_QUICK_BACKEND");
  } else {
    if (!envBackend.isEmpty()) {
      qWarning() << "忽略无效的 RM_QT_QUICK_BACKEND:" << envBackend;
    }
    requested = config.getRenderBackend(&fromConfig);
    source = fromConfig ? QStringLiteral("config.json") : QStringLiteral("default");
  }

  QString selected = requested;
#ifndef Q_OS_WIN
  if (selected == QStringLiteral("d3d11")) {
    qWarning() << "D3D11 仅支持 Windows，按 auto 选择 Qt Quick 渲染后端";
    selected = QStringLiteral("auto");
  }
#endif
  if (selected == QStringLiteral("auto")) {
#ifdef Q_OS_WIN
    selected = RM::RenderStartup::selectBackend(selected, probeInChild);
    if (selected.isEmpty()) {
      qCritical() << "RM26_RENDER_ERROR no backend produced a valid Qt Quick frame";
      return false;
    }
#else
    selected = QStringLiteral("software");
#endif
  }

  const auto api = graphicsApiFor(selected);
  qInfo().noquote() << QStringLiteral("RM26_RENDER_REQUEST requested=%1 source=%2 selected=%3")
                           .arg(requested, source, selected);
  QQuickWindow::setGraphicsApi(api);
  return true;
}

} // namespace

/**
 * @brief 主函数
 * @details 程序的执行入口。负责初始化Qt应用程序对象，配置应用程序元数据，
 *          设置UI主题样式，并启动主事件循环。
 *
 * @param argc 命令行参数数量
 * @param argv 命令行参数数组
 * @return int 应用程序退出码
 */
int main(int argc, char *argv[]) {
  const bool probe = argc == 3 && std::strcmp(argv[1], "--rm-probe-render") == 0;
  if (!probe)
    installRuntimeLogHandler();

  // [关键] 设置默认 SurfaceFormat 以支持 alpha 通道
  // 必须在 QApplication 创建之前调用，否则 OpenGL 上下文已初始化，设置无效！
  QSurfaceFormat format;
  format.setAlphaBufferSize(8);
  QSurfaceFormat::setDefaultFormat(format);

  // 初始化QML资源（从静态库链接时需要）
  Q_INIT_RESOURCE(qml);
  Q_INIT_RESOURCE(resources);

  // 在创建 QApplication 之前设置 Qt Quick Controls 2 风格（修复QML Controls不支持的报错）
  QQuickStyle::setStyle("Fusion");

  // 创建Qt应用程序对象，管理GUI程序的控制流和主要设置
  QApplication app(argc, argv);
  if (probe)
    return probeQuickFrame(app.arguments().value(2));

  // 设置应用程序元数据，用于QSettings等组件的默认路径
  app.setApplicationName("复旦大学 EGA战队客户端");
  app.setApplicationVersion("1.0.0");
  app.setOrganizationName("复旦大学 EGA战队");
  app.setWindowIcon(QIcon(":/images/app_icon.png"));

  qInfo().noquote() << QStringLiteral("RM26_RUNTIME_LOG_START path=%1 timeline=%2 pid=%3")
                           .arg(g_runtimeLogPath, g_timelinePath)
                           .arg(QCoreApplication::applicationPid());

  // 设置全局样式为 "Fusion"
  app.setStyle(QStyleFactory::create("Fusion"));

  if (!configureQuickGraphicsApi(ConfigManager::instance())) {
    shutdownRuntimeLogHandler();
    return EXIT_FAILURE;
  }

  // 创建主窗口对象
  // RM::MainWindow 是2025赛季及以后版本的主界面类
  RM::MainWindow window;

  // 显示主窗口
  window.showFullScreen();

  // 进入应用程序主事件循环，等待事件（如鼠标点击、键盘输入）
  const int exitCode = app.exec();
  qInfo().noquote() << QStringLiteral("RM26_RUNTIME_LOG_END exit_code=%1")
                           .arg(exitCode);
  shutdownRuntimeLogHandler();
  return exitCode;
}
