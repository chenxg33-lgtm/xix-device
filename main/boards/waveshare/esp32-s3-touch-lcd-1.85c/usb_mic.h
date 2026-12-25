#ifndef USB_MIC_H
#define USB_MIC_H

#include <atomic>
#include <cstdint>

// Offers the board's microphone to the computer it is plugged into, as a standard USB microphone.
//
// The chip has one USB connector for two controllers: the built-in serial port, used for flashing
// and logs, and the one that can be a microphone. The microphone only takes the connector while it
// is switched on, so a board with the microphone off (also after any restart) is flashed as usual.
class UsbMic {
public:
    enum class State {
        kOff,
        kConnecting,
        kOn,
        kNoComputer,  // switched itself off because nothing answered
    };

    // Gives the connector back to the serial port in case the last run ended with the microphone
    // on.
    void Start();
    void Toggle();
    State state() const { return state_; }
    // Whether some program on the computer is recording.
    static bool Recording();

    // Everything the microphone hears, 16 kHz mono. Dropped while the computer is not recording.
    static void Feed(const int16_t* data, int samples);

private:
    static void Task(void* arg);
    void Run();
    bool Attach();
    void Detach();

    void* phy_ = nullptr;
    void* task_ = nullptr;
    std::atomic<bool> wanted_{false};
    std::atomic<State> state_{State::kOff};
};

#endif
