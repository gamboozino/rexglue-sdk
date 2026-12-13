/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>

#include <rex/assert.h>
#include <rex/audio/conversion.h>
#include <rex/audio/downmix.h>
#include <rex/audio/flags.h>
#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/perf/counter.h>
#include <SDL3/SDL.h>

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");

namespace rex::audio::sdl {

namespace {
int TestRunawaySeconds() {
  static const int seconds = [] {
    const char* v = std::getenv("REX_TEST_AUDIO_RUNAWAY");
    return v ? std::atoi(v) : 0;
  }();
  return seconds;
}
}  // namespace

std::mutex& AudioSubsystemMutex() {
  static std::mutex mutex;
  return mutex;
}

SDLAudioDriver::SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory), semaphore_(semaphore) {}

SDLAudioDriver::~SDLAudioDriver() {
  assert_true(frames_queued_.empty());
  assert_true(frames_unused_.empty());
}

bool SDLAudioDriver::Initialize() {
  std::lock_guard<std::mutex> lock(stream_mutex_);
  std::lock_guard<std::mutex> sdl_lock(AudioSubsystemMutex());
  // Set audio category for proper OS audio handling
  SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");

  // Set app name for audio device identification
  SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, "rexglue");

  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    REXAPU_ERROR("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}", SDL_GetError());
    return false;
  }
  sdl_initialized_ = true;

  return OpenStream();
}

// The stream on the default playback device: 6 channels where it has them, else stereo.
bool SDLAudioDriver::OpenStream() {
  SDL_AudioSpec desired_spec = {};
  SDL_AudioSpec obtained_spec = {};
  desired_spec.freq = frame_frequency_;
  desired_spec.format = SDL_AUDIO_F32LE;
  desired_spec.channels = frame_channels_;
  sdl_device_channels_ = frame_channels_;
  sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                          SDLCallback, this);
  if (!sdl_stream_) {
    REXAPU_ERROR("SDL_OpenAudioDeviceStream() failed: {}", SDL_GetError());
    return false;
  }

  SDL_AudioDeviceID sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
  if (!sdl_device) {
    REXAPU_ERROR("SDL_GetAudioStreamDevice() failed: {}", SDL_GetError());
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    return false;
  }

  if (!SDL_GetAudioDeviceFormat(sdl_device, &obtained_spec, NULL)) {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() failed: {}", SDL_GetError());
    obtained_spec = desired_spec;
  }

  // A 1-channel device gets the stereo fold too, then SDL collapses to mono.
  // Handing it a 6ch stream instead would use SDL's own downmix.
  if (obtained_spec.channels <= 2) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    desired_spec.channels = 2;
    sdl_device_channels_ = 2;
    sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                            SDLCallback, this);
    if (!sdl_stream_) {
      REXAPU_ERROR("SDL_OpenAudioDeviceStream() stereo fallback failed: {}", SDL_GetError());
      return false;
    }
    sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
    if (!sdl_device) {
      REXAPU_ERROR("SDL_GetAudioStreamDevice() failed after stereo fallback: {}", SDL_GetError());
      SDL_DestroyAudioStream(sdl_stream_);
      sdl_stream_ = nullptr;
      return false;
    }
  }

  // The endpoint layout decides which mix the callback runs, and it is the
  // first thing worth knowing when a report says the balance is wrong on one
  // speaker setup and right on another.
  const char* device_name = SDL_GetAudioDeviceName(sdl_device);
  const char* driver_name = SDL_GetCurrentAudioDriver();
  REXAPU_INFO("audio endpoint '{}': {} ch, {} Hz, format 0x{:04X}; submitting {} ch ({})",
              device_name ? device_name : "?", obtained_spec.channels, obtained_spec.freq,
              static_cast<uint32_t>(obtained_spec.format), static_cast<int>(sdl_device_channels_),
              driver_name ? driver_name : "?");

  if (!SDL_ResumeAudioDevice(sdl_device)) {
    REXAPU_ERROR("SDL_ResumeAudioDevice() failed: {}", SDL_GetError());
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    return false;
  }

  return true;
}

