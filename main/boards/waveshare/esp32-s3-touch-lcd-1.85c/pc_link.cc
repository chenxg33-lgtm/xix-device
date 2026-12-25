#include "pc_link.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
constexpr int kUnknown = 255;

uint32_t PackLoad(int value) { return value < 0 ? kUnknown : value; }
int UnpackLoad(uint32_t packed, int shift) {
    const int value = (packed >> shift) & 0xFF;
    return value == kUnknown ? -1 : value;
}
}  // namespace

bool PcLink::Parse(const char* text, Stats& out) {
    int values[3];
    char extra;
    if (sscanf(text, "xixpc1 %d %d %d %c", &values[0], &values[1], &values[2], &extra) != 3) {
        return false;
    }
    for (const int value : values) {
        if (value < -1 || value > 100) {
            return false;
        }
    }
    out = {true, values[0], values[1], values[2]};
    return true;
}

bool PcLink::ParseName(const char* text, bool& cable, std::string& name) {
    int ready = 0;
    char shown[17] = {};
    // What remains of a longer name is ignored.
    if (sscanf(text, "xixpc2 %d %16[A-Za-z0-9-]", &ready, shown) != 2 || ready < 0 || ready > 1) {
        return false;
    }
    cable = ready == 1;
    name = shown;
    return true;
}

#ifdef ESP_PLATFORM
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>

#define TAG "PcLink"

namespace {
constexpr uint16_t kPort = 18600;
constexpr uint32_t kFreshMs = 8000;
constexpr uint32_t kReplyMs = 5000;

uint32_t NowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }
}  // namespace

PcLink::Stats PcLink::stats() const {
    const uint32_t received = received_ms_;
    if (received == 0 || NowMs() - received > kFreshMs) {
        return {};
    }
    const uint32_t packed = packed_;
    return {true, UnpackLoad(packed, 0), UnpackLoad(packed, 8), UnpackLoad(packed, 16)};
}

PcLink* PcLink::instance_ = nullptr;

std::string PcLink::name() const {
    std::lock_guard<std::mutex> lock(name_mutex_);
    return name_;
}

void PcLink::ToggleMic() {
    if (mic_ == Mic::kOn) {
        mic_ = Mic::kOff;
    } else {
        mic_ = !stats().fresh ? Mic::kNoComputer : !cable_ ? Mic::kNoCable : Mic::kOn;
    }
    ESP_LOGI(TAG, "Microphone over Wi-Fi: %s", mic_ == Mic::kOn ? "on" : "off");
}

void PcLink::Feed(const int16_t* data, int samples) {
    if (instance_ != nullptr && instance_->mic_ == Mic::kOn) {
        instance_->Send(data, samples);
    }
}

void PcLink::Send(const int16_t* data, int samples) {
    if (!stats().fresh) {
        ESP_LOGW(TAG, "The computer is gone, microphone off");
        mic_ = Mic::kNoComputer;
        filled_ = 0;
        return;
    }
    while (samples > 0) {
        const int count = std::min(samples, kMicSamples - filled_);
        std::memcpy(packet_.samples + filled_, data, count * sizeof(int16_t));
        filled_ += count;
        data += count;
        samples -= count;
        if (filled_ < kMicSamples) {
            return;
        }
        filled_ = 0;
        ++packet_.sequence;
        sockaddr_in to = {};
        to.sin_family = AF_INET;
        to.sin_port = port_;
        to.sin_addr.s_addr = address_;
        // Late sound is useless, so what does not fit in the send buffer is lost.
        sendto(socket_, &packet_, sizeof(packet_), MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&to),
               sizeof(to));
    }
}

void PcLink::Start() {
    instance_ = this;
    if (xTaskCreate(ReceiveTask, "pc_link", 3072, this, 2, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start the receiver");
    }
}

void PcLink::ReceiveTask(void* arg) {
    while (true) {
        // Opening a socket before the network stack is initialized aborts.
        if (esp_netif_get_default_netif() != nullptr) {
            static_cast<PcLink*>(arg)->Receive();
        }
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

// Listens until the socket fails.
void PcLink::Receive() {
    const int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return;
    }
    sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons(kPort);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ESP_LOGW(TAG, "Could not listen on port %u", kPort);
        close(sock);
        return;
    }
    socket_ = sock;
    uint32_t replied_ms = 0;
    while (true) {
        char text[64];
        sockaddr_in from = {};
        socklen_t from_size = sizeof(from);
        const int size = recvfrom(sock, text, sizeof(text) - 1, 0,
                                  reinterpret_cast<sockaddr*>(&from), &from_size);
        if (size < 0) {
            break;
        }
        text[size] = '\0';
        const uint32_t address = from.sin_addr.s_addr;
        if (address_ != 0 && address != address_ && this->stats().fresh) {
            continue;
        }
        bool cable = false;
        std::string name;
        if (address == address_ && ParseName(text, cable, name)) {
            cable_ = cable;
            std::lock_guard<std::mutex> lock(name_mutex_);
            name_ = name;
            continue;
        }
        Stats stats;
        if (!Parse(text, stats)) {
            continue;
        }
        const uint32_t now = NowMs();
        if (address != address_) {
            // A microphone that was on for one computer is not on for the next.
            mic_ = Mic::kOff;
            cable_ = false;
            replied_ms = 0;
            address_ = address;
        }
        port_ = from.sin_port;
        if (received_ms_ == 0) {
            ESP_LOGI(TAG, "Receiving computer load");
        }
        packed_ = PackLoad(stats.cpu) | PackLoad(stats.memory) << 8 | PackLoad(stats.gpu) << 16;
        received_ms_ = now == 0 ? 1 : now;
        // Tells the sender where the board is, so that it can stop broadcasting.
        if (replied_ms == 0 || now - replied_ms >= kReplyMs) {
            static const char kReply[] = "xixdesk1";
            sendto(sock, kReply, sizeof(kReply) - 1, 0, reinterpret_cast<sockaddr*>(&from),
                   from_size);
            replied_ms = now;
        }
    }
    socket_ = -1;
    close(sock);
}
#endif
