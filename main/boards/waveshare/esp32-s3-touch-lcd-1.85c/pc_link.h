#ifndef PC_LINK_H
#define PC_LINK_H

#include <atomic>
#include <cstdint>

// The load of the computer next to the board, sent over the local network by scripts/pc_stats.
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

    // One datagram: "xixpc1 <cpu> <memory> <gpu>". Returns false for anything else.
    static bool Parse(const char* text, Stats& out);

private:
    static void ReceiveTask(void* arg);
    void Receive();

    std::atomic<uint32_t> packed_{0};  // a byte each, so that readers never see half an update
    std::atomic<uint32_t> received_ms_{0};
};

#endif
