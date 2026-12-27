#include "voice.hpp"

#include "sound_library.hpp"

#include <windows.h>

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#endif
#include "c-api.h"
#ifdef __clang__
#pragma clang diagnostic pop
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr std::string_view api_version = "1.13.8";  // the one third_party/sherpa-onnx/c-api.h describes

fs::path folder() {
    wchar_t path[MAX_PATH];
    DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    return size && size < MAX_PATH ? fs::path(path) / "molt-voice" : fs::path();
}

// Loaded at run time, so Desk builds and runs without it.
struct Library {
#define MOLT_FUNCTIONS(use) use(GetVersionStr) use(CreateOnlineRecognizer) use(DestroyOnlineRecognizer) use(CreateOnlineStream) \
    use(DestroyOnlineStream) use(OnlineStreamAcceptWaveform) use(IsOnlineStreamReady) use(DecodeOnlineStream) use(GetOnlineStreamResult) \
    use(DestroyOnlineRecognizerResult) use(OnlineStreamReset) use(OnlineStreamInputFinished) use(OnlineStreamIsEndpoint)
#define MOLT_DECLARE(name) decltype(&::SherpaOnnx##name) name = nullptr;
    MOLT_FUNCTIONS(MOLT_DECLARE)
#undef MOLT_DECLARE

    void load(const fs::path& dir) {
        // Its own folder is searched first: Windows has an older onnxruntime.dll.
        HMODULE dll = LoadLibraryExW((dir / "engine/lib/sherpa-onnx-c-api.dll").make_preferred().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) throw std::runtime_error("The speech recogniser couldn't be loaded. Run tools\\setup-voice.ps1 again.");
        bool all = true;
#define MOLT_FIND(name) \
    name = reinterpret_cast<decltype(name)>(reinterpret_cast<void*>(GetProcAddress(dll, "SherpaOnnx" #name))); \
    all = all && name;
        MOLT_FUNCTIONS(MOLT_FIND)
#undef MOLT_FIND
#undef MOLT_FUNCTIONS
        if (!all || GetVersionStr() != api_version) throw std::runtime_error("The speech recogniser is another version. Run tools\\setup-voice.ps1 again.");
    }
};

struct Recording {
    unsigned rate = 16000;
    std::vector<float> samples;  // mono
};

Recording read_wav(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(in), {}};
    std::runtime_error bad(path.filename().string() + " isn't a 16-bit or float WAV file.");
    auto number = [&](size_t at, size_t size) {
        uint32_t v = 0;
        if (at + size > bytes.size()) throw bad;
        std::memcpy(&v, bytes.data() + at, size);
        return v;
    };
    if (bytes.size() < 12 || bytes.compare(0, 4, "RIFF") || bytes.compare(8, 4, "WAVE")) throw bad;
    Recording out;
    unsigned format = 0, channels = 0, bits = 0;
    for (size_t at = 12; at + 8 <= bytes.size();) {
        size_t size = number(at + 4, 4), body = at + 8;
        if (!bytes.compare(at, 4, "fmt ")) {
            format = number(body, 2);
            channels = number(body + 2, 2);
            out.rate = number(body + 4, 4);
            bits = number(body + 14, 2);
            if (format == 0xFFFE) format = number(body + 24, 2);  // the real one, in the extended header
        } else if (!bytes.compare(at, 4, "data")) {
            bool pcm = format == 1 && bits == 16;
            if ((!pcm && !(format == 3 && bits == 32)) || !channels || out.rate < 8000 || out.rate > 192000) throw bad;
            size_t width = bits / 8, frames = std::min(size, bytes.size() - body) / (width * channels);
            out.samples.resize(frames);
            for (size_t i = 0; i < frames * channels; ++i) {
                float v = 0;
                if (pcm) {
                    int16_t s;
                    std::memcpy(&s, bytes.data() + body + i * width, width);
                    v = float(s) / 32768;
                } else std::memcpy(&v, bytes.data() + body + i * width, width);
                out.samples[i / channels] += v / float(channels);
            }
            return out;
        }
        at = body + size + (size & 1);
    }
    throw bad;
}

}  // namespace

struct Voice::Engine {
    Callbacks callbacks;
    Library library;
    const SherpaOnnxOnlineRecognizer* recognizer = nullptr;
    std::atomic<bool> ready{false};
    std::atomic<float> level{0};

