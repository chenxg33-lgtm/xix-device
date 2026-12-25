#include "wake_net.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
constexpr float kPi = 3.14159265358979f;
constexpr float kRate = 16000;
constexpr float kLowHz = 80, kHighHz = 7600;
constexpr float kPowerFloor = 1e4f;
// The floor of every band falls quickly and rises slowly, so speech stands out from it.
constexpr float kFloorRise = 0.01f, kFloorFall = 0.1f;
constexpr uint32_t kMagic = 0x314E5758;  // "XWN1"
constexpr uint32_t kMaxWidth = 256, kMaxKernel = 64, kMaxLayers = 32;

float ToMel(float hz) { return 2595 * std::log10(1 + hz / 700); }
float ToHz(float mel) { return 700 * (std::pow(10.0f, mel / 2595) - 1); }
}  // namespace

// File: magic, layer count, threshold; then per layer kind, inputs, outputs, kernel, scales,
// biases and weights, padded to four bytes. Little endian.
bool WakeNet::Load(const uint8_t* model, size_t size) {
    layers_.clear();
    const uint8_t* at = model;
    size_t left = size;
    const auto take = [&](size_t bytes) -> const uint8_t* {
        if (bytes > left) {
            return nullptr;
        }
        const uint8_t* start = at;
        at += bytes;
        left -= bytes;
        return start;
    };
    uint32_t head[3];
    const uint8_t* start = take(sizeof(head));
    if (start == nullptr || reinterpret_cast<uintptr_t>(model) % 4 != 0) {
        return false;
    }
    memcpy(head, start, sizeof(head));
    memcpy(&threshold_, &head[2], sizeof(threshold_));
    if (head[0] != kMagic || head[1] == 0 || head[1] > kMaxLayers || !std::isfinite(threshold_)) {
        return false;
    }
    std::vector<Layer> layers;
    uint32_t width = kMels;
    for (uint32_t i = 0; i < head[1]; ++i) {
        uint32_t shape[4];
        start = take(sizeof(shape));
        if (start == nullptr) {
            return false;
        }
        memcpy(shape, start, sizeof(shape));
        Layer layer = {shape[0], shape[1], shape[2], shape[3]};
        const bool depthwise = layer.kind == Layer::kDepthwise;
        const bool pointwise =
            layer.kind == Layer::kPointwiseAdd || layer.kind == Layer::kPointwise;
        if (layer.kind > Layer::kPointwise || layer.inputs != width || layer.outputs == 0 ||
            layer.outputs > kMaxWidth || layer.kernel == 0 || layer.kernel > kMaxKernel ||
            (depthwise && layer.outputs != layer.inputs) || (pointwise && layer.kernel != 1) ||
            (layer.kind == Layer::kPointwiseAdd &&
             (layer.outputs != width || i == 0 || layers.back().kind != Layer::kDepthwise))) {
            return false;
        }
        const size_t weights = layer.kernel * layer.outputs * (depthwise ? 1 : layer.inputs);
        const uint8_t* scale = take(layer.outputs * sizeof(float));
        const uint8_t* bias = take(layer.outputs * sizeof(float));
        const uint8_t* weight = take((weights + 3) / 4 * 4);
        if (scale == nullptr || bias == nullptr || weight == nullptr) {
            return false;
        }
        layer.scale = reinterpret_cast<const float*>(scale);
        layer.bias = reinterpret_cast<const float*>(bias);
        layer.weight = reinterpret_cast<const int8_t*>(weight);
        if (layer.kernel > 1) {
            layer.history.resize(layer.kernel * layer.inputs);
        }
        width = layer.outputs;
        layers.push_back(std::move(layer));
    }
    if (width != 1 || left != 0) {
        return false;
    }
    layers_ = std::move(layers);
    in_.resize(kMaxWidth);
    out_.resize(kMaxWidth);
    skip_.resize(kMaxWidth);
    PrepareTables();
    Reset();
    return true;
}

