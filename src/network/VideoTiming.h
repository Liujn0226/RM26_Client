// SPDX-License-Identifier: MIT
#pragma once
#include <QImage>
#include <QMutex>
#include <QMutexLocker>
#include <QVector>
#include <algorithm>
#include <chrono>
#include <numeric>
#include <type_traits>

namespace RM {
inline qint64 videoMonoUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The UDP protocol supplies one complete HEVC access unit per frame.
// Only copy values into AVBufferRef, never pointers to the input queue.
struct VideoStamp {
  qint64 firstUs = -1;
  qint64 firstMs = 0, lastMs = 0, assembleStartMs = 0, assembleDoneMs = 0;
  qint64 decodeStartMs = 0, bytes = 0;
  quint16 id = 0;
};
static_assert(std::is_trivially_copyable_v<VideoStamp>);
struct TimedPicture {
  QImage image;
  VideoStamp stamp;
  qint64 doneMs;
};

struct VideoWindow {
  qint64 received = 0, decoded = 0, presented = 0, unmatched = 0;
  qint64 queueDrops = 0, skipped = 0, uiDrops = 0, timeouts = 0;
  QSize resolution;
  QString backend;
  QVector<qint64> latency;

  QString report(qint64 elapsedUs, bool partial) {
    const auto rate = [elapsedUs](qint64 n) {
      return QString::number(n * 1e6 / elapsedUs, 'f', 2);
    };
    const auto ms = [](double us) { return QString::number(us / 1000., 'f', 3); };
    QString mean = "NA", p95 = "NA", peak = "NA", result = "NO_DATA";
    const qint64 n = latency.size();
    if (n) {
      std::sort(latency.begin(), latency.end());
      const auto sum = std::accumulate(latency.begin(), latency.end(), qint64{0});
      const auto rank95 = latency[(95 * n + 99) / 100 - 1];
      mean = ms(double(sum) / n);
      p95 = ms(rank95);
      peak = ms(latency.back());
      result = sum <= 40000 * n && rank95 <= 40000 ? "PASS" : "FAIL";
    }
    if (partial) result = "PARTIAL";
    if (unmatched || n != presented) result = "INCOMPLETE";
    const auto size = resolution.isValid()
        ? QString::number(resolution.width()) + "x" + QString::number(resolution.height()) : "NA";
    return QStringLiteral("[VideoStats] resolution=%1 backend=%2 elapsed_ms=%3 partial=%4 "
                          "received_fps=%5 decoded_fps=%6 presented_fps=%7 "
                          "avg_latency_ms=%8 p95_latency_ms=%9 max_latency_ms=%10 "
                          "dropped_frames=%11 queue_drops=%12 skipped=%13 ui_drops=%14 "
                          "assembly_timeouts=%15 samples=%16 presented=%17 unmatched=%18 latency=%19")
        .arg(size, backend.isEmpty() ? QStringLiteral("NA") : backend, ms(elapsedUs))
        .arg(int(partial)).arg(rate(received), rate(decoded), rate(presented), mean, p95, peak)
        .arg(queueDrops + skipped + uiDrops).arg(queueDrops).arg(skipped).arg(uiDrops)
        .arg(timeouts).arg(n).arg(presented).arg(unmatched).arg(result);
  }
};

// The receiver polls every 50 ms. Keep sort, formatting and I/O outside the lock.
class VideoStats {
  QMutex mutex;
  VideoWindow window;
  qint64 startUs = -1;
public:
  void beginIfIdle(qint64 firstUs) {
    QMutexLocker lock(&mutex);
    if (startUs < 0) startUs = firstUs;
  }
  void count(qint64 VideoWindow::*field) {
    QMutexLocker lock(&mutex);
    if (startUs >= 0) ++(window.*field);
  }
  void decoded(const char *name, QSize size, bool skip, bool matched) {
    QMutexLocker lock(&mutex);
    if (startUs < 0) return;
    ++window.decoded;
    window.skipped += skip;
    window.unmatched += !matched;
    if (window.backend.isEmpty()) window.backend = QString::fromLatin1(name);
    else if (window.backend != QLatin1String(name)) window.backend = QStringLiteral("mixed");
    if (window.decoded == 1) window.resolution = size;
    else if (window.resolution != size) window.resolution = {};
  }
  void presented(qint64 firstUs, qint64 doneUs) {
    QMutexLocker lock(&mutex);
    if (startUs < 0) return;
    ++window.presented;
    if (firstUs >= 0 && doneUs >= firstUs)
      window.latency.append(doneUs - firstUs);
  }
  QString poll(bool closing = false, qint64 now = -1) {
    VideoWindow finished;
    qint64 elapsed;
    {
      QMutexLocker lock(&mutex);
      if (startUs < 0) return {};
      if (now < 0) now = videoMonoUs();
      elapsed = now - startUs;
      if (!closing && elapsed < 5000000) return {};
      std::swap(window, finished);
      startUs = closing ? -1 : now;
    }
    return elapsed > 0 ? finished.report(elapsed, elapsed < 5000000) : QString();
  }
};
} // namespace RM