    std::mutex mutex;  // for these
    std::condition_variable_any wake;
    bool wanted = false, preparing = false;
    int session = 0;
    fs::path source;

    std::mutex sound_mutex;
    std::vector<float> heard;  // under sound_mutex: not yet recognised
    Recording playing;         // only changes while no device is open
    std::atomic<size_t> played{0};

    std::jthread thread;

    explicit Engine(Callbacks c) : callbacks(std::move(c)) {
        thread = std::jthread([this](std::stop_token stop) { run(stop); });
    }
    ~Engine() {
        thread.request_stop();
        thread.join();
        if (recognizer) library.DestroyOnlineRecognizer(recognizer);
    }

    void run(std::stop_token stop) {
        std::unique_lock lock(mutex);
        while (wake.wait(lock, stop, [&] { return wanted || preparing; })) {
            if (stop.stop_requested()) return;
            bool listening = wanted;
            int id = session;
            fs::path file = source;
            preparing = false;
            lock.unlock();
            std::string problem;
            try {
                if (listening) listen(stop, id, file);
                else load();
            } catch (const std::exception& e) { problem = e.what(); }
            level = 0;
            lock.lock();
            if (session == id && listening) wanted = false;  // else start() was called again meanwhile
            lock.unlock();
            if (!problem.empty()) callbacks.on_problem(id, problem);
            else if (listening) callbacks.on_stopped(id);
            lock.lock();
        }
    }

    void load() {
        if (recognizer) return;
        fs::path dir = folder();
        if (!library.CreateOnlineRecognizer) library.load(dir);
        auto file = [&](const char* name) { return (dir / "model" / name).make_preferred().string(); };
        std::string encoder = file("encoder.int8.onnx"), decoder = file("decoder.int8.onnx"), joiner = file("joiner.int8.onnx"), tokens = file("tokens.txt");
        SherpaOnnxOnlineRecognizerConfig config{};
        config.feat_config.sample_rate = 16000;
        config.feat_config.feature_dim = 80;
        config.model_config.transducer.encoder = encoder.c_str();
        config.model_config.transducer.decoder = decoder.c_str();
        config.model_config.transducer.joiner = joiner.c_str();
        config.model_config.tokens = tokens.c_str();
        config.model_config.num_threads = 4;
        config.model_config.provider = "cpu";
        config.decoding_method = "greedy_search";
        config.enable_endpoint = 1;
        config.rule1_min_trailing_silence = 2.4f;
        config.rule2_min_trailing_silence = 0.9f;  // a shorter pause may only be a breath
        config.rule3_min_utterance_length = 30;
        recognizer = library.CreateOnlineRecognizer(&config);
        if (!recognizer) throw std::runtime_error("The speech model couldn't be loaded. Run tools\\setup-voice.ps1 again.");
        ready = true;
    }

    void hear(const float* sound, size_t count) {
        float loudest = 0;
        for (size_t i = 0; i < count; ++i) loudest = std::max(loudest, std::fabs(sound[i]));
        level = std::max(loudest, level.load() * 0.85f);
        std::lock_guard lock(sound_mutex);
        heard.insert(heard.end(), sound, sound + count);
    }
    static void microphone(ma_device* device, void*, const void* in, ma_uint32 frames) {
        static_cast<Engine*>(device->pUserData)->hear(static_cast<const float*>(in), frames);
    }
    static void speaker(ma_device* device, void* out, const void*, ma_uint32 frames) {
        auto& e = *static_cast<Engine*>(device->pUserData);
        auto* to = static_cast<float*>(out);  // all zeros so far
        size_t from = e.played, count = std::min<size_t>(frames, e.playing.samples.size() - from);
        std::copy_n(e.playing.samples.data() + from, count, to);
        e.hear(to, frames);  // and the silence after it, so the last line ends the way it would live
        e.played = from + count;
    }

