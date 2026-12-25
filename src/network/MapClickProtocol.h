// SPDX-License-Identifier: MIT
#pragma once

#include <cmath>
#include <string>

namespace RM::MapClickProtocol {
inline bool validId(unsigned id) {
  return (id >= 1 && id <= 7) || (id >= 101 && id <= 107);
}

inline bool validPoint(double x, double y) {
  return std::isfinite(x) && std::isfinite(y) && x >= 0 && x <= 28 && y >= 0 && y <= 15;
}

// TODO(2027-errata): 按协议示例和本仓库约定，#3 mode，#6 type。
// 两者的取值范围重叠，不能靠数值猜测是否交换。
template<class Message>
bool valid(const Message &msg) {
  if (msg.is_send_all() > 2 || msg.robot_id().size() != 7 ||
      msg.type() < 1 || msg.type() > 4 || msg.ascii() > 127)
    return false;
  bool targeted = false;
  for (unsigned char id : msg.robot_id()) {
    if (id && !validId(id))
      return false;
    targeted |= id != 0;
  }
  if (msg.is_send_all() == 0 && !targeted)
    return false;
  if (msg.mode() == 2)
    return validId(msg.enemy_id());
  return msg.mode() == 1 && msg.has_map_x() && msg.has_map_y() &&
         validPoint(msg.map_x(), msg.map_y());
}
} // namespace RM::MapClickProtocol