void WakeNet::PrepareTables() {
    if (!window_.empty()) {
        return;
    }
    window_.resize(kFft);
    cos_.resize(kFft / 2);
    sin_.resize(kFft / 2);
    real_.resize(kFft);
    imag_.resize(kFft);
    reversed_.resize(kFft);
    for (int i = 0; i < kFft; ++i) {
        window_[i] = 0.5f - 0.5f * std::cos(2 * kPi * i / kFft);
        int reversed = 0;
        for (int bit = 1, value = i; bit < kFft; bit <<= 1, value >>= 1) {
            reversed = reversed << 1 | (value & 1);
        }
        reversed_[i] = reversed;
    }
    for (int i = 0; i < kFft / 2; ++i) {
        cos_[i] = std::cos(2 * kPi * i / kFft);
        sin_[i] = -std::sin(2 * kPi * i / kFft);
    }
    float edges[kMels + 2];
    const float low = ToMel(kLowHz), high = ToMel(kHighHz);
    for (int i = 0; i < kMels + 2; ++i) {
        edges[i] = ToHz(low + (high - low) * i / (kMels + 1)) * kFft / kRate;
    }
    for (int i = 0; i < kMels; ++i) {
        const float left = edges[i], center = edges[i + 1], right = edges[i + 2];
        Band band = {static_cast<uint16_t>(std::ceil(left)), {}};
        for (int bin = band.first; bin <= kFft / 2 && bin < right; ++bin) {
            band.weight.push_back(std::max(
                0.0f, std::min((bin - left) / (center - left), (right - bin) / (right - center))));
        }
        bands_.push_back(std::move(band));
    }
    samples_.resize(kFft);
    floor_.resize(kMels);
}

void WakeNet::Reset() {
    samples_filled_ = 0;
    floor_known_ = false;
    odd_ = false;
    for (auto& layer : layers_) {
        layer.next = layer.filled = 0;
    }
}

void WakeNet::Features(const int16_t* samples, float* out) {
    for (int i = 0; i < kFft; ++i) {
        real_[reversed_[i]] = samples[i] * window_[i];
        imag_[i] = 0;
    }
    for (int half = 1, stride = kFft / 2; half < kFft; half *= 2, stride /= 2) {
        for (int start = 0; start < kFft; start += half * 2) {
            for (int k = 0; k < half; ++k) {
                const float c = cos_[k * stride], s = sin_[k * stride];
                const int a = start + k, b = a + half;
                const float re = real_[b] * c - imag_[b] * s;
                const float im = real_[b] * s + imag_[b] * c;
                real_[b] = real_[a] - re;
                imag_[b] = imag_[a] - im;
                real_[a] += re;
                imag_[a] += im;
            }
        }
    }
    for (int i = 0; i < kMels; ++i) {
        float power = 0;
        int bin = bands_[i].first;
        for (const float weight : bands_[i].weight) {
            power += weight * (real_[bin] * real_[bin] + imag_[bin] * imag_[bin]);
            ++bin;
        }
        const float level = std::log(power + kPowerFloor);
        if (!floor_known_) {
            floor_[i] = level;
        }
        const float above = level - floor_[i];
        floor_[i] += (above > 0 ? kFloorRise : kFloorFall) * above;
        out[i] = std::clamp((level - floor_[i]) * 0.25f, -1.0f, 3.0f);
    }
    floor_known_ = true;
}

