#include <jni.h>
#include <oboe/Oboe.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

size_t nextPowerOfTwo(size_t value) {
  size_t power = 1;
  while (power < value) {
    power <<= 1;
  }
  return power;
}

double clampLatencyMs(double value) {
  if (!std::isfinite(value) || value < 0.0) return -1.0;
  return value > 500.0 ? 500.0 : value;
}

const char* audioApiName(oboe::AudioApi api) {
  switch (api) {
    case oboe::AudioApi::AAudio:
      return "aaudio";
    case oboe::AudioApi::OpenSLES:
      return "opensles";
    default:
      return "unspecified";
  }
}

const char* sharingModeName(oboe::SharingMode mode) {
  return mode == oboe::SharingMode::Exclusive ? "exclusive" : "shared";
}

const char* perfModeName(oboe::PerformanceMode mode) {
  switch (mode) {
    case oboe::PerformanceMode::LowLatency:
      return "low_latency";
    case oboe::PerformanceMode::PowerSaving:
      return "power_saving";
    default:
      return "none";
  }
}

// Single-producer, single-consumer lock-free PCM16 ring buffer.
// Only the producer updates write_pos_ and only the consumer updates read_pos_.
class SpscPcmRingBuffer {
 public:
  explicit SpscPcmRingBuffer(size_t minCapacitySamples)
      : capacity_(nextPowerOfTwo(std::max<size_t>(minCapacitySamples, 256))),
        mask_(capacity_ - 1),
        buffer_(capacity_, 0) {}

  size_t capacity() const { return capacity_; }

  size_t availableToRead() const {
    const uint64_t write_pos = write_pos_.load(std::memory_order_acquire);
    const uint64_t read_pos = read_pos_.load(std::memory_order_relaxed);
    return write_pos >= read_pos ? static_cast<size_t>(write_pos - read_pos) : 0;
  }

  size_t availableToWrite() const {
    const uint64_t read_pos = read_pos_.load(std::memory_order_acquire);
    const uint64_t write_pos = write_pos_.load(std::memory_order_relaxed);
    const size_t used = write_pos >= read_pos ? static_cast<size_t>(write_pos - read_pos) : 0;
    return used >= capacity_ ? 0 : capacity_ - used;
  }

  size_t write(const int16_t* samples, size_t count) {
    const uint64_t read_pos = read_pos_.load(std::memory_order_acquire);
    const uint64_t write_pos = write_pos_.load(std::memory_order_relaxed);
    const size_t used = write_pos >= read_pos ? static_cast<size_t>(write_pos - read_pos) : 0;
    const size_t free_space = used >= capacity_ ? 0 : capacity_ - used;
    const size_t to_write = std::min(count, free_space);
    if (to_write == 0) return 0;
    const size_t start = static_cast<size_t>(write_pos) & mask_;
    const size_t first = std::min(to_write, capacity_ - start);
    std::memcpy(buffer_.data() + start, samples, first * sizeof(int16_t));
    if (to_write > first) {
      std::memcpy(buffer_.data(), samples + first, (to_write - first) * sizeof(int16_t));
    }
    write_pos_.store(write_pos + to_write, std::memory_order_release);
    return to_write;
  }

  size_t read(int16_t* destination, size_t count) {
    const uint64_t write_pos = write_pos_.load(std::memory_order_acquire);
    const uint64_t read_pos = read_pos_.load(std::memory_order_relaxed);
    const size_t available = write_pos >= read_pos ? static_cast<size_t>(write_pos - read_pos) : 0;
    const size_t to_read = std::min(count, available);
    if (to_read == 0) return 0;
    const size_t start = static_cast<size_t>(read_pos) & mask_;
    const size_t first = std::min(to_read, capacity_ - start);
    std::memcpy(destination, buffer_.data() + start, first * sizeof(int16_t));
    if (to_read > first) {
      std::memcpy(destination + first, buffer_.data(), (to_read - first) * sizeof(int16_t));
    }
    read_pos_.store(read_pos + to_read, std::memory_order_release);
    return to_read;
  }

  // Consumer-side reset when no concurrent reader runs (e.g., during reopen).
  void clearConsumerSide() {
    const uint64_t write_pos = write_pos_.load(std::memory_order_acquire);
    read_pos_.store(write_pos, std::memory_order_release);
  }

 private:
  const size_t capacity_;
  const size_t mask_;
  std::vector<int16_t> buffer_;
  std::atomic<uint64_t> read_pos_{0};
  std::atomic<uint64_t> write_pos_{0};
};

// ==================== Oboe Player ====================

struct PlayerCore;

class PlayerDataCallback final : public oboe::AudioStreamDataCallback {
 public:
  explicit PlayerDataCallback(std::weak_ptr<PlayerCore> core) : core_(std::move(core)) {}
  oboe::DataCallbackResult onAudioReady(
      oboe::AudioStream* stream, void* audioData, int32_t numFrames) override;

 private:
  std::weak_ptr<PlayerCore> core_;
};

class PlayerErrorCallback final : public oboe::AudioStreamErrorCallback {
 public:
  explicit PlayerErrorCallback(std::weak_ptr<PlayerCore> core) : core_(std::move(core)) {}
  void onErrorAfterClose(oboe::AudioStream* stream, oboe::Result error) override;

