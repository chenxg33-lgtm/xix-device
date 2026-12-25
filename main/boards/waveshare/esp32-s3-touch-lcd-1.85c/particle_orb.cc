#include "particle_orb.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
constexpr float kPi = 3.14159265f;

float Approach(float value, float target, float rate, float dt) {
    return value + (target - value) * (1.0f - std::exp(-rate * dt));
}

float Clamp01(float v) { return std::min(1.0f, std::max(0.0f, v)); }

inline uint16_t AddPixel(uint16_t dst, int r, int g, int b) {
    r += dst >> 11;
    g += (dst >> 5) & 0x3F;
    b += dst & 0x1F;
    return static_cast<uint16_t>((std::min(r, 31) << 11) | (std::min(g, 63) << 5) |
                                 std::min(b, 31));
}
}  // namespace

ParticleOrb::ParticleOrb(uint16_t* pixels, int size)
    : pixels_(pixels),
      size_(size),
      full_pixels_(pixels),
      full_size_(size),
      half_pixels_((size / 2) * (size / 2)) {
    particles_.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        // Fibonacci sphere: even coverage without storing a mesh.
        const float y = 1.0f - 2.0f * (i + 0.5f) / kCount;
        const float r = std::sqrt(1.0f - y * y);
        const float a = 2.39996323f * i;
        const float hash = std::sin(i * 12.9898f) * 43758.547f;
        const float unit = hash - std::floor(hash);
        particles_.push_back(
            {r * std::cos(a), y, r * std::sin(a), unit * 2 * kPi, unit * 2.0f - 1.0f});
    }
    for (int radius = kMinRadius; radius <= kMaxRadius; ++radius) {
        const int side = radius * 2 + 1;
        kernels_[radius].resize(side * side);
        for (int y = -radius; y <= radius; ++y) {
            for (int x = -radius; x <= radius; ++x) {
                const float d = std::sqrt(static_cast<float>(x * x + y * y)) / (radius + 0.5f);
                const float v = d >= 1.0f ? 0.0f : std::pow(1.0f - d, 1.8f);
                kernels_[radius][(y + radius) * side + x + radius] =
                    static_cast<uint8_t>(v * 255.0f);
            }
        }
    }
    for (int i = 0; i < 1024; ++i) {
        sine_[i] = std::sin(i * 2 * kPi / 1024);
    }
    for (int i = 0; i < 256; ++i) {
        // Indexed by squared distance, which avoids a square root per pixel.
        const float d = std::sqrt(i / 255.0f);
        glow_[i] = static_cast<uint8_t>(std::pow(1.0f - d, 1.7f) * 255.0f);
    }
}

// A table keeps thousands of evaluations per frame affordable.
float ParticleOrb::Sin(float a) const {
    return sine_[static_cast<int>(a * (1024.0f / (2 * kPi)) + 65536.0f) & 1023];
}

ParticleOrb::Color ParticleOrb::Mix(const Color& a, const Color& b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
}

void ParticleOrb::SetTouch(bool down, int x, int y) {
    touch_down_ = down;
    if (down) {
        touch_x_ = static_cast<float>(x);
        touch_y_ = static_cast<float>(y);
    }
}

void ParticleOrb::SetRingShares(float waiting, float doing, float stuck) {
    const float total = waiting + doing + stuck;
    shares_on_ = total > 0;
    if (shares_on_) {
        arcs_ = Arcs::kShares;
        shares_[0] = waiting / total;
        shares_[1] = doing / total;
        shares_[2] = stuck / total;
    }
}

void ParticleOrb::SetRingGauges(float a, float b, float c) {
    // Eases from the last reading; from zero when the page has just been opened.
    const float target[3] = {a, b, c};
    for (int i = 0; i < 3; ++i) {
        const float from = arcs_ == Arcs::kGauges ? shares_[i] : 0.0f;
        shares_[i] = from + (Clamp01(target[i]) - from) * 0.25f;
    }
    arcs_ = Arcs::kGauges;
    shares_on_ = true;
}

void ParticleOrb::SetRingMic(bool on) {
    arcs_ = on ? Arcs::kMicOn : Arcs::kMicOff;
    shares_on_ = true;
}

