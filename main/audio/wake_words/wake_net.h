#ifndef WAKE_NET_H
#define WAKE_NET_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

// A small streaming network that hears one wake word. Trained by scripts/wake_word/, whose
// features.py and model.py must give the same numbers as this file (scripts/tests compares them).
//
// No ESP-IDF in here, so it also runs on a computer.
class WakeNet {
public:
    static constexpr int kHop = 320;  // samples per frame, 20 ms at 16 kHz

    // The model is not copied and must stay readable. Returns false when it is not a model.
    bool Load(const uint8_t* model, size_t size);
    bool loaded() const { return !layers_.empty(); }
    // From the model: a score above this is the wake word.
    float threshold() const { return threshold_; }

    // Forgets everything heard so far.
    void Reset();
    // Takes kHop samples. Returns whether there is a new score, which is every second time once
    // the network has heard about 1.7 s.
    bool Feed(const int16_t* samples, float* score);

private:
    static constexpr int kFft = 512;
    static constexpr int kMels = 40;

    // One layer: for a depthwise layer every output sees its own input, over `kernel` steps.
    struct Layer {
        enum Kind : uint32_t { kConv = 0, kDepthwise = 1, kPointwiseAdd = 2, kPointwise = 3 };
        uint32_t kind, inputs, outputs, kernel;
        const float* scale;          // per output
        const float* bias;           // per output
        const int8_t* weight;        // conv: [output][step][input], depthwise: [step][output]
        std::vector<float> history;  // the last `kernel` inputs, a ring
        uint32_t next = 0, filled = 0;
    };

    void PrepareTables();
    void Features(const int16_t* samples, float* out);
    // Returns false while a layer still waits for enough input.
    bool Run(const float* features, float* score);

    std::vector<Layer> layers_;
    float threshold_ = 0;
    std::vector<float> window_, cos_, sin_, real_, imag_;
    std::vector<uint16_t> reversed_;
    struct Band {
        uint16_t first;
        std::vector<float> weight;
    };
    std::vector<Band> bands_;
    std::vector<int16_t> samples_;  // the last kFft samples
    int samples_filled_ = 0;
    std::vector<float> floor_;
    bool floor_known_ = false;
    bool odd_ = false;
    std::vector<float> in_, out_, skip_;
};

// How much louder the last second is than the room before it. The network only sees sounds relative
// to the background, so in a quiet room it also hears things nobody would call speech.
class Loudness {
public:
    // Takes WakeNet::kHop samples.
    void Feed(const int16_t* samples);
    struct Levels {
        float sound = 0;  // the loudest tenth of a second of the last second
        float room = 0;   // the quieter moments of the five seconds before
    };
    // Both 0 while too little was heard.
    Levels Measure() const;
    // Whether somebody may have called out just now.
    static bool Called(const Levels& levels);

private:
    static constexpr int kRecent = 50, kRoom = 250;  // frames
    std::array<float, kRecent + kRoom> levels_ = {};
    int next_ = 0, filled_ = 0;
};

#endif
