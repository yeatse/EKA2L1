/*
 * Copyright (c) 2020 EKA2L1 Team.
 * 
 * This file is part of EKA2L1 project.
 * 
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */

#include <common/log.h>
#include <common/platform.h>
#include <drivers/audio/backend/cubeb/audio_cubeb.h>
#include <drivers/audio/backend/cubeb/stream_cubeb.h>
#include <drivers/audio/backend/baeplat_impl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#if EKA2L1_PLATFORM(WIN32)
#include <objbase.h>
#elif EKA2L1_PLATFORM(ANDROID)
#include <common/android/audio.h>
#endif

namespace eka2l1::drivers {
    // A microphone for unattended tests: EKA2L1_MIC_TONE=HZ records a tone that swells
    // from silence to full scale every two seconds. The real input is never opened.
    struct tone_input_stream : public audio_input_stream {
    private:
        data_callback callback_;
        double frequency_;
        std::atomic<bool> running_{ false };
        std::atomic<std::uint64_t> frames_{ 0 };
        std::thread thread_;

        void run() {
            const std::size_t count = sample_rate_ / 100;
            std::vector<std::int16_t> buffer(count * channels_);
            auto next = std::chrono::steady_clock::now();
            while (running_) {
                for (std::size_t i = 0; i < count; i++) {
                    const double time = static_cast<double>(frames_ + i) / sample_rate_;
                    const double level = std::fmod(time, 2.0) / 2.0;
                    const auto sample = static_cast<std::int16_t>(32000.0 * level * std::sin(6.283185307179586 * frequency_ * time));
                    std::fill_n(buffer.begin() + i * channels_, channels_, sample);
                }
                callback_(buffer.data(), count);
                frames_ += count;
                next += std::chrono::milliseconds(10);
                std::this_thread::sleep_until(next);
            }
        }

    public:
        explicit tone_input_stream(audio_driver *driver, const std::uint32_t sample_rate, const std::uint8_t channels,
            data_callback callback, const double frequency)
            : audio_input_stream(driver, sample_rate, channels)
            , callback_(std::move(callback))
            , frequency_(frequency) {
        }

        ~tone_input_stream() override {
            stop();
        }

        bool start() override {
            if (!running_.exchange(true)) {
                thread_ = std::thread([this] { run(); });
            }
            return true;
        }

        bool stop() override {
            running_ = false;
            if (thread_.joinable()) {
                thread_.join();
            }
            return true;
        }

        bool is_recording() override {
            return running_;
        }

        bool current_frame_position(std::uint64_t *pos) override {
            *pos = frames_;
            return true;
        }
    };

    static void cubeb_log_redirector(const char *fmt, ...) {
        char message[512];

        va_list args;
        va_start(args, fmt);
        std::vsnprintf(message, sizeof(message), fmt, args);
        va_end(args);

        LOG_INFO(DRIVER_AUD, "cubeb: {}", message);
    }

    cubeb_audio_driver::cubeb_audio_driver(const std::uint32_t initial_master_volume, const player_type preferred_midi_backend)
        : audio_driver(initial_master_volume, preferred_midi_backend)
        , context_(nullptr)
        , init_(false) {
        // Fails harmlessly if another driver instance already registered it; cubeb_destroy unregisters it.
        cubeb_set_log_callback(CUBEB_LOG_NORMAL, cubeb_log_redirector);

        if (cubeb_init(&context_, "EKA2L1 Audio Driver", nullptr) != CUBEB_OK) {
            LOG_CRITICAL(DRIVER_AUD, "Can't initialize Cubeb audio driver!");
            return;
        }

        LOG_INFO(DRIVER_AUD, "Cubeb audio driver initialized with the {} backend", cubeb_get_backend_id(context_));
        init_ = true;
    }

    cubeb_audio_driver::~cubeb_audio_driver() {
        BAE_DriverDeactivated(this);
        
        if (context_) {
            cubeb_destroy(context_);
        }
    }

    std::uint32_t cubeb_audio_driver::native_sample_rate() {
        std::uint32_t preferred_rate = 0;

#ifdef EKA2L1_PLATFORM_ANDROID
        preferred_rate = 48000;
#else
        const auto result = cubeb_get_preferred_sample_rate(context_, &preferred_rate);

        if (result != CUBEB_OK) {
            return 0;
        }
#endif

        return preferred_rate;
    }

    std::unique_ptr<audio_output_stream> cubeb_audio_driver::new_output_stream(const std::uint32_t sample_rate,
        const std::uint8_t channels, data_callback callback) {
        if (!init_) {
            return nullptr;
        }

        return std::make_unique<cubeb_audio_output_stream>(this, context_, sample_rate, channels, callback);
    }

    std::unique_ptr<audio_input_stream> cubeb_audio_driver::new_input_stream(const std::uint32_t sample_rate,
        const std::uint8_t channels, data_callback callback) {
        if (!init_) {
            return nullptr;
        }

#if EKA2L1_PLATFORM(ANDROID)
        // If it does not work, just try our luck... ;D
        common::android::prepare_audio_record();
#endif

        if (const char *tone = std::getenv("EKA2L1_MIC_TONE")) {
            return std::make_unique<tone_input_stream>(this, sample_rate, channels, callback, std::atof(tone));
        }

        return std::make_unique<cubeb_audio_input_stream>(this, context_, sample_rate, channels, callback);
    }
};