void ParticleOrb::ArcStyle(float fraction, float drift, Color& tint, float& glow) const {
    static constexpr float kGap = 0.008f;
    if (arcs_ == Arcs::kMicOff) {
        tint = {0.55f, 0.58f, 0.64f};
        glow = 0.30f + 0.05f * drift;
    } else if (arcs_ == Arcs::kMicOn) {
        tint = {0.35f, 0.84f, 0.55f};
        glow = 0.40f + 0.10f * drift;  // the loudness is added per particle
    } else if (arcs_ == Arcs::kGauges) {
        static constexpr Color kTints[3] = {
            {0.24f, 0.88f, 0.92f}, {0.36f, 0.58f, 1.0f}, {0.70f, 0.51f, 1.0f}};
        const int index = std::min(2, static_cast<int>(fraction * 3));
        const float along = (fraction * 3 - index - 3 * kGap) / (1 - 6 * kGap);
        tint = kTints[index];
        if (along < 0 || along > 1) {
            glow = 0;
        } else {
            const float lit = Clamp01((shares_[index] - along) * kCount / 3 * 0.25f + 0.5f);
            glow = 0.14f + 0.70f * lit * (shares_[index] > 0.005f ? 1.0f : 0.0f);
        }
    } else {
        const float first = shares_[0], second = first + shares_[1];
        tint = {0.94f, 0.69f, 0.29f};
        if (fraction >= second) {
            tint = {0.94f, 0.42f, 0.36f};
        } else if (fraction >= first) {
            tint = {0.36f, 0.58f, 1.0f};
        }
        bool gap = false;
        for (const float edge : {0.0f, first, second, 1.0f}) {
            gap |= std::fabs(fraction - edge) < kGap;
        }
        const bool whole = first > 0.99f || shares_[1] > 0.99f || shares_[2] > 0.99f;
        glow = gap && !whole ? 0.0f : 0.62f + 0.12f * drift;
    }
}

void ParticleOrb::Box::Add(int left, int top, int right, int bottom) {
    if (empty()) {
        *this = {left, top, right, bottom};
        return;
    }
    x1 = std::min(x1, left);
    y1 = std::min(y1, top);
    x2 = std::max(x2, right);
    y2 = std::max(y2, bottom);
}

ParticleOrb::Glow ParticleOrb::MakeGlow(float cx, float cy, float radius, const Color& color,
                                        float strength) const {
    const int r = static_cast<int>(radius);
    return {static_cast<int>(cx),
            static_cast<int>(cy),
            r,
            r * r,
            (255 << 12) / std::max(1, r * r),
            static_cast<int>(color.r * strength * 31 * 16),
            static_cast<int>(color.g * strength * 63 * 16),
            static_cast<int>(color.b * strength * 31 * 16)};
}