 private:
  std::weak_ptr<PlayerCore> core_;
};

size_t computeFrameSamples10Ms(int32_t sampleRate) {
  return static_cast<size_t>(std::max<int32_t>(1, sampleRate / 100));
}

size_t computeAlignedTargetRingFrames(int32_t sampleRate, int32_t targetRingMs) {
  const size_t frame = computeFrameSamples10Ms(sampleRate);
  const size_t raw = static_cast<size_t>(
      std::max(20, std::min(120, targetRingMs)) * sampleRate / 1000);
  const size_t aligned = (raw / frame) * frame;
  return std::max<size_t>(frame * 2, aligned);
}

struct PlayerCore : public std::enable_shared_from_this<PlayerCore> {
  PlayerCore(int32_t sampleRate, bool voiceComm, int32_t preferredDeviceId, int32_t targetRingMs)
      : sample_rate(sampleRate),
        usage_voice_comm(voiceComm),
        preferred_device_id(preferredDeviceId),
        frame_samples(computeFrameSamples10Ms(sampleRate)),
        target_ring_frames(computeAlignedTargetRingFrames(sampleRate, targetRingMs)),
        ring(static_cast<size_t>(sampleRate) * 320 / 1000) {}

  bool openLocked(int32_t deviceId) {
    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output)
        ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
        ->setSharingMode(oboe::SharingMode::Shared)
        ->setFormat(oboe::AudioFormat::I16)
        ->setFormatConversionAllowed(true)
        ->setChannelCount(oboe::ChannelCount::Mono)
        ->setChannelConversionAllowed(true)
        ->setSampleRate(sample_rate)
        ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Medium)
        ->setUsage(usage_voice_comm ? oboe::Usage::VoiceCommunication : oboe::Usage::Media)
        ->setContentType(oboe::ContentType::Speech)
        ->setAllowedCapturePolicy(oboe::AllowedCapturePolicy::All)
        ->setSessionId(oboe::SessionId::None)
        ->setDataCallback(data_callback)
        ->setErrorCallback(error_callback);
    if (deviceId > 0) {
      builder.setDeviceId(deviceId);
    }

    std::shared_ptr<oboe::AudioStream> opened;
    const oboe::Result result = builder.openStream(opened);
    if (result != oboe::Result::OK || !opened) {
      return false;
    }

    const int32_t burst = std::max<int32_t>(1, opened->getFramesPerBurst());
    const int32_t initial_frames = std::min<int32_t>(burst * 2, opened->getBufferCapacityInFrames());
    if (initial_frames > 0) {
      opened->setBufferSizeInFrames(initial_frames);
    }
    frames_per_burst.store(burst, std::memory_order_relaxed);
    buffer_size_frames.store(opened->getBufferSizeInFrames(), std::memory_order_relaxed);
    hw_sample_rate.store(std::max<int32_t>(1, opened->getSampleRate()), std::memory_order_relaxed);
    device_id.store(opened->getDeviceId(), std::memory_order_relaxed);
    api_name.store(audioApiName(opened->getAudioApi()), std::memory_order_relaxed);
    sharing_name.store(sharingModeName(opened->getSharingMode()), std::memory_order_relaxed);
    perf_name.store(perfModeName(opened->getPerformanceMode()), std::memory_order_relaxed);
    last_observed_xruns.store(0, std::memory_order_relaxed);
    buffer_bump_requested.store(false, std::memory_order_relaxed);
    xrun_grace_callbacks.store(8, std::memory_order_relaxed);
    cached_hw_latency_ms.store(-1.0, std::memory_order_relaxed);
    stream = std::move(opened);
    return true;
  }

  bool initialize() {
    auto self = shared_from_this();
    data_callback = std::make_shared<PlayerDataCallback>(self);
    error_callback = std::make_shared<PlayerErrorCallback>(self);
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    return openLocked(preferred_device_id);
  }

  bool play() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (stopped.load(std::memory_order_acquire) || !stream) return false;
    const auto xruns = stream->getXRunCount();
    if (xruns == oboe::Result::OK) {
      last_observed_xruns.store(xruns.value(), std::memory_order_relaxed);
    }
    buffer_bump_requested.store(false, std::memory_order_relaxed);
    xrun_grace_callbacks.store(8, std::memory_order_relaxed);
    paused.store(false, std::memory_order_release);
    playing.store(true, std::memory_order_release);
    const oboe::Result result = stream->requestStart();
    if (result != oboe::Result::OK) {
      playing.store(false, std::memory_order_release);
      return false;
    }
    return true;
  }

  bool pause() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (!stream) return false;
    paused.store(true, std::memory_order_release);
    playing.store(false, std::memory_order_release);
    const oboe::Result result = stream->requestPause();
    space_cv.notify_all();
    return result == oboe::Result::OK;
  }

  void stop() {
    stopped.store(true, std::memory_order_release);
    playing.store(false, std::memory_order_release);
    space_cv.notify_all();
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (stream) {
      stream->requestStop();
    }
  }

  void release() {
    stopped.store(true, std::memory_order_release);
    playing.store(false, std::memory_order_release);
    space_cv.notify_all();
    std::shared_ptr<oboe::AudioStream> to_close;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex);
      to_close = std::move(stream);
    }
    if (to_close) {
      to_close->close();
    }
  }

  void maybeReopenAfterDisconnect() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (!needs_reopen.exchange(false, std::memory_order_acq_rel)) return;
    if (stopped.load(std::memory_order_acquire)) return;
    if (stream) {
      stream->close();
      stream.reset();
    }
    // Follow system routing after a disconnect (headset/BT change).
    if (!openLocked(0)) {
      fatal_error.store(true, std::memory_order_release);
      return;
    }
    if (!paused.load(std::memory_order_acquire)) {
      if (stream->requestStart() != oboe::Result::OK) {
        fatal_error.store(true, std::memory_order_release);
      } else {
        playing.store(true, std::memory_order_release);
      }
    }
  }

  void maybeBumpBufferSize() {
    if (!buffer_bump_requested.exchange(false, std::memory_order_acq_rel)) return;
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (!stream || stopped.load(std::memory_order_acquire)) return;
    const int32_t burst = frames_per_burst.load(std::memory_order_relaxed);
    const int32_t current = stream->getBufferSizeInFrames();
    const int32_t max_frames = std::min<int32_t>(burst * 4, stream->getBufferCapacityInFrames());
    const int32_t next_frames = std::min<int32_t>(current + burst, max_frames);
    if (next_frames > current) {
      const auto res = stream->setBufferSizeInFrames(next_frames);
      if (res == oboe::Result::OK) {
        buffer_size_frames.store(res.value(), std::memory_order_relaxed);
      }
    }
  }

  int32_t writeBytes(const uint8_t* bytes, int32_t length) {
    if (length <= 0 || (length % 2) != 0) return -1;
    if (stopped.load(std::memory_order_acquire) || fatal_error.load(std::memory_order_acquire)) {
      return -1;
    }
    if (paused.load(std::memory_order_acquire)) {
      return 0;
    }
    if (needs_reopen.load(std::memory_order_acquire)) {
      maybeReopenAfterDisconnect();
      if (fatal_error.load(std::memory_order_acquire)) return -1;
    }
    maybeBumpBufferSize();

    const size_t sample_count = static_cast<size_t>(length / 2);
    const size_t min_write = sample_count >= frame_samples ? frame_samples : sample_count;
    {
      std::unique_lock<std::mutex> wait_lock(space_mutex);
      space_cv.wait_for(wait_lock, std::chrono::milliseconds(20), [this, min_write] {
        return stopped.load(std::memory_order_acquire) ||
               paused.load(std::memory_order_acquire) ||
               needs_reopen.load(std::memory_order_acquire) ||
               fatal_error.load(std::memory_order_acquire) ||
               ring.availableToRead() + min_write <= target_ring_frames;
      });
    }
    if (stopped.load(std::memory_order_acquire) || fatal_error.load(std::memory_order_acquire)) {
      return -1;
    }
    if (paused.load(std::memory_order_acquire) || needs_reopen.load(std::memory_order_acquire)) {
      return 0;
    }

    const size_t current_queued = ring.availableToRead();
    if (current_queued + min_write > target_ring_frames) {
      return 0;
    }
    const size_t ring_room = ring.availableToWrite();
    if (ring_room < min_write) {
      return 0;
    }
    const size_t allowed = std::min(sample_count, target_ring_frames - current_queued);
    size_t to_write = std::min(allowed, ring_room);
    if (sample_count >= frame_samples) {
      to_write = (to_write / frame_samples) * frame_samples;
    }
    if (to_write == 0) return 0;

    std::array<int16_t, 1024> temp{};
    size_t written_total = 0;
    while (written_total < to_write) {
      const size_t chunk = std::min(to_write - written_total, temp.size());
      for (size_t i = 0; i < chunk; ++i) {
        const size_t offset = (written_total + i) * 2;
        const uint16_t lo = static_cast<uint16_t>(bytes[offset]);
        const uint16_t hi = static_cast<uint16_t>(bytes[offset + 1]);
        temp[i] = static_cast<int16_t>(lo | (hi << 8));
      }
      const size_t pushed = ring.write(temp.data(), chunk);
      written_total += pushed;
      if (pushed < chunk) break;
    }
    if (written_total > 0) {
      has_written_audio.store(true, std::memory_order_release);
    }
    return static_cast<int32_t>(written_total * 2);
  }

  double getLatencyMs() const {
    const double ring_ms = static_cast<double>(ring.availableToRead()) * 1000.0 / sample_rate;
    const double hw_ms = cached_hw_latency_ms.load(std::memory_order_relaxed);
    if (hw_ms >= 0.0) {
      return std::min(500.0, ring_ms + hw_ms);
    }
    const int32_t buf_frames = buffer_size_frames.load(std::memory_order_relaxed);
    const int32_t hw_rate = hw_sample_rate.load(std::memory_order_relaxed);
    const double fallback_hw_ms =
        (buf_frames > 0 && hw_rate > 0) ? (buf_frames * 1000.0 / hw_rate + 12.0) : 40.0;
    return std::min(500.0, ring_ms + fallback_hw_ms);
  }

  std::string getDiagnostics() const {
    char buffer[256];
    const double ring_ms = static_cast<double>(ring.availableToRead()) * 1000.0 / sample_rate;
    std::snprintf(
        buffer, sizeof(buffer),
        "api=%s perf=%s sharing=%s hwRate=%d burst=%d buf=%d ringMs=%.1f hwLatMs=%.1f xruns=%d underruns=%llu dev=%d",
        api_name.load(std::memory_order_relaxed),
        perf_name.load(std::memory_order_relaxed),
        sharing_name.load(std::memory_order_relaxed),
        hw_sample_rate.load(std::memory_order_relaxed),
        frames_per_burst.load(std::memory_order_relaxed),
        buffer_size_frames.load(std::memory_order_relaxed),
        ring_ms,
        cached_hw_latency_ms.load(std::memory_order_relaxed),
        last_observed_xruns.load(std::memory_order_relaxed),
        static_cast<unsigned long long>(ring_underrun_count.load(std::memory_order_relaxed)),
        device_id.load(std::memory_order_relaxed));
    return std::string(buffer);
  }

  const int32_t sample_rate;
  const bool usage_voice_comm;
  const int32_t preferred_device_id;
  const size_t frame_samples;
  const size_t target_ring_frames;
  SpscPcmRingBuffer ring;

  std::mutex lifecycle_mutex;
  std::shared_ptr<oboe::AudioStream> stream;
  std::shared_ptr<PlayerDataCallback> data_callback;
  std::shared_ptr<PlayerErrorCallback> error_callback;

  std::mutex space_mutex;
  std::condition_variable space_cv;

  std::atomic<bool> stopped{false};
  std::atomic<bool> paused{false};
  std::atomic<bool> playing{false};
  std::atomic<bool> needs_reopen{false};
  std::atomic<bool> fatal_error{false};
  std::atomic<bool> buffer_bump_requested{false};
  std::atomic<bool> has_written_audio{false};
  std::atomic<int32_t> xrun_grace_callbacks{0};
  std::atomic<float> target_volume{0.8f};
  float smoothed_volume{0.8f};
  std::atomic<uint64_t> frames_consumed_by_callback{0};
  std::atomic<uint64_t> ring_underrun_count{0};
  std::atomic<uint32_t> callback_counter{0};
  std::atomic<int32_t> last_observed_xruns{0};
  std::atomic<int32_t> frames_per_burst{0};
  std::atomic<int32_t> buffer_size_frames{0};
  std::atomic<int32_t> hw_sample_rate{16000};
  std::atomic<int32_t> device_id{0};
  std::atomic<double> cached_hw_latency_ms{-1.0};
  std::atomic<const char*> api_name{"unspecified"};
  std::atomic<const char*> sharing_name{"shared"};
  std::atomic<const char*> perf_name{"low_latency"};
};

