#include "audio.hpp"

#define MINIAUDIO_IMPLEMENTATION
#include "sound_library.hpp"

#include <atomic>
#include <cmath>
#include <numbers>
#include <thread>

namespace {

constexpr double tau = 2 * std::numbers::pi;
constexpr int rate = 48000;

double attack(double t, double seconds) { return t >= seconds ? 1 : 0.5 - 0.5 * std::cos(std::numbers::pi * t / seconds); }

// A soft sine with a little second harmonic, dying away exponentially.
double note(double t, double hz, double decay) {
    if (t < 0) return 0;
    return attack(t, 0.008) * std::exp(-t / decay) * (std::sin(tau * hz * t) + 0.18 * std::exp(-t / (decay * 0.4)) * std::sin(tau * 2 * hz * t));
}

double value(Sound sound, double t) {
    switch (sound) {
    case Sound::chime: return 0.085 * note(t, 587.33, 0.20) + 0.075 * note(t - 0.085, 880.00, 0.28);
    // Two damped resonances struck at once: a wooden click rather than a beep.
    case Sound::tick: return attack(t, 0.0008) * std::exp(-t / 0.0024) * (0.07 * std::sin(tau * 1650 * t) + 0.045 * std::sin(tau * 2710 * t + 0.6));
    case Sound::pop: {
        double phase = 190 * t + (430 - 190) * 0.045 * (1 - std::exp(-t / 0.045));  // 430 Hz falling to 190
        return 0.13 * attack(t, 0.004) * std::exp(-t / 0.055) * std::sin(tau * phase);
    }
    case Sound::bell:
        return 0.07 * attack(t, 0.004) * (std::exp(-t / 0.75) * std::sin(tau * 784 * t) + 0.42 * std::exp(-t / 0.42) * std::sin(tau * 1568 * t) +
                                          0.20 * std::exp(-t / 0.22) * std::sin(tau * 784 * 2.76 * t) + 0.10 * std::exp(-t / 0.10) * std::sin(tau * 784 * 5.40 * t));
    }
    return 0;
}

}  // namespace

double duration(Sound sound) {
    switch (sound) {
    case Sound::chime: return 1.4;
    case Sound::tick: return 0.015;
    case Sound::pop: return 0.32;
    case Sound::bell: return 3.2;
    }
    return 0;
}

float synthesize(Sound sound, double t) {
    double end = duration(sound);
    if (t < 0 || t >= end) return 0;
    double tail = std::fmin(1, (end - t) / (end * 0.15));  // ends on exactly zero
    return float(value(sound, t) * tail);
}

struct Audio::Device {
    struct Voice { Sound sound{}; long long at = -1; };
    // One writer (the UI thread), one reader (the audio thread).
    std::atomic<Sound> queue[16]{};
    std::atomic<unsigned> written{0};
    unsigned read = 0;
    Voice voices[12];

    ma_device device{};
    std::atomic<bool> open{false};
    std::thread opener;

    void mix(float* out, unsigned frames) {  // miniaudio hands us silence to add to
        for (unsigned w = written.load(std::memory_order_acquire); read != w; ++read) {
            Voice* oldest = &voices[0];
            for (auto& v : voices) {
                if (v.at < 0) { oldest = &v; break; }
                if (v.at > oldest->at) oldest = &v;
            }
            *oldest = {queue[read % 16].load(std::memory_order_relaxed), 0};
        }
        for (auto& v : voices) {
            if (v.at < 0) continue;
            for (unsigned i = 0; i < frames; ++i) {
                float s = synthesize(v.sound, double(v.at++) / rate);
                out[i * 2] += s;
                out[i * 2 + 1] += s;
            }
            if (double(v.at) / rate > duration(v.sound)) v.at = -1;
        }
    }
};

Audio::Audio() : device_(std::make_unique<Device>()) {
    device_->opener = std::thread([d = device_.get()] {
        ma_device_config config = ma_device_config_init(ma_device_type_playback);
        config.playback.format = ma_format_f32;
        config.playback.channels = 2;
        config.sampleRate = rate;
        config.periodSizeInMilliseconds = 10;
        config.pUserData = d;
        config.dataCallback = [](ma_device* device, void* out, const void*, ma_uint32 frames) {
            static_cast<Device*>(device->pUserData)->mix(static_cast<float*>(out), frames);
        };
        if (ma_device_init(nullptr, &config, &d->device) != MA_SUCCESS) return;
        d->open = true;
        ma_device_start(&d->device);
    });
}

Audio::~Audio() {
    device_->opener.join();
    if (device_->open) ma_device_uninit(&device_->device);
}

void Audio::play(Sound sound) {
    if (muted || !device_->open) return;
    unsigned w = device_->written.load(std::memory_order_relaxed);
    device_->queue[w % 16].store(sound, std::memory_order_relaxed);
    device_->written.store(w + 1, std::memory_order_release);
}
