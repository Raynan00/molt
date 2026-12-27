// Four quiet sounds, synthesised on the fly. No assets.
#pragma once
#include <memory>

enum class Sound {
    chime,  // something evolved: two warm notes
    tick,   // a button, a checkbox, a detent: a soft 12 ms click
    pop,    // undo or rollback: a tone falling away
    bell,   // a timer ran out
};

// One sample of `sound`, `t` seconds in. Pure, so it can be tested without a sound card.
float synthesize(Sound sound, double t);
double duration(Sound sound);

class Audio {
public:
    Audio();  // returns at once; the device opens in the background, and staying silent is fine if it can't
    ~Audio();
    void play(Sound sound);  // UI thread only
    bool muted = false;

private:
    struct Device;
    std::unique_ptr<Device> device_;
};