oboe::DataCallbackResult PlayerDataCallback::onAudioReady(
    oboe::AudioStream* stream, void* audioData, int32_t numFrames) {
  auto core = core_.lock();
  auto* output = static_cast<int16_t*>(audioData);
  if (!core || numFrames <= 0) {
    if (output && numFrames > 0) {
      std::memset(output, 0, static_cast<size_t>(numFrames) * sizeof(int16_t));
    }
    return oboe::DataCallbackResult::Stop;
  }

  const size_t requested = static_cast<size_t>(numFrames);
  const size_t popped = core->ring.read(output, requested);
  if (popped > 0) {
    const float target = core->target_volume.load(std::memory_order_relaxed);
    float gain = core->smoothed_volume;
    const float step = (target - gain) / static_cast<float>(std::max<size_t>(popped, 1));
    for (size_t i = 0; i < popped; ++i) {
      gain += step;
      const float scaled = static_cast<float>(output[i]) * gain;
      const long rounded = std::lrintf(scaled);
      output[i] = static_cast<int16_t>(std::max<long>(-32768L, std::min<long>(32767L, rounded)));
    }
    core->smoothed_volume = target;
    core->frames_consumed_by_callback.fetch_add(popped, std::memory_order_relaxed);
  }
  if (popped < requested) {
    std::memset(output + popped, 0, (requested - popped) * sizeof(int16_t));
    if (core->playing.load(std::memory_order_relaxed) &&
        core->has_written_audio.load(std::memory_order_acquire) &&
        core->xrun_grace_callbacks.load(std::memory_order_relaxed) <= 0) {
      core->ring_underrun_count.fetch_add(1, std::memory_order_relaxed);
    }
  }

  const int32_t grace = core->xrun_grace_callbacks.load(std::memory_order_relaxed);
  if (grace > 0) {
    core->xrun_grace_callbacks.store(grace - 1, std::memory_order_relaxed);
    if (grace == 1 && stream) {
      const auto xruns = stream->getXRunCount();
      if (xruns == oboe::Result::OK) {
        core->last_observed_xruns.store(xruns.value(), std::memory_order_relaxed);
      }
    }
  }

  if (core->ring.availableToRead() < core->target_ring_frames) {
    core->space_cv.notify_one();
  }

  // Only allow the first burst bump safely outside the RT callback.
  const uint32_t count = core->callback_counter.fetch_add(1, std::memory_order_relaxed);
  if ((count % 10u) == 0u && stream) {
    const auto latency = stream->calculateLatencyMillis();
    if (latency == oboe::Result::OK) {
      const double clamped = clampLatencyMs(latency.value());
      if (clamped >= 0.0) {
        core->cached_hw_latency_ms.store(clamped, std::memory_order_relaxed);
      }
    }
    const auto xruns = stream->getXRunCount();
    if (xruns == oboe::Result::OK) {
      const int32_t prev = core->last_observed_xruns.load(std::memory_order_relaxed);
      if (xruns.value() > prev) {
        core->last_observed_xruns.store(xruns.value(), std::memory_order_relaxed);
        if (grace <= 0) {
          core->buffer_bump_requested.store(true, std::memory_order_relaxed);
        }
      }
    }
  }

  return core->stopped.load(std::memory_order_acquire)
             ? oboe::DataCallbackResult::Stop
             : oboe::DataCallbackResult::Continue;
}

