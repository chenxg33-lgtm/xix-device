#ifndef WAKE_MODEL_STORE_H
#define WAKE_MODEL_STORE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

// The wake word networks this board may use: the one in the firmware, and up to two trained by the
// user, kept at the very end of the assets partition so that flashing the board leaves them alone.
class WakeModelStore {
public:
    static constexpr size_t kMaxSize = 0x10000 - 16;

    static WakeModelStore& GetInstance();

    // The newest usable network. Empty when there is none, not even in the firmware.
    std::vector<uint8_t> Load();
    // Keeps the current one as the one to go back to. Returns false for anything but a network.
    bool Save(const std::vector<uint8_t>& model);
    // Forgets the newest network of the user, which brings back the one before it.
    void Revert();
    // How many networks of the user are stored. The newest one is in use.
    int count() const { return count_; }
    // Changes whenever Load() would return something else.
    uint32_t revision() const { return revision_; }

private:
    WakeModelStore();

    struct Slot {
        uint32_t magic, sequence, size, crc;
    };
    // Sequence number of a slot that holds a usable network, 0 for any other.
    uint32_t Read(int slot, std::vector<uint8_t>* model);

    const void* partition_ = nullptr;
    std::atomic<int> count_{0};
    std::atomic<uint32_t> revision_{1};
};

#endif
