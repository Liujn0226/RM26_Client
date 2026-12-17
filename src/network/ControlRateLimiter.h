#pragma once

#include <QString>
#include <algorithm>
#include <chrono>
#include <optional>

namespace RM {

// 由 NetworkManager 在主线程持有。只记录已交给传输层的消息，不保存待发指令。
class ControlRateLimiter {
public:
  using Clock = std::chrono::steady_clock;
  using Time = Clock::time_point;
  static constexpr int InputIntervalMs = 14; // 两路各自不超过 75 Hz
  static constexpr int CommandIntervalMs = 100;

  static bool isMap(const QString &topic) {
    return topic == "MapClickInfoNotify" || topic == "MapClickCmd" ||
           topic == "MapMarking";
  }

  int waitMs(const QString &topic, bool commander, Time now) const {
    auto remaining = [now](const std::optional<Time> &last, int intervalMs) {
      if (!last)
        return 0;
      const auto due = *last + std::chrono::milliseconds(intervalMs);
      return now >= due ? 0 : int(std::chrono::ceil<std::chrono::milliseconds>(due - now).count());
    };
    if (topic == "KeyboardMouseControl")
      return remaining(m_keyboard, InputIntervalMs);
    if (topic == "CustomControl")
      return remaining(m_custom, InputIntervalMs);

    // 赛事指令共享 10 Hz，地图还受发送者身份对应的独立间隔约束。
    const int shared = remaining(m_command, CommandIntervalMs);
    return isMap(topic) ? std::max(shared, remaining(m_map, commander ? 500 : 3000))
                        : shared;
  }

  void recordPublished(const QString &topic, Time now) {
    if (topic == "KeyboardMouseControl")
      m_keyboard = now;
    else if (topic == "CustomControl")
      m_custom = now;
    else {
      m_command = now;
      if (isMap(topic))
        m_map = now;
    }
  }

private:
  std::optional<Time> m_command, m_map, m_keyboard, m_custom;
};

} // namespace RM