void PlayerErrorCallback::onErrorAfterClose(oboe::AudioStream*, oboe::Result error) {
  auto core = core_.lock();
  if (!core) return;
  if (error == oboe::Result::ErrorDisconnected && !core->stopped.load(std::memory_order_acquire)) {
    core->needs_reopen.store(true, std::memory_order_release);
    core->playing.store(false, std::memory_order_release);
    core->space_cv.notify_all();
  } else if (!core->stopped.load(std::memory_order_acquire)) {
    core->fatal_error.store(true, std::memory_order_release);
    core->playing.store(false, std::memory_order_release);
    core->space_cv.notify_all();
  }
}

struct PlayerHandle {
  std::shared_ptr<PlayerCore> core;
};

PlayerCore* playerCoreFromHandle(jlong handle) {
  auto* wrapper = reinterpret_cast<PlayerHandle*>(static_cast<intptr_t>(handle));
  return wrapper ? wrapper->core.get() : nullptr;
}

// ==================== Oboe Recorder ====================

struct RecorderCore;

class RecorderDataCallback final : public oboe::AudioStreamDataCallback {
 public:
  explicit RecorderDataCallback(std::weak_ptr<RecorderCore> core) : core_(std::move(core)) {}
  oboe::DataCallbackResult onAudioReady(
      oboe::AudioStream* stream, void* audioData, int32_t numFrames) override;