    struct Device {
        ma_device device{};
        bool open = false;
        void close() { if (std::exchange(open, false)) ma_device_uninit(&device); }
        ~Device() { close(); }
    };

    void listen(const std::stop_token& stop, int id, const fs::path& file) {
        bool recorded = !file.empty();
        if (recorded) load();  // before it plays. Live, what is said while the model loads is kept.
        playing = recorded ? read_wav(file) : Recording{};
        played = 0;
        { std::lock_guard lock(sound_mutex); heard.clear(); }

        Device device;
        ma_device_config config = ma_device_config_init(recorded ? ma_device_type_playback : ma_device_type_capture);
        (recorded ? config.playback.format : config.capture.format) = ma_format_f32;
        (recorded ? config.playback.channels : config.capture.channels) = 1;
        config.sampleRate = playing.rate;
        config.periodSizeInMilliseconds = 20;
        config.pUserData = this;
        config.dataCallback = recorded ? speaker : microphone;
        device.open = ma_device_init(nullptr, &config, &device.device) == MA_SUCCESS;
        if (!device.open || ma_device_start(&device.device) != MA_SUCCESS)
            throw std::runtime_error(recorded ? "The recording couldn't be played." : "There is no microphone to listen to. Check Settings > Privacy & security > Microphone.");
        load();

        std::unique_ptr<const SherpaOnnxOnlineStream, decltype(library.DestroyOnlineStream)> stream(library.CreateOnlineStream(recognizer), library.DestroyOnlineStream);
        auto decode = [&] { while (library.IsOnlineStreamReady(recognizer, stream.get())) library.DecodeOnlineStream(recognizer, stream.get()); };
        auto feed = [&](const std::vector<float>& sound) {
            library.OnlineStreamAcceptWaveform(stream.get(), int(playing.rate), sound.data(), int(sound.size()));
            decode();
        };
        std::string before;
        auto report = [&](bool finished) {
            auto* result = library.GetOnlineStreamResult(recognizer, stream.get());
            std::string text = result && result->text ? result->text : "";
            if (result) library.DestroyOnlineRecognizerResult(result);
            if (finished ? !text.empty() || !before.empty() : text != before) callbacks.on_text(id, text, finished);
            before = finished ? "" : text;
        };

        const std::vector<float> quiet(playing.rate / 2);  // it misses words that come before any silence
        std::vector<float> sound;
        feed(quiet);
        for (bool ending = false; !ending;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            { std::lock_guard lock(mutex); ending = stop.stop_requested() || !wanted || session != id; }
            if (ending) device.close();
            sound.clear();
            { std::lock_guard lock(sound_mutex); sound.swap(heard); }
            if (!sound.empty()) feed(sound);
            if (ending) break;
            report(false);
            if (!library.OnlineStreamIsEndpoint(recognizer, stream.get())) continue;
            report(true);
            library.OnlineStreamReset(recognizer, stream.get());
            if (recorded && played >= playing.samples.size()) return;
            feed(quiet);
        }
        feed(std::vector<float>(playing.rate));  // so it settles on the last word
        library.OnlineStreamInputFinished(stream.get());
        decode();
        report(true);
    }
};

Voice::Voice(Callbacks callbacks) : engine_(std::make_unique<Engine>(std::move(callbacks))) {}
Voice::~Voice() = default;

bool Voice::installed() {
    std::error_code ignored;
    return fs::exists(folder() / "engine/.complete", ignored) && fs::exists(folder() / "model/.complete", ignored);
}
void Voice::prepare() {
    { std::lock_guard lock(engine_->mutex); engine_->preparing = true; }
    engine_->wake.notify_one();
}
int Voice::start(const fs::path& recording) {
    int id;
    {
        std::lock_guard lock(engine_->mutex);
        engine_->wanted = true;
        engine_->source = recording;
        id = ++engine_->session;
    }
    engine_->wake.notify_one();
    return id;
}
void Voice::stop() {
    std::lock_guard lock(engine_->mutex);
    engine_->wanted = false;
}
bool Voice::ready() const { return engine_->ready; }
float Voice::level() const { return std::clamp(engine_->level.load() * 1.6f, 0.f, 1.f); }
