// Damped springs. Retargeting keeps the velocity, so every animation can be interrupted.
#pragma once
#include <cmath>
#include <map>
#include <string>

struct SpringConfig { float stiffness, damping; };
constexpr SpringConfig snappy{500, 45};  // buttons, toggles, hover: critically damped
constexpr SpringConfig gentle{210, 26};  // cards and panels: slower, with a hint of overshoot

struct Spring {
    float value = 0, velocity = 0;
    void step(float target, SpringConfig config, float dt) {
        for (float left = dt; left > 0; left -= 0.002f) {
            float h = std::fmin(left, 0.002f);
            velocity += (config.stiffness * (target - value) - config.damping * velocity) * h;
            value += velocity * h;
        }
    }
    bool settled(float target, float epsilon) const { return std::fabs(target - value) < epsilon && std::fabs(velocity) < epsilon * 10; }
};

// Springs by name. Asking for one each frame is what keeps it alive.
class Springs {
public:
    bool reduced = false;  // the user has turned animations off in Windows: jump straight to the target

    void begin(float dt) {
        std::erase_if(items_, [&](auto& item) { return item.second.frame != frame_; });
        ++frame_;
        dt_ = dt;
        moving_ = false;
    }
    float to(const std::string& name, float target, SpringConfig config = snappy, float from = NAN) {
        auto [it, fresh] = items_.try_emplace(name);
        auto& [spring, frame, epsilon] = it->second;
        if (fresh) spring.value = std::isnan(from) ? target : from;
        if (std::fabs(target) > 4) epsilon = 0.05f;  // it's in pixels, not a fraction
        if (frame != frame_) spring.step(target, config, dt_);
        frame = frame_;
        if (reduced || spring.settled(target, epsilon)) spring = {target, 0};
        else moving_ = true;
        return spring.value;
    }
    void kick(const std::string& name, float velocity) {
        if (auto it = items_.find(name); it != items_.end()) it->second.spring.velocity += velocity;
    }
    bool moving() const { return moving_; }

private:
    struct Item { Spring spring; unsigned frame = 0; float epsilon = 0.002f; };
    std::map<std::string, Item> items_;
    unsigned frame_ = 0;
    float dt_ = 0;
    bool moving_ = false;
};