bool WakeNet::Run(const float* features, float* score) {
    const float* in = features;
    for (size_t index = 0; index < layers_.size(); ++index) {
        auto& layer = layers_[index];
        if (layer.kernel > 1) {
            memcpy(&layer.history[layer.next * layer.inputs], in, layer.inputs * sizeof(float));
            layer.next = (layer.next + 1) % layer.kernel;
            layer.filled = std::min(layer.filled + 1, layer.kernel);
        }
        if (index == 0) {
            // The first layer moves two frames at a time.
            odd_ = !odd_;
            if (layer.filled < layer.kernel || !odd_) {
                return false;  // an odd kernel is first full on an odd frame
            }
        } else if (layer.kernel > 1 && layer.filled < layer.kernel) {
            return false;
        }
        const uint32_t inputs = layer.inputs, outputs = layer.outputs;
        if (layer.kind == Layer::kDepthwise) {
            std::copy(in, in + inputs, skip_.begin());
            std::fill(out_.begin(), out_.begin() + outputs, 0.0f);
            const int8_t* weight = layer.weight;
            for (uint32_t step = 0; step < layer.kernel; ++step, weight += outputs) {
                const float* past = &layer.history[(layer.next + step) % layer.kernel * inputs];
                for (uint32_t o = 0; o < outputs; ++o) {
                    out_[o] += weight[o] * past[o];
                }
            }
            for (uint32_t o = 0; o < outputs; ++o) {
                out_[o] = out_[o] * layer.scale[o] + layer.bias[o];
            }
        } else {
            const bool last = index + 1 == layers_.size();
            const int8_t* weight = layer.weight;
            for (uint32_t o = 0; o < outputs; ++o) {
                float sum = 0;
                for (uint32_t step = 0; step < layer.kernel; ++step, weight += inputs) {
                    const float* past =
                        layer.kernel > 1
                            ? &layer.history[(layer.next + step) % layer.kernel * inputs]
                            : in;
                    for (uint32_t i = 0; i < inputs; ++i) {
                        sum += weight[i] * past[i];
                    }
                }
                sum = sum * layer.scale[o] + layer.bias[o];
                if (layer.kind == Layer::kPointwiseAdd) {
                    sum += skip_[o];
                }
                out_[o] = last ? sum : std::max(sum, 0.0f);
            }
        }
        std::swap(in_, out_);
        in = in_.data();
    }
    *score = in[0];
    return true;
}

bool WakeNet::Feed(const int16_t* samples, float* score) {
    if (!loaded()) {
        return false;
    }
    memmove(samples_.data(), samples_.data() + kHop, (kFft - kHop) * sizeof(int16_t));
    memcpy(samples_.data() + kFft - kHop, samples, kHop * sizeof(int16_t));
    samples_filled_ = std::min(samples_filled_ + kHop, kFft);
    if (samples_filled_ < kFft) {
        return false;
    }
    float features[kMels];
    Features(samples_.data(), features);
    return Run(features, score);
}

void Loudness::Feed(const int16_t* samples) {
    float sum = 0, squares = 0;
    for (int i = 0; i < WakeNet::kHop; ++i) {
        sum += samples[i];
        squares += static_cast<float>(samples[i]) * samples[i];
    }
    const float mean = sum / WakeNet::kHop;
    levels_[next_] = std::sqrt(std::max(0.0f, squares / WakeNet::kHop - mean * mean));
    next_ = (next_ + 1) % levels_.size();
    filled_ = std::min<int>(filled_ + 1, levels_.size());
}

Loudness::Levels Loudness::Measure() const {
    const int room = filled_ - kRecent;
    if (room < kRecent / 2) {
        return {};
    }
    std::vector<float> levels(filled_);
    for (int i = 0; i < filled_; ++i) {
        levels[i] = levels_[(next_ + levels_.size() - filled_ + i) % levels_.size()];
    }
    const auto loud = levels.begin() + room + kRecent - 5;
    std::nth_element(levels.begin() + room, loud, levels.end());
    const auto quiet = levels.begin() + room / 4;
    std::nth_element(levels.begin(), quiet, levels.begin() + room);
    return {*loud, *quiet};
}

bool Loudness::Called(const Levels& levels) {
    // With music or voices around, the name cannot be four times as loud, but it is loud. Names
    // called at the board measure 500 and more, sounds of an empty room up to about 200.
    constexpr float kLoud = 500;
    const float room = std::max(levels.room, 1.0f);
    return levels.sound >= 4 * room || (levels.sound >= kLoud && levels.sound >= 2 * room);
}