 private:
  std::weak_ptr<RecorderCore> core_;
};

class RecorderErrorCallback final : public oboe::AudioStreamErrorCallback {
 public:
  explicit RecorderErrorCallback(std::weak_ptr<RecorderCore> core) : core_(std::move(core)) {}
  void onErrorAfterClose(oboe::AudioStream* stream, oboe::Result error) override;

 private:
  std::weak_ptr<RecorderCore> core_;
};

oboe::InputPreset mapInputPreset(int32_t code) {
  switch (code) {
    case 1:
      return oboe::InputPreset::VoiceCommunication;
    case 2:
      return oboe::InputPreset::Generic;
    case 3:
      return oboe::InputPreset::Camcorder;
    default:
      return oboe::InputPreset::VoiceRecognition;
  }
}

struct RecorderCore : public std::enable_shared_from_this<RecorderCore> {
  RecorderCore(int32_t sampleRate, int32_t inputPresetCode)
      : sample_rate(sampleRate),
        input_preset(mapInputPreset(inputPresetCode)),
        ring(static_cast<size_t>(sampleRate) * 500 / 1000) {}

  bool openLocked() {
    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Input)
        ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
        ->setSharingMode(oboe::SharingMode::Shared)
        ->setFormat(oboe::AudioFormat::I16)
        ->setFormatConversionAllowed(true)
        ->setChannelCount(oboe::ChannelCount::Mono)
        ->setChannelConversionAllowed(true)
        ->setSampleRate(sample_rate)
        ->setSampleRateConversionQuality(oboe::SampleRateConversionQuality::Medium)
        ->setInputPreset(input_preset)
        ->setSessionId(oboe::SessionId::None)
        ->setDataCallback(data_callback)
        ->setErrorCallback(error_callback);

    std::shared_ptr<oboe::AudioStream> opened;
    const oboe::Result result = builder.openStream(opened);
    if (result != oboe::Result::OK || !opened) {
      return false;
    }

