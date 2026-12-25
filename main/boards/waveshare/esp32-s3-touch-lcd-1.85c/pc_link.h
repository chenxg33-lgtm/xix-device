#ifndef PC_LINK_H
#define PC_LINK_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

// The computer next to the board, over the local network. scripts/pc_stats runs there: it sends the
// load, and plays what the microphone hears into a virtual sound cable that programs can record.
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

    // "xixpc2 <1 when there is a sound cable> <name>". Returns false for anything else.
    static bool ParseName(const char* text, bool& cable, std::string& name);
    // One datagram: "xixpc1 <cpu> <memory> <gpu>". Returns false for anything else.
    static bool Parse(const char* text, Stats& out);

private:
    static void ReceiveTask(void* arg);
    void Receive();
    void Send(const int16_t* data, int samples);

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
    mutable std::mutex name_mutex_;
    std::string name_;

    std::atomic<uint32_t> packed_{0};  // a byte each, so that readers never see half an update
    std::atomic<uint32_t> received_ms_{0};
};

#endif
