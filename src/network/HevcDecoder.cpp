/**
 * @file HevcDecoder.cpp
 * @brief HEVC 连续流解码器实现
 * @details 使用 AVCodecParser 正确解析 NAL 单元边界，维护解码器状态。
 *
 *          解码流程：
 *          1. 通过 av_parser_parse2 解析输入数据
 *          2. 解析器输出完整访问单元
 *          3. 将访问单元发送给解码器
 *          4. 接收解码帧，硬件帧先下载到内存
 *          5. 将 YUV 转为 RGB，再生成 QImage
 *
 * @author Clear
 * @date 2025-12-14
 */

#include "HevcDecoder.h"
#include <QDateTime>
#include <QElapsedTimer>
#include <QScopedValueRollback>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif
#include <QDebug>
#include <QThread>
#include <QtGlobal>

#include <climits>
#include <cstring>

#if defined(RM_ENABLE_FFMPEG) && defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d9.h>
#include <dxva2api.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/hwcontext_dxva2.h>
#endif

namespace RM {

#if defined(RM_ENABLE_FFMPEG)
namespace {
QString ffError(int code) {
  char buf[AV_ERROR_MAX_STRING_SIZE] = {};
  av_strerror(code, buf, sizeof(buf));
  return QString::fromUtf8(buf);
}

QString deviceName(AVBufferRef *ref) {
  if (!ref)
    return QStringLiteral("CPU");
#ifdef Q_OS_WIN
  auto *ctx = reinterpret_cast<AVHWDeviceContext *>(ref->data);
  if (ctx->type == AV_HWDEVICE_TYPE_D3D11VA) {
    auto *hw = static_cast<AVD3D11VADeviceContext *>(ctx->hwctx);
    IDXGIDevice *device = nullptr;
    if (hw->device && SUCCEEDED(hw->device->QueryInterface(IID_PPV_ARGS(&device)))) {
      IDXGIAdapter *adapter = nullptr;
      HRESULT hr = device->GetAdapter(&adapter);
      device->Release();
      if (SUCCEEDED(hr)) {
        DXGI_ADAPTER_DESC desc{};
        hr = adapter->GetDesc(&desc);
        adapter->Release();
        if (SUCCEEDED(hr))
          return QString::fromWCharArray(desc.Description);
      }
    }
  } else if (ctx->type == AV_HWDEVICE_TYPE_DXVA2) {
    auto *mgr = static_cast<AVDXVA2DeviceContext *>(ctx->hwctx)->devmgr;
    HANDLE handle = nullptr;
    if (mgr && SUCCEEDED(mgr->OpenDeviceHandle(&handle))) {
      IDirect3DDevice9 *dev = nullptr;
      QString name;
      if (SUCCEEDED(mgr->LockDevice(handle, &dev, FALSE))) {
        IDirect3D9 *api = nullptr;
        D3DDEVICE_CREATION_PARAMETERS params{};
        if (SUCCEEDED(dev->GetCreationParameters(&params)) &&
            SUCCEEDED(dev->GetDirect3D(&api))) {
          D3DADAPTER_IDENTIFIER9 desc{};
          if (SUCCEEDED(api->GetAdapterIdentifier(params.AdapterOrdinal, 0, &desc)))
            name = QString::fromLocal8Bit(desc.Description);
          api->Release();
        }
        mgr->UnlockDevice(handle, FALSE);
        dev->Release();
      }
      mgr->CloseDeviceHandle(handle);
      if (!name.isEmpty())
        return name;
    }
  }
#endif
  return QStringLiteral("unknown");
}

int prefix(const uint8_t *p, int n) {
  if (n < 3 || p[0] || p[1])
    return 0;
  if (p[2] == 1)
    return 3;
  return n >= 4 && !p[2] && p[3] == 1 ? 4 : 0;
}
} // namespace

HevcDecoder::HevcDecoder(QObject *parent)
    : QObject(parent), m_codec(nullptr), m_codecContext(nullptr),
      m_parser(nullptr), m_frame(nullptr), m_download(nullptr),
      m_packet(nullptr), m_swsContext(nullptr),
      m_initialized(false), m_decodedFrameCount(0), m_width(0), m_height(0),
      m_pixelFormat(AV_PIX_FMT_NONE), m_lastDecodeTimeMs(0.0),
      m_totalDecodeTimeMs(0.0), m_decodeSampleCount(0) {}

HevcDecoder::~HevcDecoder() { cleanup(); }

const char *HevcDecoder::backendName() const {
  switch (m_backend) {
  case Backend::D3D11VA: return "D3D11VA";
  case Backend::DXVA2: return "DXVA2";
  default: return "Software";
  }
}

AVPixelFormat HevcDecoder::selectFormat(AVCodecContext *ctx,
                                        const AVPixelFormat *formats) {
  auto *self = static_cast<HevcDecoder *>(ctx->opaque);
  for (auto *p = formats; *p != AV_PIX_FMT_NONE; ++p) {
    if (*p == self->m_hwFormat)
      return *p;
  }
  self->m_formatRejected = true;
  return AV_PIX_FMT_NONE;
}

bool HevcDecoder::openBackend(Backend first) {
  av_frame_unref(m_frame);
  av_frame_unref(m_download);
  av_buffer_unref(&m_downloadPool);
  avcodec_free_context(&m_codecContext);
  m_confirmed = false;
  m_needKeyframe = true;
  m_badPackets = 0;
  const auto alternate = m_preferred == Backend::DXVA2 ? Backend::D3D11VA : Backend::DXVA2;
  bool reached = false;
  for (Backend candidate : {m_preferred, alternate, Backend::Software}) {
    reached |= candidate == first;
    if (!reached)
      continue;
    m_backend = candidate;
    m_formatRejected = false;
    m_hwFormat = AV_PIX_FMT_NONE;
    auto *ctx = avcodec_alloc_context3(m_codec);
    if (!ctx)
      return false;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    int err = 0;
    QString step;
    if (candidate == Backend::Software) {
      ctx->thread_count = qBound(1, QThread::idealThreadCount() - 1, 6);
      ctx->thread_type = FF_THREAD_SLICE;
      ctx->flags2 |= AV_CODEC_FLAG2_FAST;
      ctx->skip_loop_filter = AVDISCARD_NONREF;
    } else {
      const auto type = candidate == Backend::D3D11VA
                            ? AV_HWDEVICE_TYPE_D3D11VA : AV_HWDEVICE_TYPE_DXVA2;
      for (int i = 0; const auto *cfg = avcodec_get_hw_config(m_codec, i); ++i) {
        if (cfg->device_type == type &&
            (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
          m_hwFormat = cfg->pix_fmt;
          break;
        }
      }
      step = "avcodec_get_hw_config";
      if (m_hwFormat == AV_PIX_FMT_NONE) {
        err = AVERROR(ENOSYS);
      } else {
        step = "av_hwdevice_ctx_create";
        // 直接把设备引用交给 ctx，avcodec_free_context 负责释放。
        bool ok = false;
        const int index = qEnvironmentVariableIntValue("RM_D3D11_ADAPTER", &ok);
        const QByteArray adapter = QByteArray::number(index);
        const bool explicitDevice = type == AV_HWDEVICE_TYPE_D3D11VA && ok && index >= 0;
        err = av_hwdevice_ctx_create(&ctx->hw_device_ctx, type,
                                     explicitDevice ? adapter.constData() : nullptr, nullptr, 0);
        if (err < 0 && explicitDevice) {
          qWarning() << "[VideoDecoder] adapter unavailable" << index << ffError(err);
          err = av_hwdevice_ctx_create(&ctx->hw_device_ctx, type, nullptr, nullptr, 0);
        }
        ctx->opaque = this;
        ctx->get_format = selectFormat;
        ctx->thread_count = 1;
      }
    }
    if (err >= 0) {
      step = "avcodec_open2";
#ifdef AV_CODEC_FLAG_COPY_OPAQUE
      ctx->flags |= AV_CODEC_FLAG_COPY_OPAQUE;
#else
      qWarning() << "[VideoDecoder] no COPY_OPAQUE support; UDP timing unavailable";
#endif
      err = avcodec_open2(ctx, m_codec, nullptr);
    }
    if (err >= 0) {
      m_codecContext = ctx;
      qInfo().noquote() << "[VideoDecoder] candidate=" << backendName()
                        << "waiting_for_first_frame";
      if (candidate != first)
        qInfo().nospace() << "[VideoDecoder] fallback=" << backendName();
      return true;
    }
    qWarning().noquote() << "[VideoDecoder]" << backendName() << step << ffError(err);
    avcodec_free_context(&ctx);
  }
  return false;
}

bool HevcDecoder::initialize() {
  QMutexLocker locker(&m_mutex);
  if (m_initialized)
    return true;
  m_codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
  m_parser = av_parser_init(AV_CODEC_ID_HEVC);
  m_frame = av_frame_alloc();
  m_download = av_frame_alloc();
  m_packet = av_packet_alloc();
  Backend first = Backend::Software;
#ifdef Q_OS_WIN
  const auto mode = qgetenv("RM_HEVC_BACKEND").trimmed().toLower();
  if (mode != "software")
    first = mode == "dxva2" ? Backend::DXVA2 : Backend::D3D11VA;
#endif
  if (first != Backend::Software)
    m_preferred = first;
  if (!m_codec || !m_parser || !m_frame || !m_download || !m_packet ||
      !openBackend(first)) {
    cleanup();
    locker.unlock();
    emit decodingError("HEVC initialization failed");
    return false;
  }
  m_initialized = true;
  return true;
}

bool HevcDecoder::fallback(const QString &reason) {
  qWarning().noquote() << "[VideoDecoder]" << backendName() << reason;
  if (m_backend == Backend::Software)
    return false;
  const auto alternate = m_preferred == Backend::DXVA2 ? Backend::D3D11VA : Backend::DXVA2;
  const auto next = m_backend == m_preferred ? alternate : Backend::Software;
  if (openBackend(next)) {
    if (m_backend == next)
      qInfo().nospace() << "[VideoDecoder] fallback=" << backendName();
    return true;
  }
  cleanup();
  qCritical() << "[VideoDecoder] no usable decoder";
  return false;
}

QImage HevcDecoder::decode(const QByteArray &data) {
  QMutexLocker locker(&m_mutex);
  if (!m_initialized || data.isEmpty() || data.size() > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
    return {};
  QElapsedTimer timer;
  timer.start();
  QByteArray padded = data;
  padded.append(AV_INPUT_BUFFER_PADDING_SIZE, '\0');
  const auto *p = reinterpret_cast<const uint8_t *>(padded.constData());
  int remaining = int(data.size());
  QImage latest;
  while (remaining > 0 && m_initialized) {
    uint8_t *unit = nullptr;
    int size = 0;
    int used = av_parser_parse2(m_parser, m_codecContext, &unit, &size, p, remaining,
                                AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
    if (used < 0 || (!used && !size)) {
      qWarning() << "[VideoDecoder] parser stalled" << used;
      break;
    }
    if (size > 0)
      processUnit(unit, size, latest);
    remaining -= used;
    p += used;
  }
  if (!latest.isNull()) {
    m_lastDecodeTimeMs = timer.nsecsElapsed() / 1e6;
    m_totalDecodeTimeMs += m_lastDecodeTimeMs;
    ++m_decodeSampleCount;
  }
  return latest;
}

QImage HevcDecoder::decodeAccessUnit(const QByteArray &data, bool skipPresentation,
                                     const VideoStamp *input, QVector<TimedPicture> *output,
                                     VideoStats *stats) {
  QMutexLocker locker(&m_mutex);
  QScopedValueRollback<bool> guard(m_skipPresentation, skipPresentation);
  QScopedValueRollback<const VideoStamp *> inGuard(m_input, input);
  QScopedValueRollback<QVector<TimedPicture> *> outGuard(m_output, output);
  QScopedValueRollback<VideoStats *> statsGuard(m_stats, stats);
  if (!m_initialized || data.isEmpty() || data.size() > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
    return {};
  QElapsedTimer timer;
  timer.start();
  QImage image;
  processUnit(reinterpret_cast<const uint8_t *>(data.constData()), int(data.size()), image);
  if (!image.isNull()) {
    m_lastDecodeTimeMs = timer.nsecsElapsed() / 1e6;
    m_totalDecodeTimeMs += m_lastDecodeTimeMs;
    ++m_decodeSampleCount;
  }
  return image;
}

void HevcDecoder::processUnit(const uint8_t *data, int size, QImage &latest) {
  bool irap = false;
  int sets = 0;
  for (int pos = 0; pos < size;) {
    const int n = prefix(data + pos, size - pos);
    if (!n) {
      ++pos;
      continue;
    }
    if (size - pos < n + 2)
      return;
    const int type = (data[pos + n] >> 1) & 63;
    if (type <= 31) {
      irap = type >= 16 && type <= 21;
      break;
    }
    int end = pos + n + 2;
    while (end < size && !prefix(data + end, size - end))
      ++end;
    if (type >= 32 && type <= 34) {
      auto &cache = type == 32 ? m_vps : (type == 33 ? m_sps : m_pps);
      cache = QByteArray(reinterpret_cast<const char *>(data + pos), end - pos);
      sets |= 1 << (type - 32);
    }
    pos = end;
  }

  // 切换解码器后不能沿用旧设备的参考帧。
  while (m_initialized) {
    if (m_needKeyframe && !irap)
      return;
    QByteArray headers;
    if (m_needKeyframe && sets != 7)
      headers = m_vps + m_sps + m_pps;
    av_packet_unref(m_packet);
    if (headers.size() > INT_MAX - size ||
        av_new_packet(m_packet, size + int(headers.size())) < 0) {
      qWarning() << "[VideoDecoder] packet allocation failed";
      return;
    }
    if (!headers.isEmpty())
      std::memcpy(m_packet->data, headers.constData(), headers.size());
    std::memcpy(m_packet->data + headers.size(), data, size);
#ifdef AV_CODEC_FLAG_COPY_OPAQUE
    if (m_input) {
      m_packet->opaque_ref = av_buffer_alloc(sizeof(VideoStamp));
      if (m_packet->opaque_ref)
        std::memcpy(m_packet->opaque_ref->data, m_input, sizeof(VideoStamp));
      // Allocation failure must not stop video. Unmatched output invalidates the window.
    }
#endif
    const int before = m_decodedFrameCount;
    QString step;
    const int err = submit(m_packet, latest, step);
    av_packet_unref(m_packet);
    if (err >= 0) {
      m_needKeyframe = false;
      return;
    }
    const auto reason = (m_formatRejected ? QStringLiteral("get_format") : step)
                        + " " + ffError(err);
    if (m_backend == Backend::Software ||
        (!m_formatRejected && err == AVERROR_INVALIDDATA && ++m_badPackets < 3)) {
      qWarning().noquote() << "[VideoDecoder]" << backendName() << reason << "wait IRAP";
      avcodec_flush_buffers(m_codecContext);
      m_needKeyframe = true;
      return;
    }
    if (!fallback(reason) || !irap || before != m_decodedFrameCount)
      return;
  }
}

int HevcDecoder::submit(AVPacket *packet, QImage &latest, QString &step) {
  // 硬解是异步的。这里测量 FFmpeg 调用耗时，GPU 同步等待可能落在下载阶段。
  auto send = [&] {
    QElapsedTimer timer;
    timer.start();
    const int result = avcodec_send_packet(m_codecContext, packet);
    m_times.codecNs += timer.nsecsElapsed();
    return result;
  };
  int err = send();
  if (err == AVERROR(EAGAIN)) {
    err = receive(latest, step);
    if (err < 0)
      return err;
    err = send();
  }
  step = "avcodec_send_packet";
  if (err == AVERROR_EOF && !packet)
    return 0;
  if (err < 0)
    return err;
  return receive(latest, step);
}

int HevcDecoder::receive(QImage &latest, QString &step) {
  for (;;) {
    step = "avcodec_receive_frame";
    QElapsedTimer timer;
    timer.start();
    int err = avcodec_receive_frame(m_codecContext, m_frame);
    m_times.codecNs += timer.nsecsElapsed();
    if (err == AVERROR(EAGAIN) || err == AVERROR_EOF)
      return 0;
    if (err < 0)
      return err;
    VideoStamp stamp;
#ifdef AV_CODEC_FLAG_COPY_OPAQUE
    if (m_output && m_frame->opaque_ref && m_frame->opaque_ref->size == sizeof(stamp))
      std::memcpy(&stamp, m_frame->opaque_ref->data, sizeof(stamp));
#endif
    if (m_stats)
      m_stats->decoded(backendName(), QSize(m_frame->width, m_frame->height),
                       m_skipPresentation, stamp.firstUs >= 0);
    ++m_times.frames;
    m_times.backend.store(backendName());
    // FFmpeg has already updated its reference pictures. Suppress only the
    // expensive download and RGB conversion of an obsolete display image.
    if (m_skipPresentation) {
      ++m_times.skipped;
      m_badPackets = 0;
      av_frame_unref(m_frame);
      continue;
    }
    AVFrame *src = m_frame;
    if (m_backend != Backend::Software) {
      step = "hardware frame mismatch";
      if (!m_frame->hw_frames_ctx || m_frame->format != m_hwFormat) {
        av_frame_unref(m_frame);
        return AVERROR(EINVAL);
      }
      step = "av_hwframe_transfer_data";
      if (!m_downloadPool || m_downloadPool->data != m_frame->hw_frames_ctx->data ||
          m_download->width != m_frame->width || m_download->height != m_frame->height ||
          !av_frame_is_writable(m_download)) {
        av_frame_unref(m_download);
        av_buffer_unref(&m_downloadPool);
        m_downloadPool = av_buffer_ref(m_frame->hw_frames_ctx);
      }
      timer.start();
      err = av_hwframe_transfer_data(m_download, m_frame, 0);
      m_times.downloadNs += timer.nsecsElapsed();
      if (err < 0) {
        av_frame_unref(m_frame);
        return err;
      }
      m_download->colorspace = m_frame->colorspace;
      m_download->color_range = m_frame->color_range;
      src = m_download;
    }
    step = "convertToQImage";
    timer.start();
    const auto image = convertToQImage(src);
    m_times.convertNs += timer.nsecsElapsed();
    av_frame_unref(m_frame);
    if (image.isNull())
      return AVERROR_EXTERNAL;
    if (m_output)
      m_output->append(TimedPicture{image, stamp, QDateTime::currentMSecsSinceEpoch()});
    latest = image;
    recordFrame(image);
  }
}

void HevcDecoder::recordFrame(const QImage &image) {
  ++m_decodedFrameCount;
  m_badPackets = 0;
  if (!m_confirmed) {
    m_confirmed = true;
    qInfo().noquote().nospace()
        << "[VideoDecoder] codec=HEVC resolution=" << image.width() << "x" << image.height()
        << " backend=" << backendName() << " device=" << deviceName(m_codecContext->hw_device_ctx)
        << " hardware_active=" << (m_backend != Backend::Software ? "true" : "false");
  }
  ++m_times.outputs;
  emit frameDecoded(image);
}

void HevcDecoder::flush() {
  QMutexLocker locker(&m_mutex);
  if (!m_initialized)
    return;
  uint8_t *unit = nullptr;
  int size = 0;
  QImage latest;
  if (av_parser_parse2(m_parser, m_codecContext, &unit, &size, nullptr, 0,
                       AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0) >= 0 && size > 0)
    processUnit(unit, size, latest);
  if (!m_initialized)
    return;
  QString step;
  const int err = submit(nullptr, latest, step);
  if (err < 0)
    fallback(step + " " + ffError(err));
  if (m_initialized)
    resetLocked();
}

void HevcDecoder::resetStreamState() {
  QMutexLocker locker(&m_mutex);
  if (m_initialized)
    resetLocked();
}

void HevcDecoder::resetLocked() {
  avcodec_flush_buffers(m_codecContext);
  av_packet_unref(m_packet);
  av_parser_close(m_parser);
  m_parser = av_parser_init(m_codec->id);
  if (!m_parser) {
    cleanup();
    qCritical() << "[VideoDecoder] parser reset failed";
    return;
  }
  ++m_times.resets;
  m_needKeyframe = true;
}

// --- 格式转换 ---

#if defined(__SSE2__) || defined(_M_X64)
namespace {
// Limited-range BT.601, matching swscale's default matrix. Eight pixels at a
// time with signed 32-bit accumulators and saturation only at the final pack.
void nv12ToRgbx(const AVFrame *src, QImage &dst) {
  const auto zero = _mm_setzero_si128();
  const auto coeff = [](short a, short b) {
    return _mm_set_epi16(b, a, b, a, b, a, b, a);
  };
  const auto red = coeff(0, 409), green = coeff(-100, -208), blue = coeff(516, 0);
  const auto luma = coeff(298, 128);
  for (int row = 0; row < src->height; ++row) {
    const auto *y = src->data[0] + row * src->linesize[0];
    const auto *uv = src->data[1] + (row / 2) * src->linesize[1];
    auto *out = dst.scanLine(row);
    for (int x = 0; x < src->width; x += 8) {
      const auto load8 = [&](const uint8_t *p) {
        return _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(p)), zero);
      };
      const auto yy = _mm_sub_epi16(load8(y+x), _mm_set1_epi16(16));
      const auto chroma = _mm_sub_epi16(load8(uv+x), _mm_set1_epi16(128));
      const auto a = _mm_madd_epi16(_mm_unpacklo_epi16(yy, _mm_set1_epi16(1)), luma);
      const auto b = _mm_madd_epi16(_mm_unpackhi_epi16(yy, _mm_set1_epi16(1)), luma);
      const auto channel = [&](__m128i matrix) {
        const auto c = _mm_madd_epi16(chroma, matrix);
        const auto lo = _mm_add_epi32(a, _mm_unpacklo_epi32(c, c));
        const auto hi = _mm_add_epi32(b, _mm_unpackhi_epi32(c, c));
        const auto packed = _mm_packs_epi32(_mm_srai_epi32(lo, 8), _mm_srai_epi32(hi, 8));
        return _mm_packus_epi16(packed, packed);
      };
      const auto rg = _mm_unpacklo_epi8(channel(red), channel(green));
      const auto ba = _mm_unpacklo_epi8(channel(blue), _mm_set1_epi8(-1));
      auto *target = reinterpret_cast<__m128i *>(out + 4*x);
      _mm_storeu_si128(target, _mm_unpacklo_epi16(rg, ba));
      _mm_storeu_si128(target+1, _mm_unpackhi_epi16(rg, ba));
    }
  }
}
} // namespace
#endif

QImage HevcDecoder::convertToQImage(AVFrame *frame) {
  if (!frame || frame->width <= 0 || frame->height <= 0) {
    return QImage();
  }

  const AVPixelFormat sourceFormat = static_cast<AVPixelFormat>(frame->format);
  if (sourceFormat == AV_PIX_FMT_NONE) {
    qWarning() << "HevcDecoder: decoded frame has invalid pixel format";
    return QImage();
  }

  // Reuse only detached storage. The GUI or a recorder may still own any
  // previous frame, in which case a new buffer must be used.
  QImage scratch;
  QImage *target = &scratch;
  const QSize size(frame->width, frame->height);
  for (auto &slot : m_rgbPool) {
    if (slot.isNull() || slot.isDetached()) {
      target = &slot;
      break;
    }
  }
  QImage &image = *target;
  if (image.size() != size)
    image = QImage(size, QImage::Format_RGBX8888);
  if (image.isNull())
    return {};
#if defined(__SSE2__) || defined(_M_X64)
  if (sourceFormat == AV_PIX_FMT_NV12 && frame->width % 8 == 0 &&
      frame->height % 2 == 0 && frame->data[0] && frame->data[1] &&
      frame->linesize[0] >= frame->width && frame->linesize[1] >= frame->width &&
      frame->color_range != AVCOL_RANGE_JPEG &&
      (frame->colorspace == AVCOL_SPC_UNSPECIFIED || frame->colorspace == AVCOL_SPC_BT470BG ||
       frame->colorspace == AVCOL_SPC_SMPTE170M)) {
    nv12ToRgbx(frame, image);
    return image;
  }
#endif
  if (!m_swsContext || m_width != frame->width || m_height != frame->height ||
      m_pixelFormat != sourceFormat)
    updateSwsContext(frame->width, frame->height, sourceFormat);
  if (!m_swsContext)
    return {};
  uint8_t *dstData[4] = {image.bits(), nullptr, nullptr, nullptr};
  int dstLinesize[4] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};

  if (sws_scale(m_swsContext, frame->data, frame->linesize, 0, frame->height,
            dstData, dstLinesize) != frame->height)
    return {};

  return image;
}

void HevcDecoder::updateSwsContext(int width, int height,
                                   AVPixelFormat sourceFormat) {
  // 释放旧资源
  if (m_swsContext) {
    sws_freeContext(m_swsContext);
    m_swsContext = nullptr;
  }

  m_width = width;
  m_height = height;
  m_pixelFormat = sourceFormat;

  // 创建新的转换上下文
  m_swsContext = sws_getContext(m_width, m_height, m_pixelFormat,
                                m_width, m_height, AV_PIX_FMT_RGBA,
                                SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);

  if (!m_swsContext) {
    qCritical() << "HevcDecoder: 无法创建 SwsContext";
    return;
  }

  qDebug() << "HevcDecoder: 视频分辨率:" << m_width << "x" << m_height
           << "pixelFormat=" << m_pixelFormat;
}

// --- 清理 ---

void HevcDecoder::cleanup() {
  if (m_swsContext) {
    sws_freeContext(m_swsContext);
    m_swsContext = nullptr;
  }
  if (m_frame) {
    av_frame_free(&m_frame);
    m_frame = nullptr;
  }
  av_buffer_unref(&m_downloadPool);
  if (m_download) {
    av_frame_free(&m_download);
    m_download = nullptr;
  }
  if (m_packet) {
    av_packet_free(&m_packet);
    m_packet = nullptr;
  }
  if (m_parser) {
    av_parser_close(m_parser);
    m_parser = nullptr;
  }
  if (m_codecContext) {
    avcodec_free_context(&m_codecContext);
    m_codecContext = nullptr;
  }

  m_vps.clear();
  m_sps.clear();
  m_pps.clear();
  m_width = 0;
  m_height = 0;
  m_pixelFormat = AV_PIX_FMT_NONE;
  m_initialized = false;
  qDebug() << "HevcDecoder: 资源已释放";
}

} // namespace RM
#else
HevcDecoder::HevcDecoder(QObject *parent) : QObject(parent) {}

HevcDecoder::~HevcDecoder() = default;

bool HevcDecoder::initialize() {
  emit decodingError("FFmpeg disabled");
  return false;
}

QImage HevcDecoder::decode(const QByteArray &) { return QImage(); }
QImage HevcDecoder::decodeAccessUnit(const QByteArray &, bool, const VideoStamp *,
                                     QVector<TimedPicture> *, VideoStats *) { return {}; }

void HevcDecoder::flush() {}

void HevcDecoder::resetStreamState() {}

bool HevcDecoder::isInitialized() const { return false; }

int HevcDecoder::getDecodedFrameCount() const { return 0; }

} // namespace RM
#endif
