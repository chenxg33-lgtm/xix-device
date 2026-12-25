#ifndef PARTICLE_ORB_H
#define PARTICLE_ORB_H

#include <cstdint>
#include <vector>

// Software particle renderer for a square RGB565 buffer. Has no ESP-IDF or LVGL dependency, so
// the animation can be previewed on a host.
//
// At rest the particles form a thin ring along the rim; during a conversation they gather into
// a sphere that deforms with the audio level.
class ParticleOrb {
public:
    enum class Mode { kRing, kListening, kThinking, kSpeaking };

    ParticleOrb(uint16_t* pixels, int size);

    void SetMode(Mode mode) { mode_ = mode; }
    // Audio loudness, 0..1. Smoothed internally.
    void SetLevel(float level) { level_target_ = level; }
    // Lights the ring clockwise from the top up to this fraction. Negative: free-running ring.
    void SetRingFill(float fill) { fill_target_ = fill; }
    // Splits the lit ring into needs-you, in-progress and stuck shares. All zero: off.
    void SetRingShares(float waiting, float doing, float stuck);
    // Dims the middle of the scene so that text on top stays readable: half height of the text
    // block in pixels, 0 to lift the veil.
    void SetVeil(float half_height) { veil_target_ = half_height; }
    // Particles make way for the finger.
    void SetTouch(bool down, int x, int y);

    // Advances the animation by dt seconds and redraws the whole buffer.
    void Step(float dt);

private:
    static constexpr int kCount = 560;
    static constexpr int kMinRadius = 2;
    static constexpr int kMaxRadius = 6;

    struct Color {
        float r, g, b;
    };
    struct Particle {
        float x, y, z;  // unit sphere
        float phase;    // 0..2pi
        float jitter;   // -1..1
    };

    float Sin(float a) const;
    static Color Mix(const Color& a, const Color& b, float t);
    void DrawGlow(float cx, float cy, float radius, const Color& color, float strength);
    void DrawParticle(float x, float y, int radius, const Color& color, float strength);

    uint16_t* pixels_;
    int size_;
    std::vector<Particle> particles_;
    std::vector<uint8_t> kernels_[kMaxRadius + 1];
    uint8_t glow_[256];
    float sine_[1024];

    Mode mode_ = Mode::kRing;
    float time_ = 0;
    float spin_ = 0;
    float ring_spin_ = 0;
    float gather_ = 0;  // 0 ring, 1 sphere
    float level_ = 0;
    float level_target_ = 0;
    float fill_ = -1;
    float fill_target_ = -1;
    float fill_mix_ = 0;
    float shares_[3] = {};
    float shares_mix_ = 0;
    bool shares_on_ = false;
    float veil_ = 0;
    float veil_height_ = 40;
    float veil_target_ = 0;
    float push_ = 0;
    bool touch_down_ = false;
    float touch_x_ = 0;
    float touch_y_ = 0;
    Color palette_[3] = {{0.30f, 0.62f, 1.0f}, {0.42f, 0.42f, 1.0f}, {0.30f, 0.50f, 1.0f}};
};

#endif