    frames_per_burst.store(std::max<int32_t>(1, opened->getFramesPerBurst()), std::memory_order_relaxed);
    buffer_size_frames.store(opened->getBufferSizeInFrames(), std::memory_order_relaxed);
    hw_sample_rate.store(std::max<int32_t>(1, opened->getSampleRate()), std::memory_order_relaxed);
    device_id.store(opened->getDeviceId(), std::memory_order_relaxed);
    api_name.store(audioApiName(opened->getAudioApi()), std::memory_order_relaxed);
    sharing_name.store(sharingModeName(opened->getSharingMode()), std::memory_order_relaxed);
    perf_name.store(perfModeName(opened->getPerformanceMode()), std::memory_order_relaxed);
    cached_hw_latency_ms.store(-1.0, std::memory_order_relaxed);
    stream = std::move(opened);
    return true;
  }

  bool initialize() {
    auto self = shared_from_this();
    data_callback = std::make_shared<RecorderDataCallback>(self);
    error_callback = std::make_shared<RecorderErrorCallback>(self);
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    return openLocked();
  }

  bool start() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (!stream) return false;
    stopped.store(false, std::memory_order_release);
    fatal_error.store(false, std::memory_order_release);
    const oboe::Result result = stream->requestStart();
    return result == oboe::Result::OK;
  }

  void stop() {
    stopped.store(true, std::memory_order_release);
    data_cv.notify_all();
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (stream) {
      stream->requestStop();
    }
  }

  void release() {
    stopped.store(true, std::memory_order_release);
    data_cv.notify_all();
    std::shared_ptr<oboe::AudioStream> to_close;
    {
      std::lock_guard<std::mutex> lock(lifecycle_mutex);
      to_close = std::move(stream);
    }
    if (to_close) {
      to_close->close();
    }
  }

  void maybeReopenAfterDisconnect() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex);
    if (!needs_reopen.exchange(false, std::memory_order_acq_rel)) return;
    if (stopped.load(std::memory_order_acquire)) return;
    if (stream) {
      stream->close();
      stream.reset();
    }
    ring.clearConsumerSide();
    if (!openLocked() || stream->requestStart() != oboe::Result::OK) {
      fatal_error.store(true, std::memory_order_release);
      return;
    }
    route_changed.store(true, std::memory_order_release);
  }

  int32_t readSamples(int16_t* destination, int32_t count) {
    if (!destination || count <= 0) return -1;
    if (stopped.load(std::memory_order_acquire)) return 0;
    if (fatal_error.load(std::memory_order_acquire)) return -1;
    if (needs_reopen.load(std::memory_order_acquire)) {
      maybeReopenAfterDisconnect();
      if (fatal_error.load(std::memory_order_acquire)) return -1;
    }

    const size_t wanted = static_cast<size_t>(count);
    {
      std::unique_lock<std::mutex> wait_lock(data_mutex);
      data_cv.wait_for(wait_lock, std::chrono::milliseconds(50), [this, wanted] {
        return stopped.load(std::memory_order_acquire) ||
               needs_reopen.load(std::memory_order_acquire) ||
               fatal_error.load(std::memory_order_acquire) ||
               ring.availableToRead() >= wanted;
      });
    }
    if (stopped.load(std::memory_order_acquire)) return 0;
    if (fatal_error.load(std::memory_order_acquire)) return -1;
    if (needs_reopen.load(std::memory_order_acquire)) return 0;

    const size_t read_count = ring.read(destination, wanted);
    if (read_count > 0) {
      const double remaining_ms =
          static_cast<double>(ring.availableToRead()) * 1000.0 / sample_rate;
      const double hw_ms = cached_hw_latency_ms.load(std::memory_order_relaxed);
      const double fallback_hw_ms = [&] {
        const int32_t burst = frames_per_burst.load(std::memory_order_relaxed);
        const int32_t hw_rate = hw_sample_rate.load(std::memory_order_relaxed);
        return (burst > 0 && hw_rate > 0) ? (burst * 1000.0 / hw_rate + 8.0) : 20.0;
      }();
      const double total_ms = remaining_ms + (hw_ms >= 0.0 ? hw_ms : fallback_hw_ms);
      last_read_latency_ms.store(std::min(500.0, std::max(0.0, total_ms)), std::memory_order_relaxed);
    }
    return static_cast<int32_t>(read_count);
  }

  std::string getDiagnostics() const {
    char buffer[256];
    std::snprintf(
        buffer, sizeof(buffer),
        "api=%s perf=%s sharing=%s hwRate=%d burst=%d buf=%d latMs=%.1f hwLatMs=%.1f overruns=%llu dev=%d",
        api_name.load(std::memory_order_relaxed),
        perf_name.load(std::memory_order_relaxed),
        sharing_name.load(std::memory_order_relaxed),
        hw_sample_rate.load(std::memory_order_relaxed),
        frames_per_burst.load(std::memory_order_relaxed),
        buffer_size_frames.load(std::memory_order_relaxed),
        last_read_latency_ms.load(std::memory_order_relaxed),
        cached_hw_latency_ms.load(std::memory_order_relaxed),
        static_cast<unsigned long long>(overrun_count.load(std::memory_order_relaxed)),
        device_id.load(std::memory_order_relaxed));
    return std::string(buffer);
  }

  const int32_t sample_rate;
  const oboe::InputPreset input_preset;
  SpscPcmRingBuffer ring;

  std::mutex lifecycle_mutex;
  std::shared_ptr<oboe::AudioStream> stream;
  std::shared_ptr<RecorderDataCallback> data_callback;
  std::shared_ptr<RecorderErrorCallback> error_callback;

  std::mutex data_mutex;
  std::condition_variable data_cv;

  std::atomic<bool> stopped{false};
  std::atomic<bool> needs_reopen{false};
  std::atomic<bool> fatal_error{false};
  std::atomic<bool> route_changed{false};
  std::atomic<uint64_t> overrun_count{0};
  std::atomic<uint32_t> callback_counter{0};
  std::atomic<int32_t> frames_per_burst{0};
  std::atomic<int32_t> buffer_size_frames{0};
  std::atomic<int32_t> hw_sample_rate{16000};
  std::atomic<int32_t> device_id{0};
  std::atomic<double> cached_hw_latency_ms{-1.0};
  std::atomic<double> last_read_latency_ms{-1.0};
  std::atomic<const char*> api_name{"unspecified"};
  std::atomic<const char*> sharing_name{"shared"};
  std::atomic<const char*> perf_name{"low_latency"};
};

