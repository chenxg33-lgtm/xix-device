#ifndef PARTICLE_ORB_H
#define PARTICLE_ORB_H

#include <cstdint>
#include <functional>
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
    // Three equal arcs, each lit up to its fraction: processor, memory and graphics load.
    void SetRingGauges(float a, float b, float c);
    // The whole ring in one colour. Grey when the microphone is off. Green when it is on, and what
    // it hears runs down both sides from the top, throwing the particles inwards as it passes.
    void SetRingMic(bool on);
    // Dims the middle of the scene so that text on top stays readable: half height of the text
    // block in pixels, 0 to lift the veil.
    void SetVeil(float half_height) { veil_target_ = half_height; }
    // Particles make way for the finger.
    void SetTouch(bool down, int x, int y);

    // Advances the animation by dt seconds and redraws what changed.
    void Step(float dt);
    // Reports the rectangles (inclusive) that the last Step touched. At rest that is only the
    // rim, which is far cheaper to send to the panel than the whole buffer.
    void ForEachDirty(const std::function<void(int x1, int y1, int x2, int y2)>& report) const;

private:
    static constexpr int kCount = 560;
    static constexpr int kMinRadius = 1;
    static constexpr int kMaxRadius = 6;
    static constexpr float kRimInner = 148;
    static constexpr float kRimInnerMic = 112;
    static constexpr int kHistory = 40;
    static constexpr float kHistoryStep = 0.03f;  // seconds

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
    struct Glow {
        int x, y, radius, radius2, scale, r, g, b;
    };
    struct Box {
        int x1, y1, x2, y2;
        bool empty() const { return x1 > x2 || y1 > y2; }
        void Add(int left, int top, int right, int bottom);
    };
    Glow MakeGlow(float cx, float cy, float radius, const Color& color, float strength) const;
    void DrawGlows(const Glow* glows, int count);
    int RimInset(int y, float inner) const;
    void Clear();
    void DrawParticle(float x, float y, int radius, const Color& color, float strength);

    void Enlarge(const Box& box);

    // What is being drawn into. The sphere covers most of the panel, so it is drawn at half the
    // resolution and enlarged, which is about three times faster; the thin ring stays sharp.
    uint16_t* pixels_;
    int size_;
    uint16_t* const full_pixels_;
    const int full_size_;
    std::vector<uint16_t> half_pixels_;
    std::vector<Particle> particles_;
    std::vector<uint8_t> kernels_[kMaxRadius + 1];
    uint8_t glow_[256];
    float sine_[1024];

    // Drawn by the last frame, and by the one before it, which has to be erased.
    Box drawn_ = {0, 0, -1, -1};
    Box dirty_ = {0, 0, -1, -1};
    // Radius on the 360 px panel inside of which the ring draws nothing: this frame, last frame.
    float rim_inner_ = kRimInner;
    float was_rim_inner_ = kRimInner;
    bool rim_only_ = false;
    bool was_rim_only_ = false;

    Mode mode_ = Mode::kRing;
    float time_ = 0;
    float spin_ = 0;
    float ring_spin_ = 0;
    float gather_ = 0;  // 0 ring, 1 sphere
    float level_ = 0;
    float level_target_ = 0;
    // Loudness of the last moments, newest first, for the ring of the microphone.
    float Heard(float seconds_ago) const;
    float history_[kHistory] = {};
    float history_age_ = 0;
    float fill_ = -1;
    float fill_target_ = -1;
    float fill_mix_ = 0;
    float shares_[3] = {};
    float shares_mix_ = 0;
    enum class Arcs { kNone, kShares, kGauges, kMicOff, kMicOn };
    void ArcStyle(float fraction, float drift, Color& tint, float& glow) const;
    Arcs arcs_ = Arcs::kNone;  // drawn, also while fading out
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