// A stream whose sound server asks for frames many times faster than they play (seen with SDL's
// PipeWire output on an IEC958 sink after a short stall: some 2,000 frames a second where 187.5
// play, nearly all of them silence, the sound cut out for good): opened again, on PulseAudio where
// it was on PipeWire (PipeWire serves that too, and it kept time there). Only where the driver can
// be changed: nothing else holds SDL's audio (a movie playing) and SDL_AUDIO_DRIVER isn't set.
// At most three times a run (a movie holding the driver doesn't spend those tries).
void SDLAudioDriver::Recover() {
  std::lock_guard<std::mutex> lock(stream_mutex_);
  if (!sdl_initialized_ || recoveries_.load(std::memory_order_relaxed) >= 3) {
    return;
  }
  const char* current = SDL_GetCurrentAudioDriver();
  const std::string was = current ? current : "";
  if (was == "disk" || was == "dummy") {
    recoveries_.store(3, std::memory_order_relaxed);
    runaway_.store(false, std::memory_order_relaxed);
    return;
  }
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);  // (waits for a callback under way)
    sdl_stream_ = nullptr;
  }
  // Drop any trigger set by a callback that was still finishing before DestroyAudioStream returned.
  runaway_.store(false, std::memory_order_relaxed);
  std::lock_guard<std::mutex> sdl_lock(AudioSubsystemMutex());
  const char* env_driver = std::getenv("SDL_AUDIO_DRIVER");
  const bool chosen = env_driver && env_driver[0] != '\0' && TestRunawaySeconds() <= 0;
  bool blocked = false;
  bool switched = false;
  if (was == "pipewire" && !chosen) {
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    if (!SDL_WasInit(SDL_INIT_AUDIO)) {
      SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "pulseaudio", SDL_HINT_OVERRIDE);
      if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        switched = true;
      } else {
        REXAPU_WARN("audio out: PulseAudio not available ({}), PipeWire again", SDL_GetError());
        SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
        sdl_initialized_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
      }
    } else {
      blocked = true;
      sdl_initialized_ = SDL_InitSubSystem(SDL_INIT_AUDIO);  // (in use elsewhere: ours taken back, same driver)
    }
  }
  if (!blocked || ++blocked_reopens_ > 30) {
    recoveries_.fetch_add(1, std::memory_order_relaxed);
  }
  // The callback isn't running now: its counters start again.
  started_ = false;
  late_frames_ = max_queued_ = frames_served_ = runaway_seconds_ = 0;
  last_callback_ = last_report_ = first_callback_ = {};
  max_gap_ = {};
  if (!sdl_initialized_) {
    REXAPU_ERROR("audio out: SDL audio couldn't be opened again: {}", SDL_GetError());
    return;
  }
  bool opened = OpenStream();
  if (!opened && switched) {
    REXAPU_WARN("audio out: PulseAudio stream failed, PipeWire again");
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
    sdl_initialized_ = SDL_InitSubSystem(SDL_INIT_AUDIO);
    if (sdl_initialized_) {
      opened = OpenStream();
    }
  }
  const char* now = SDL_GetCurrentAudioDriver();
  REXAPU_WARN("audio out: running far ahead of time, the output opened again ({} -> {})", was,
              now ? now : "?");
  if (!opened) {
    REXAPU_ERROR("audio out: the output couldn't be opened again");
  }
}

void SDLAudioDriver::SubmitFrame(uint32_t frame_ptr) {
  if (runaway_.load(std::memory_order_relaxed) && runaway_.exchange(false)) {
    Recover();
  }
  const auto input_frame = memory_->TranslateVirtual<float*>(frame_ptr);
  float* output_frame;
  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    if (frames_unused_.empty()) {
      output_frame = new float[frame_samples_];
    } else {
      output_frame = frames_unused_.top();
      frames_unused_.pop();
    }
  }

  std::memcpy(output_frame, input_frame, frame_samples_ * sizeof(float));

  static uint32_t sdl_submit_count = 0;
  if (sdl_submit_count < 10) {
    REXAPU_DEBUG("SDLAudioDriver::SubmitFrame: frame_ptr={:08X} queued_count={}", frame_ptr,
                 frames_queued_.size() + 1);
    sdl_submit_count++;
  }

  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    frames_queued_.push(output_frame);
    PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(frames_queued_.size()));
  }
}

void SDLAudioDriver::Shutdown() {
  std::lock_guard<std::mutex> lock(stream_mutex_);
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
  }
  if (sdl_initialized_) {
    std::lock_guard<std::mutex> sdl_lock(AudioSubsystemMutex());
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    sdl_initialized_ = false;
  }
  std::unique_lock<std::mutex> guard(frames_mutex_);
  while (!frames_unused_.empty()) {
    delete[] frames_unused_.top();
    frames_unused_.pop();
  }
  while (!frames_queued_.empty()) {
    delete[] frames_queued_.front();
    frames_queued_.pop();
  }
}