oboe::DataCallbackResult RecorderDataCallback::onAudioReady(
    oboe::AudioStream* stream, void* audioData, int32_t numFrames) {
  auto core = core_.lock();
  if (!core) return oboe::DataCallbackResult::Stop;
  if (numFrames > 0 && audioData) {
    const size_t frame_count = static_cast<size_t>(numFrames);
    const size_t written = core->ring.write(static_cast<const int16_t*>(audioData), frame_count);
    if (written < frame_count) {
      core->overrun_count.fetch_add(1, std::memory_order_relaxed);
    }
    core->data_cv.notify_one();
  }
  const uint32_t count = core->callback_counter.fetch_add(1, std::memory_order_relaxed);
  if ((count % 10u) == 0u && stream) {
    const auto latency = stream->calculateLatencyMillis();
    if (latency == oboe::Result::OK) {
      const double clamped = clampLatencyMs(latency.value());
      if (clamped >= 0.0) {
        core->cached_hw_latency_ms.store(clamped, std::memory_order_relaxed);
      }
    }
  }
  return core->stopped.load(std::memory_order_acquire)
             ? oboe::DataCallbackResult::Stop
             : oboe::DataCallbackResult::Continue;
}

void RecorderErrorCallback::onErrorAfterClose(oboe::AudioStream*, oboe::Result error) {
  auto core = core_.lock();
  if (!core) return;
  if (error == oboe::Result::ErrorDisconnected && !core->stopped.load(std::memory_order_acquire)) {
    core->needs_reopen.store(true, std::memory_order_release);
    core->data_cv.notify_all();
  } else if (!core->stopped.load(std::memory_order_acquire)) {
    core->fatal_error.store(true, std::memory_order_release);
    core->data_cv.notify_all();
  }
}

struct RecorderHandle {
  std::shared_ptr<RecorderCore> core;
};

RecorderCore* recorderCoreFromHandle(jlong handle) {
  auto* wrapper = reinterpret_cast<RecorderHandle*>(static_cast<intptr_t>(handle));
  return wrapper ? wrapper->core.get() : nullptr;
}

}  // namespace

// ==================== JNI Exports ====================

extern "C" JNIEXPORT void JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeSetDefaultStreamValues(
    JNIEnv*, jclass, jint sampleRate, jint framesPerBurst) {
  if (sampleRate > 0) oboe::DefaultStreamValues::SampleRate = sampleRate;
  if (framesPerBurst > 0) oboe::DefaultStreamValues::FramesPerBurst = framesPerBurst;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeOpenPlayer(
    JNIEnv*, jclass, jint sampleRate, jboolean usageVoiceComm, jint preferredDeviceId, jint targetRingMs) {
  try {
    if (sampleRate < 8000 || sampleRate > 48000) return 0;
    auto core = std::make_shared<PlayerCore>(
        sampleRate, usageVoiceComm == JNI_TRUE, preferredDeviceId, targetRingMs);
    if (!core->initialize()) return 0;
    auto* handle = new PlayerHandle{std::move(core)};
    return static_cast<jlong>(reinterpret_cast<intptr_t>(handle));
  } catch (...) {
    return 0;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerPlay(JNIEnv*, jclass, jlong handle) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    return core && core->play() ? JNI_TRUE : JNI_FALSE;
  } catch (...) {
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerPause(JNIEnv*, jclass, jlong handle) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    return core && core->pause() ? JNI_TRUE : JNI_FALSE;
  } catch (...) {
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerStop(JNIEnv*, jclass, jlong handle) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    if (core) core->stop();
  } catch (...) {
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerRelease(JNIEnv*, jclass, jlong handle) {
  try {
    auto* wrapper = reinterpret_cast<PlayerHandle*>(static_cast<intptr_t>(handle));
    if (!wrapper) return;
    if (wrapper->core) wrapper->core->release();
    delete wrapper;
  } catch (...) {
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerSetVolume(
    JNIEnv*, jclass, jlong handle, jdouble volume) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    if (!core) return;
    const float clamped = static_cast<float>(std::max(0.0, std::min(1.0, volume)));
    core->target_volume.store(clamped, std::memory_order_relaxed);
  } catch (...) {
  }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerWrite(
    JNIEnv* environment, jclass, jlong handle, jbyteArray bytes, jint offset, jint length) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    if (!core || !bytes || offset < 0 || length <= 0) return -1;
    const jsize total = environment->GetArrayLength(bytes);
    if (offset > total || length > total - offset) return -1;
    std::array<uint8_t, 2048> stack_buffer{};
    std::vector<uint8_t> heap_buffer;
    uint8_t* ptr = stack_buffer.data();
    if (static_cast<size_t>(length) > stack_buffer.size()) {
      heap_buffer.resize(static_cast<size_t>(length));
      ptr = heap_buffer.data();
    }
    environment->GetByteArrayRegion(bytes, offset, length, reinterpret_cast<jbyte*>(ptr));
    if (environment->ExceptionCheck()) return -1;
    return core->writeBytes(ptr, length);
  } catch (...) {
    return -1;
  }
}

extern "C" JNIEXPORT jdouble JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerGetPlayedFrames(JNIEnv*, jclass, jlong handle) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    return core ? static_cast<jdouble>(core->frames_consumed_by_callback.load(std::memory_order_relaxed)) : 0.0;
  } catch (...) {
    return 0.0;
  }
}

