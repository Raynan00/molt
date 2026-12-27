// Works without an API key: a scripted stand-in for the model, and a self-playing tour.
#pragma once
#include "molt/observer.hpp"

#include <functional>
#include <string>
#include <vector>

class Ui;

// Recognises a few habits (expenses, focus timers, hourly rates, to-dos) and answers with pre-written C++ in the same format
// an LLM would. Everything after that, compiling, health checks, swapping, is real.
molt::Model scripted_model();

// Types and clicks through the real input paths, waiting for each evolution to actually happen.
class Autoplay {
public:
    struct Keys { std::function<void(wchar_t)> type; };
    Autoplay(Ui& ui, Keys keys);
    bool step(double now);  // call every frame; false when finished
    void cancel();

private:
    using Step = std::function<bool(double elapsed)>;  // true when done
    void wait(double seconds);
    void until(std::function<bool()> ready, double at_most);
    void type(std::wstring text);
    void glide(std::function<bool(float& x, float& y)> target, double seconds);
    void click(std::string id);

    Ui& ui_;
    Keys keys_;
    std::vector<Step> steps_;
    size_t at_ = 0;
    double started_ = -1;
};