// Once a second at most, when the output went wrong: frames the game hadn't
// made in time (played as silence), the longest wait between callbacks (the
// sound server asking late) and the deepest queue. Garbled or broken-up sound
// in play can then be lined up with the log.
void SDLAudioDriver::NoteCallback() {
  using clock = std::chrono::steady_clock;
  const auto now = clock::now();
  if (last_callback_.time_since_epoch().count() != 0) {
    max_gap_ = std::max(max_gap_, now - last_callback_);
  } else {
    first_callback_ = now;
  }
  last_callback_ = now;
  // (REX_TEST_AUDIO_RUNAWAY=<seconds>: taken for a runaway that long after the output opened)
  const int test_after = TestRunawaySeconds();
  if (test_after > 0 && recoveries_.load(std::memory_order_relaxed) == 0 &&
      now - first_callback_ >= std::chrono::seconds(test_after)) {
    runaway_.store(true);
  }
  if (now - last_report_ < std::chrono::seconds(1)) {
    return;
  }
  // Frames served a second against the 187.5 that play: four times that two seconds running
  // is a runaway (a slow start or a catch-up after a stall is a second or less).
  if (last_report_.time_since_epoch().count() != 0) {
    const double seconds = std::chrono::duration<double>(now - last_report_).count();
    const double rate = frames_served_ / seconds;
    runaway_seconds_ = rate > 4.0 * frame_frequency_ / channel_samples_ ? runaway_seconds_ + 1 : 0;
    if (test_after > 0) {
      REXAPU_INFO("audio out (test): {:.0f} frames a second", rate);
    }
    if (runaway_seconds_ == 2) {
      REXAPU_WARN("audio out: {:.0f} frames a second asked for, {:.1f} play", rate,
                  double(frame_frequency_) / channel_samples_);
      runaway_.store(true);
    }
  }
  frames_served_ = 0;
  const auto gap_ms = std::chrono::duration<double, std::milli>(max_gap_).count();
  if (late_frames_ || gap_ms > 50.0) {
    REXAPU_WARN("audio out: {} late frames (played as silence), longest callback gap {:.1f} ms, queue up to {}",
                late_frames_, gap_ms, max_queued_);
  }
  last_report_ = now;
  late_frames_ = 0;
  max_queued_ = 0;
  max_gap_ = {};
}

void SDLAudioDriver::SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                 [[maybe_unused]] int total_amount) {
  SCOPE_profile_cpu_f("apu");
  if (!userdata || !stream) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback called with nullptr.");
    return;
  }
  const auto driver = static_cast<SDLAudioDriver*>(userdata);
  const int sample_count =
      static_cast<int>(channel_samples_ * std::max<uint8_t>(driver->sdl_device_channels_, 1));
  const int len = static_cast<int>(sizeof(float) * sample_count);
  float* data = SDL_stack_alloc(float, sample_count);
  if (!data) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback failed to allocate {} samples", sample_count);
    return;
  }
  // Snapshot once. A change mid-callback would split the frame across two mixes.
  const StereoFold fold = GetStereoFold();
  const SurroundMix mix = GetSurroundMix();
  const float gain = GetOutputGain();
  driver->NoteCallback();
  while (additional_amount > 0) {
    static uint32_t sdl_callback_count = 0;
    std::unique_lock<std::mutex> guard(driver->frames_mutex_);
    if (driver->frames_queued_.empty()) {
      if (sdl_callback_count < 10) {
        REXAPU_DEBUG("SDLCallback: no frames queued (silence)");
        sdl_callback_count++;
      }
      if (driver->started_) {
        driver->late_frames_++;
      }
      driver->frames_served_++;
      std::memset(data, 0, len);
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed while filling silence: {}", SDL_GetError());
        break;
      }
      additional_amount -= len;
    } else {
      driver->started_ = true;
      driver->frames_served_++;
      driver->max_queued_ = std::max(driver->max_queued_, uint32_t(driver->frames_queued_.size()));
      auto buffer = driver->frames_queued_.front();
      driver->frames_queued_.pop();
      if (REXCVAR_GET(audio_mute)) {
        std::memset(data, 0, len);
      } else {
        switch (driver->sdl_device_channels_) {
          case 2:
            conversion::sequential_6_BE_to_interleaved_2_LE(data, buffer, channel_samples_, fold,
                                                            gain);
            break;
          case 6:
            conversion::sequential_6_BE_to_interleaved_6_LE(data, buffer, channel_samples_, mix,
                                                            gain);
            break;
          default:
            assert_unhandled_case(driver->sdl_device_channels_);
            break;
        }
      }
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed: {}", SDL_GetError());
        driver->frames_unused_.push(buffer);
        break;
      }
      driver->frames_unused_.push(buffer);

      auto ret = driver->semaphore_->Release(1, nullptr);
      assert_true(ret);
      additional_amount -= len;
    }
  }
  SDL_stack_free(data);
}

}  // namespace rex::audio::sdl
