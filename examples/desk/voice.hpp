// Dictation, on this computer: a streaming speech recogniser that reports words while they are still being said.
// Sound is never saved or sent anywhere. The recogniser is optional: tools/setup-voice.ps1 fetches it.
#pragma once
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

class Voice {
public:
    // Called on a background thread. `session` is what start() returned.
    struct Callbacks {
        std::function<void(int session, std::string said, bool finished)> on_text;  // the sentence so far
        std::function<void(int session)> on_stopped;
        std::function<void(int session, std::string problem)> on_problem;           // it has stopped too
    };
    explicit Voice(Callbacks callbacks);
    ~Voice();

    static bool installed();
    void prepare();  // load the recogniser now rather than at the first start(); takes a second or two

    // Listens to the microphone; or plays a WAV file and listens to that, until it ends.
    int start(const std::filesystem::path& recording = {});
    void stop();          // finishes the last words, then calls on_stopped
    bool ready() const;   // the recogniser is loaded
    float level() const;  // how loud it is right now, 0 to 1

private:
    struct Engine;
    std::unique_ptr<Engine> engine_;
};
