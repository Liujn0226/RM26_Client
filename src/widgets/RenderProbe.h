// SPDX-License-Identifier: MIT
#pragma once

#include <memory>
#include <QCoreApplication>
#include <QDebug>
#include <QQuickWindow>
#include <QSGRendererInterface>
#ifdef RM_HAS_RHI_WIDGET
#include <rhi/qrhi.h>
#endif

namespace RM {

// Call only on the rendering thread. Never infer a GPU from the decoder.
class RenderProbe {
public:
  void reset() { m_reported = false; }

  void quick(QQuickWindow *win, const char *surface) {
    if (m_reported)
      return;
    const auto api = win->rendererInterface()->graphicsApi();
    if (api == QSGRendererInterface::Software) {
      report(surface, "quick", "software", QStringLiteral("CPU"), true);
      return;
    }
#ifdef RM_HAS_RHI_WIDGET
    record(win->rhi(), surface, "quick");
#else
    const char *name = api == QSGRendererInterface::Direct3D11 ? "d3d11"
                       : api == QSGRendererInterface::OpenGL ? "opengl" : "unknown";
    report(surface, "quick", name, QString(), false);
#endif
  }

#ifdef RM_HAS_RHI_WIDGET
  void record(QRhi *rhi, const char *surface, const char *path) {
    if (m_reported)
      return;
    if (!rhi) {
      report(surface, path, "unknown", QString(), false);
      return;
    }
    const char *api = rhi->backend() == QRhi::D3D11 ? "d3d11"
                      : rhi->backend() == QRhi::OpenGLES2 ? "opengl" : "other";
    const auto info = rhi->driverInfo();
    report(surface, path, api, QString::fromUtf8(info.deviceName).simplified(),
           info.deviceType == QRhiDriverInfo::CpuDevice);
  }
#endif

  static void observeHud(QQuickWindow *win) {
    // A new scene graph can be backed by a different device.
    auto probe = std::make_shared<RenderProbe>();
    QObject::connect(win, &QQuickWindow::sceneGraphInvalidated, win,
                     [probe] { probe->reset(); }, Qt::DirectConnection);
    QObject::connect(win, &QQuickWindow::afterRendering, win,
                     [win, probe] { probe->quick(win, "hud"); }, Qt::DirectConnection);
  }

private:
  void report(const char *surface, const char *path, const char *api,
              const QString &device, bool cpu) {
    m_reported = true;
    qInfo().noquote().nospace()
        << "RM26_RENDER_DEVICE surface=" << surface << " path=" << path
        << " api=" << api << " pid=" << QCoreApplication::applicationPid()
        << " cpu_flag=" << int(cpu) << " device="
        << (device.isEmpty() ? QStringLiteral("unknown") : device);
  }

  bool m_reported = false;
};

} // namespace RM
