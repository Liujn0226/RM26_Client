// SPDX-License-Identifier: MIT
#pragma once
#include <QString>
#include <QStringList>

namespace RM::RenderStartup {
// 仅 auto 允许降级。手动指定的后端用于验收，不允许静默替换。
template <class Probe>
QString selectBackend(const QString &requested, Probe probe) {
  if (requested != QStringLiteral("auto"))
    return requested;
  for (const auto &candidate : QStringList{"d3d11", "opengl", "software"}) {
    if (probe(candidate))
      return candidate;
  }
  return {};
}
} // namespace RM::RenderStartup
