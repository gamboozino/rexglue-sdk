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

#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <queue>
#include <stack>

#include <rex/audio/audio_driver.h>
#include <rex/thread.h>

#include <SDL3/SDL.h>

namespace rex::audio::sdl {

// Guards SDL_InitSubSystem/SDL_QuitSubSystem(SDL_INIT_AUDIO), driver hints and
// stream opening across threads (the game's audio recovery and host movies).
std::mutex& AudioSubsystemMutex();

class SDLAudioDriver : public AudioDriver {
 public:
  SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore);
  ~SDLAudioDriver() override;

  bool Initialize();
  void SubmitFrame(uint32_t frame_ptr) override;
  void Shutdown();

 protected:
  static void SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                          int total_amount);

  void NoteCallback();
  bool OpenStream();
  void Recover();

  // The output asking for frames far faster than they play, for seconds on end: set by the
  // callback, acted on by SubmitFrame (the game's audio thread), never in the callback itself.
  std::atomic<bool> runaway_{false};
  std::atomic<uint32_t> recoveries_{0};
  uint32_t blocked_reopens_ = 0;  // same-driver reopens while another holder keeps SDL audio open
  std::mutex stream_mutex_ = {};

  rex::thread::Semaphore* semaphore_ = nullptr;

  SDL_AudioStream* sdl_stream_ = nullptr;
  bool sdl_initialized_ = false;
  uint8_t sdl_device_channels_ = 0;

  static const uint32_t frame_frequency_ = 48000;
  static const uint32_t frame_channels_ = 6;
  static const uint32_t channel_samples_ = 256;
  static const uint32_t frame_samples_ = frame_channels_ * channel_samples_;
  static const uint32_t frame_size_ = sizeof(float) * frame_samples_;
  std::queue<float*> frames_queued_ = {};
  std::stack<float*> frames_unused_ = {};
  std::mutex frames_mutex_ = {};

  // Output health, touched only by the SDL callback thread (NoteCallback).
  bool started_ = false;
  uint32_t late_frames_ = 0;
  uint32_t max_queued_ = 0;
  uint32_t frames_served_ = 0;  // (real and silent, since the last report)
  uint32_t runaway_seconds_ = 0;
  std::chrono::steady_clock::time_point first_callback_ = {};
  std::chrono::steady_clock::time_point last_callback_ = {};
  std::chrono::steady_clock::time_point last_report_ = {};
  std::chrono::steady_clock::duration max_gap_ = {};
};

}  // namespace rex::audio::sdl
