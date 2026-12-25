#ifndef PC_LINK_H
#define PC_LINK_H

#include <atomic>
#include <cstdint>

// What the board and the computer next to it share: the computer's load, sent over the local
// network by scripts/pc_stats, and whether the microphone is offered to the computer.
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
    // Whether the computer sees the board as a microphone. Not wired up yet.
    bool mic_ready() const { return false; }
    bool mic_on() const { return mic_on_; }
    void SetMic(bool on) { mic_on_ = on; }

    // One datagram: "xixpc1 <cpu> <memory> <gpu>". Returns false for anything else.
    static bool Parse(const char* text, Stats& out);

private:
    static void ReceiveTask(void* arg);
    void Receive();

    std::atomic<uint32_t> packed_{0};  // a byte each, so that readers never see half an update
    std::atomic<uint32_t> received_ms_{0};
    std::atomic<bool> mic_on_{false};
};

#endif