// Writes all glows in one pass over the cleared buffer. The gradients are smooth, so they are
// evaluated once per 2x2 block; the dithering stays per pixel. The buffer size is even.
void ParticleOrb::DrawGlows(const Glow* glows, int count) {
    // Ordered dithering hides RGB565 banding in the dark gradient.
    static const uint8_t kBayer[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
    Box box = {0, 0, -1, -1};
    for (int i = 0; i < count; ++i) {
        const Glow& glow = glows[i];
        box.Add(glow.x - glow.radius, glow.y - glow.radius, glow.x + glow.radius,
                glow.y + glow.radius);
    }
    box = {std::max(0, box.x1) & ~1, std::max(0, box.y1) & ~1, std::min(size_ - 1, box.x2),
           std::min(size_ - 1, box.y2)};
    if (box.empty()) {
        return;
    }
    drawn_.Add(box.x1, box.y1, std::min(size_ - 1, box.x2 | 1), std::min(size_ - 1, box.y2 | 1));
    for (int y = box.y1; y <= box.y2; y += 2) {
        for (int x = box.x1; x <= box.x2; x += 2) {
            int r = 0, g = 0, b = 0;
            for (int i = 0; i < count; ++i) {
                const Glow& glow = glows[i];
                const int dx = x - glow.x, dy = y - glow.y;
                const int d2 = dx * dx + dy * dy;
                if (d2 < glow.radius2) {
                    const int v = glow_[(d2 * glow.scale) >> 12];
                    r += glow.r * v;
                    g += glow.g * v;
                    b += glow.b * v;
                }
            }
            if ((r | g | b) == 0) {
                continue;
            }
            const uint8_t* bayer = kBayer + ((y & 3) << 2) + (x & 3);
            uint16_t* out = pixels_ + y * size_ + x;
            const int offsets[4] = {0, 1, size_, size_ + 1};
            const int cells[4] = {0, 1, 4, 5};
            for (int k = 0; k < 4; ++k) {
                const int dither = bayer[cells[k]] * 255;
                out[offsets[k]] = static_cast<uint16_t>((std::min((r + dither) >> 12, 31) << 11) |
                                                        (std::min((g + dither) >> 12, 63) << 5) |
                                                        std::min((b + dither) >> 12, 31));
            }
        }
    }
}

// Copies part of the half-size picture to the panel's buffer, every pixel twice in both directions.
void ParticleOrb::Enlarge(const Box& box) {
    constexpr int kMaxWidth = 180;
    uint32_t line[kMaxWidth];
    const int width = std::min(box.x2 - box.x1 + 1, kMaxWidth);
    for (int y = box.y1; y <= box.y2; ++y) {
        const uint16_t* from = half_pixels_.data() + y * (full_size_ / 2) + box.x1;
        for (int x = 0; x < width; ++x) {
            line[x] = from[x] * 0x10001u;
        }
        uint16_t* to = full_pixels_ + y * 2 * full_size_ + box.x1 * 2;
        std::memcpy(to, line, width * sizeof(uint32_t));
        std::memcpy(to + full_size_, line, width * sizeof(uint32_t));
    }
}

float ParticleOrb::Heard(float seconds_ago) const {
    const float at = std::max(0.0f, (seconds_ago + history_age_) / kHistoryStep);
    const int index = static_cast<int>(at);
    if (index >= kHistory - 1) {
        return history_[kHistory - 1];
    }
    return history_[index] + (history_[index + 1] - history_[index]) * (at - index);
}

// Half width of the untouched middle of a row while only the ring is drawn.
int ParticleOrb::RimInset(int y, float inner) const {
    inner *= size_ / 360.0f;
    const float dy = std::fabs(y - size_ * 0.5f);
    return dy >= inner ? 0 : static_cast<int>(std::sqrt(inner * inner - dy * dy));
}

// Erases what the last frame drew.
void ParticleOrb::Clear() {
    for (int y = drawn_.y1; y <= drawn_.y2; ++y) {
        uint16_t* row = pixels_ + y * size_;
        const int inset = was_rim_only_ ? RimInset(y, was_rim_inner_) : 0;
        if (inset == 0) {
            std::memset(row + drawn_.x1, 0, (drawn_.x2 - drawn_.x1 + 1) * sizeof(uint16_t));
        } else {
            const int side = size_ / 2 - inset;
            std::memset(row, 0, side * sizeof(uint16_t));
            std::memset(row + size_ - side, 0, side * sizeof(uint16_t));
        }
    }
}

void ParticleOrb::ForEachDirty(const std::function<void(int, int, int, int)>& report) const {
    if (dirty_.empty()) {
        return;
    }
    if (!rim_only_ || !was_rim_only_) {
        report(dirty_.x1, dirty_.y1, dirty_.x2, dirty_.y2);
        return;
    }
    // Bands that follow the circle. Few enough to fit LVGL's list of 32 areas.
    constexpr int kBands = 12;
    const float inner = std::min(rim_inner_, was_rim_inner_);
    for (int i = 0; i < kBands; ++i) {
        const int y1 = size_ * i / kBands, y2 = size_ * (i + 1) / kBands - 1;
        const int inset = std::min(RimInset(y1, inner), RimInset(y2, inner));
        if (inset == 0) {
            report(0, y1, size_ - 1, y2);
        } else {
            report(0, y1, size_ / 2 - inset, y2);
            report(size_ / 2 + inset - 1, y1, size_ - 1, y2);
        }
    }
}

void ParticleOrb::DrawParticle(float x, float y, int radius, const Color& color, float strength) {
    const int cx = static_cast<int>(std::lround(x));
    const int cy = static_cast<int>(std::lround(y));
    if (cx < radius || cy < radius || cx >= size_ - radius || cy >= size_ - radius) {
        return;
    }
    drawn_.Add(cx - radius, cy - radius, cx + radius, cy + radius);
    const int r = static_cast<int>(std::min(1.0f, color.r * strength) * 31);
    const int g = static_cast<int>(std::min(1.0f, color.g * strength) * 63);
    const int b = static_cast<int>(std::min(1.0f, color.b * strength) * 31);
    const uint8_t* kernel = kernels_[radius].data();
    for (int dy = -radius; dy <= radius; ++dy) {
        uint16_t* row = pixels_ + (cy + dy) * size_ + cx - radius;
        for (int dx = 0; dx <= radius * 2; ++dx) {
            const int v = *kernel++;
            if (v != 0) {
                row[dx] = AddPixel(row[dx], (r * v) >> 8, (g * v) >> 8, (b * v) >> 8);
            }
        }
    }
}

void ParticleOrb::Step(float dt) {
    dt = std::min(dt, 0.2f);
    time_ += dt;
    const bool ring = mode_ == Mode::kRing;
    gather_ = Approach(gather_, ring ? 0.0f : 1.0f, 5.0f, dt);
    // Fast attack and slower release read as speech rather than flicker.
    const float target = Clamp01(level_target_);
    level_ = Approach(level_, target, target > level_ ? 22.0f : 7.0f, dt);
    for (history_age_ += dt; history_age_ >= kHistoryStep; history_age_ -= kHistoryStep) {
        std::copy_backward(history_, history_ + kHistory - 1, history_ + kHistory);
        history_[0] = arcs_ == Arcs::kMicOn ? level_ : 0.0f;
    }
    fill_mix_ = Approach(fill_mix_, fill_target_ >= 0 ? 1.0f : 0.0f, 6.0f, dt);
    if (fill_target_ >= 0) {
        fill_ = Approach(std::max(0.0f, fill_), fill_target_, 6.0f, dt);
    }
    shares_mix_ = Approach(shares_mix_, shares_on_ ? 1.0f : 0.0f, 6.0f, dt);
    veil_ = Approach(veil_, veil_target_ > 0 ? 1.0f : 0.0f, veil_target_ > 0 ? 9.0f : 4.0f, dt);
    if (veil_target_ > 0) {
        veil_height_ = Approach(veil_height_, veil_target_, 8.0f, dt);
    }
    push_ = Approach(push_, touch_down_ ? 1.0f : 0.0f, touch_down_ ? 18.0f : 6.0f, dt);

    Color palette[3] = {{0.30f, 0.62f, 1.0f}, {0.42f, 0.42f, 1.0f}, {0.30f, 0.50f, 1.0f}};
    float spin = 0.5f;
    if (mode_ == Mode::kListening) {
        palette[0] = {0.10f, 0.95f, 1.0f};
        palette[1] = {0.15f, 0.40f, 1.0f};
        palette[2] = {0.20f, 1.0f, 0.75f};
    } else if (mode_ == Mode::kThinking) {
        palette[0] = {0.85f, 0.80f, 1.0f};
        palette[1] = {0.45f, 0.35f, 1.0f};
        palette[2] = {0.30f, 0.75f, 1.0f};
        spin = 2.6f;
    } else if (mode_ == Mode::kSpeaking) {
        palette[0] = {1.0f, 0.30f, 0.65f};
        palette[1] = {0.35f, 0.35f, 1.0f};
        palette[2] = {0.20f, 0.85f, 1.0f};
        spin = 0.9f;
    }
    const float blend = 1.0f - std::exp(-5.0f * dt);
    for (int i = 0; i < 3; ++i) {
        palette_[i] = Mix(palette_[i], palette[i], blend);
    }
    spin_ += dt * (spin + level_ * 1.6f);
    // A filled ring must stay put so that the lit arc is readable.
    ring_spin_ += dt * 0.05f * (1.0f - std::max(fill_mix_, shares_mix_));

    was_rim_only_ = rim_only_;
    was_rim_inner_ = rim_inner_;
    Clear();
    const Box erased = drawn_;
    drawn_ = {0, 0, -1, -1};
    // The finger pushes particles inwards, so the rim is only predictable without it.
    rim_only_ = ring && gather_ < 0.004f && push_ < 0.02f;
    if (rim_only_) {
        gather_ = 0;
    }
    const float mic_mix = arcs_ == Arcs::kMicOn ? shares_mix_ : 0.0f;
    rim_inner_ = mic_mix > 0.01f ? kRimInnerMic : kRimInner;
    const bool half = gather_ > 0.004f;
    const bool switched = half != (size_ != full_size_);
    if (switched) {
        // The buffer that is taken into use was erased when it was left, except for the
        // enlarged copy in the full one.
        pixels_ = half ? half_pixels_.data() : full_pixels_;
        size_ = half ? full_size_ / 2 : full_size_;
        std::memset(full_pixels_, 0, full_size_ * full_size_ * sizeof(uint16_t));
    }

    const float scale = size_ / 360.0f;
    const float center = size_ * 0.5f;
    const float orb_y = center;
    const float breathe = std::sin(time_ * 1.6f) * 0.03f;
    const float pulse = mode_ == Mode::kThinking ? 0.80f + 0.05f * std::sin(time_ * 6.0f) : 1.0f;
    const float orb_radius = 114.0f * scale * (pulse + breathe + level_ * 0.20f);
    // Three drifting lights inside the sphere; they spread and brighten with the voice.
    const float glow_strength =
        gather_ * gather_ * (0.32f + 0.42f * level_) * (1.0f - 0.50f * veil_);
    if (glow_strength > 0.01f) {
        Glow glows[3];
        for (int i = 0; i < 3; ++i) {
            const float a = time_ * (0.9f + 0.25f * i) * (i == 1 ? -1.0f : 1.0f) + i * 2.1f;
            const float reach = orb_radius * (0.30f + 0.22f * level_);
            glows[i] =
                MakeGlow(center + Sin(a + kPi / 2) * reach, orb_y + Sin(a * 1.3f) * reach * 0.8f,
                         orb_radius * (0.86f + 0.12f * Sin(time_ * 1.9f + i * 2.0f)), palette_[i],
                         glow_strength);
        }
        DrawGlows(glows, 3);
    }

    const float sin_spin = std::sin(spin_), cos_spin = std::cos(spin_);
    const float tilt = 0.45f + 0.2f * std::sin(time_ * 0.4f);
    const float sin_tilt = std::sin(tilt), cos_tilt = std::cos(tilt);
    const float wobble = 0.05f + 0.26f * level_;
    // The veil is applied per particle, far cheaper than blending a layer over the panel.
    const float veil_x = 1.0f / (138.0f * scale);
    const float veil_y = 1.0f / ((veil_height_ + 36.0f) * scale);
    const float push_radius = 62.0f * scale;

    for (int i = 0; i < kCount; ++i) {
        const Particle& p = particles_[i];

        // Sphere: rotate, then ripple the surface.
        const float ripple = Sin(p.x * 3.4f + time_ * 3.1f) * Sin(p.y * 4.1f - time_ * 2.3f) +
                             0.5f * Sin(p.z * 5.0f + time_ * 4.7f);
        // A few particles float off the surface like dust.
        const float stray = p.jitter > 0.7f ? (p.jitter - 0.7f) * (0.5f + 1.2f * level_) : 0.0f;
        const float radius = orb_radius * (1.0f + wobble * ripple + stray);
        const float x1 = p.x * cos_spin + p.z * sin_spin;
        const float z1 = p.z * cos_spin - p.x * sin_spin;
        const float y2 = p.y * cos_tilt - z1 * sin_tilt;
        const float depth = (p.y * sin_tilt + z1 * cos_tilt + 1.0f) * 0.5f;  // 0 back, 1 front
        const float perspective = 0.86f + 0.20f * depth;
        const float sphere_x = center + x1 * radius * perspective;
        const float sphere_y = orb_y + y2 * radius * perspective;

        // Ring: clockwise from the top, with a slow shimmer.
        const float fraction = (i + 0.5f) / kCount;
        const float angle = fraction * 2 * kPi + ring_spin_ - kPi / 2;
        const float drift = Sin(time_ * 0.9f + p.phase);
        // What the microphone heard, travelling from the top down both sides.
        float heard = 0;
        if (mic_mix > 0.01f) {
            const float along = 2.0f * std::min(fraction, 1.0f - fraction);
            heard = mic_mix * Heard(along * 1.0f) * (1.0f - 0.35f * along);
        }
        const float thrown = heard * (15.0f + 12.0f * p.jitter + 10.0f * Sin(p.phase * 5.0f));
        const float ring_radius = (164.0f + p.jitter * 5.0f * (1.0f - 0.5f * fill_mix_) +
                                   drift * 2.0f - std::max(0.0f, thrown)) *
                                  scale;
        const float ring_x = center + Sin(angle + kPi / 2) * ring_radius;
        const float ring_y = center + Sin(angle) * ring_radius;

        // Stagger the transition so particles stream in rather than jump together.
        const float t = Clamp01(gather_ * 1.35f - 0.35f * (p.jitter * 0.5f + 0.5f));
        const float ease = t * t * (3.0f - 2.0f * t);
        float x = ring_x + (sphere_x - ring_x) * ease;
        float y = ring_y + (sphere_y - ring_y) * ease;
        // Curved flight path.
        const float swirl = Sin(ease * kPi) * 26.0f * scale;
        x += -Sin(angle) * swirl;
        y += Sin(angle + kPi / 2) * swirl;

        if (push_ > 0.02f) {
            const float dx = x - touch_x_ * scale, dy = y - touch_y_ * scale;
            const float d2 = dx * dx + dy * dy;
            if (d2 < push_radius * push_radius) {
                const float d = std::sqrt(d2) + 0.01f;
                const float force = push_ * (1.0f - d / push_radius) * 30.0f * scale;
                x += dx / d * force;
                y += dy / d * force;
            }
        }

        const float wave = 0.5f + 0.5f * Sin(angle * 2.0f - time_ * 0.7f);
        const float free_glow = 0.20f + 0.60f * wave * wave + 0.10f * drift;
        const float lit = Clamp01((fill_ - fraction) * kCount * 0.25f + 0.5f);
        float ring_glow = free_glow * (1.0f - fill_mix_) + (0.12f + 1.0f * lit) * fill_mix_;
        Color share_tint = {0, 0, 0};
        if (shares_mix_ > 0.01f) {
            float share_glow = 0;
            ArcStyle(fraction, drift, share_tint, share_glow);
            ring_glow += (share_glow - ring_glow) * shares_mix_ + 0.70f * heard;
        }
        const float sphere_glow =
            (0.22f + 0.95f * depth * depth) * (0.75f + 0.45f * level_) * (1.0f + 0.35f * p.jitter);
        float strength = ring_glow + (sphere_glow - ring_glow) * ease;
        if (veil_ > 0.01f) {
            const float vx = (x - center) * veil_x, vy = (y - center) * veil_y;
            const float inside = Clamp01(1.0f - vx * vx - vy * vy);
            strength *= 1.0f - 0.88f * veil_ * inside * (2.0f - inside);
        }

        const float sphere_size = 1.6f + 1.9f * depth + 1.0f * level_ * depth;
        const float ring_size = 2.5f + 1.0f * p.jitter + 1.2f * heard;
        const int size = std::clamp(
            static_cast<int>(std::lround((ring_size + (sphere_size - ring_size) * ease) * scale)),
            kMinRadius, kMaxRadius);
        const float hue = Clamp01(0.5f + 0.5f * y2 + 0.25f * ripple);
        const Color tint = hue < 0.5f ? Mix(palette_[0], palette_[2], hue * 2.0f)
                                      : Mix(palette_[2], palette_[1], hue * 2.0f - 1.0f);
        const Color body = Mix(tint, {1.0f, 1.0f, 1.0f}, 0.35f * depth * ease);
        DrawParticle(x, y, size, Mix(body, share_tint, shares_mix_ * (1.0f - ease)), strength);
    }
    dirty_ = drawn_;
    if (!erased.empty() && !switched) {
        dirty_.Add(erased.x1, erased.y1, erased.x2, erased.y2);
    }
    if (half && !dirty_.empty()) {
        Enlarge(dirty_);
        dirty_ = {dirty_.x1 * 2, dirty_.y1 * 2, dirty_.x2 * 2 + 1, dirty_.y2 * 2 + 1};
    }
    if (switched) {
        dirty_ = {0, 0, full_size_ - 1, full_size_ - 1};
    }
}
