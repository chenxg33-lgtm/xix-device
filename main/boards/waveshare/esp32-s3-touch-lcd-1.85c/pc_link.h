#ifndef PC_LINK_H
#define PC_LINK_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// The computer next to the board, over the local network. scripts/pc_stats runs there: it sends the
// load, and plays what the microphone hears into a virtual sound cable that programs can record.
//
// scripts/wake_word uses the same connection to record names and to offer a trained wake word.
// Nothing is recorded or installed without a tap on the board.
//
// The first computer heard is the only one listened and sent to, until it falls silent.
class PcLink {
public:
    struct Stats {
        bool fresh = false;  // false: nothing received lately, the numbers mean nothing
        int cpu = -1;        // percent, -1 when the computer cannot tell
        int memory = -1;
        int gpu = -1;
    };

    void Start();
    Stats stats() const;

    enum class Mic {
        kOff,
        kOn,
        kNoComputer,
        kNoCable,  // the computer has no virtual sound cable to play into
    };
    void ToggleMic();
    void StopMic() { mic_ = Mic::kOff; }
    Mic mic() const { return mic_; }
    // Name of the computer, empty when unknown.
    std::string name() const;
    // Everything the microphone hears, 16 kHz mono. Dropped while the microphone is off.
    static void Feed(const int16_t* data, int samples);

    // The computer has the window for recording names open.
    bool recording_names() const;

    // A wake word trained on the computer. It is only fetched after AcceptModel().
    enum class Model { kNone, kOffered, kReceiving, kInstalled, kFailed };
    Model model() const { return model_; }
    int model_percent() const { return model_percent_; }
    void AcceptModel();

    // "xixmdl1 offer <size> <crc32 in hex>". Returns false for anything else.
    static bool ParseOffer(const char* text, uint32_t& size, uint32_t& crc);
    // "xixpc2 <1 when there is a sound cable> <name>". Returns false for anything else.
    static bool ParseName(const char* text, bool& cable, std::string& name);
    // One datagram: "xixpc1 <cpu> <memory> <gpu>". Returns false for anything else.
    static bool Parse(const char* text, Stats& out);

private:
    static void ReceiveTask(void* arg);
    void Receive();
    void Send(const int16_t* data, int samples);
    void HandleOffer(uint32_t size, uint32_t crc);
    void HandleModelData(const uint8_t* data, int size);
    void AskForModel();
    void SendText(const char* text);

    static constexpr int kMicSamples = 320;  // 20 ms
    struct MicPacket {
        char magic[8] = {'x', 'i', 'x', 'm', 'i', 'c', '1', 0};
        uint32_t sequence = 0;
        int16_t samples[kMicSamples];
    };
    static PcLink* instance_;
    MicPacket packet_;  // only touched by the audio task
    int filled_ = 0;
    std::atomic<Mic> mic_{Mic::kOff};
    std::atomic<bool> cable_{false};
    std::atomic<int> socket_{-1};
    // In network byte order. The port is where the computer listens.
    std::atomic<uint32_t> address_{0};
    std::atomic<uint16_t> port_{0};
    std::atomic<uint32_t> names_ms_{0};
    std::atomic<Model> model_{Model::kNone};
    std::atomic<int> model_percent_{0};
    // The rest is only touched by the receiver.
    uint32_t offer_size_ = 0, offer_crc_ = 0;
    uint32_t offer_ms_ = 0, asked_ms_ = 0;
    int asked_ = 0;  // times in a row without an answer
    std::vector<uint8_t> model_data_;

    mutable std::mutex name_mutex_;
    std::string name_;

    std::atomic<uint32_t> packed_{0};  // a byte each, so that readers never see half an update
    std::atomic<uint32_t> received_ms_{0};
};

#endif