extern "C" JNIEXPORT jdouble JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerGetLatencyMs(JNIEnv*, jclass, jlong handle) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    return core ? core->getLatencyMs() : -1.0;
  } catch (...) {
    return -1.0;
  }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerGetUnderrunCount(JNIEnv*, jclass, jlong handle) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    if (!core) return 0;
    const uint64_t total = core->ring_underrun_count.load(std::memory_order_relaxed) +
                           static_cast<uint64_t>(std::max<int32_t>(0, core->last_observed_xruns.load(std::memory_order_relaxed)));
    return static_cast<jint>(std::min<uint64_t>(total, INT32_MAX));
  } catch (...) {
    return 0;
  }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerGetBufferSizeInFrames(JNIEnv*, jclass, jlong handle) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    return core ? core->buffer_size_frames.load(std::memory_order_relaxed) : 0;
  } catch (...) {
    return 0;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativePlayerGetDiagnostics(JNIEnv* environment, jclass, jlong handle) {
  try {
    PlayerCore* core = playerCoreFromHandle(handle);
    if (!core) return environment->NewStringUTF("unavailable");
    return environment->NewStringUTF(core->getDiagnostics().c_str());
  } catch (...) {
    return nullptr;
  }
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeOpenRecorder(
    JNIEnv*, jclass, jint sampleRate, jint inputPreset) {
  try {
    if (sampleRate < 8000 || sampleRate > 48000) return 0;
    auto core = std::make_shared<RecorderCore>(sampleRate, inputPreset);
    if (!core->initialize()) return 0;
    auto* handle = new RecorderHandle{std::move(core)};
    return static_cast<jlong>(reinterpret_cast<intptr_t>(handle));
  } catch (...) {
    return 0;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeRecorderStart(JNIEnv*, jclass, jlong handle) {
  try {
    RecorderCore* core = recorderCoreFromHandle(handle);
    return core && core->start() ? JNI_TRUE : JNI_FALSE;
  } catch (...) {
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeRecorderStop(JNIEnv*, jclass, jlong handle) {
  try {
    RecorderCore* core = recorderCoreFromHandle(handle);
    if (core) core->stop();
  } catch (...) {
  }
}

extern "C" JNIEXPORT void JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeRecorderRelease(JNIEnv*, jclass, jlong handle) {
  try {
    auto* wrapper = reinterpret_cast<RecorderHandle*>(static_cast<intptr_t>(handle));
    if (!wrapper) return;
    if (wrapper->core) wrapper->core->release();
    delete wrapper;
  } catch (...) {
  }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeRecorderRead(
    JNIEnv* environment, jclass, jlong handle, jshortArray buffer, jint offset, jint count) {
  try {
    RecorderCore* core = recorderCoreFromHandle(handle);
    if (!core || !buffer || offset < 0 || count <= 0) return -1;
    const jsize total = environment->GetArrayLength(buffer);
    if (offset > total || count > total - offset) return -1;
    std::array<int16_t, 1024> stack_buffer{};
    std::vector<int16_t> heap_buffer;
    int16_t* ptr = stack_buffer.data();
    if (static_cast<size_t>(count) > stack_buffer.size()) {
      heap_buffer.resize(static_cast<size_t>(count));
      ptr = heap_buffer.data();
    }
    const int32_t read_count = core->readSamples(ptr, count);
    if (read_count > 0) {
      environment->SetShortArrayRegion(
          buffer, offset, read_count, reinterpret_cast<const jshort*>(ptr));
      if (environment->ExceptionCheck()) return -1;
    }
    return read_count;
  } catch (...) {
    return -1;
  }
}

extern "C" JNIEXPORT jdouble JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeRecorderGetLatencyMs(JNIEnv*, jclass, jlong handle) {
  try {
    RecorderCore* core = recorderCoreFromHandle(handle);
    return core ? core->last_read_latency_ms.load(std::memory_order_relaxed) : -1.0;
  } catch (...) {
    return -1.0;
  }
}

extern "C" JNIEXPORT jint JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeRecorderGetDeviceId(JNIEnv*, jclass, jlong handle) {
  try {
    RecorderCore* core = recorderCoreFromHandle(handle);
    return core ? core->device_id.load(std::memory_order_relaxed) : 0;
  } catch (...) {
    return 0;
  }
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeRecorderConsumeRouteChanged(JNIEnv*, jclass, jlong handle) {
  try {
    RecorderCore* core = recorderCoreFromHandle(handle);
    if (!core) return JNI_FALSE;
    return core->route_changed.exchange(false, std::memory_order_acq_rel) ? JNI_TRUE : JNI_FALSE;
  } catch (...) {
    return JNI_FALSE;
  }
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_aozora_audio_AozoraOboeAudio_nativeRecorderGetDiagnostics(JNIEnv* environment, jclass, jlong handle) {
  try {
    RecorderCore* core = recorderCoreFromHandle(handle);
    if (!core) return environment->NewStringUTF("unavailable");
    return environment->NewStringUTF(core->getDiagnostics().c_str());
  } catch (...) {
    return nullptr;
  }
}
