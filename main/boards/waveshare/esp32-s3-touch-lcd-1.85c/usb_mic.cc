#include "sdkconfig.h"
#if CONFIG_USE_DESK_DISPLAY
#include "usb_mic.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

#include <esp_log.h>
#include <esp_private/usb_phy.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>
#include <hal/usb_serial_jtag_ll.h>
#include <soc/rtc_cntl_reg.h>
#include <soc/usb_serial_jtag_reg.h>
#include <tusb.h>

#define TAG "UsbMic"

namespace {
constexpr int kPort = 0;
constexpr int64_t kConnectTimeoutUs = 8 * 1000 * 1000;
constexpr size_t kChunk = 512;

// Entity numbers fixed by TUD_AUDIO_MIC_ONE_CH_DESCRIPTOR.
constexpr uint8_t kInputTerminal = 1;
constexpr uint8_t kFeatureUnit = 2;
constexpr uint8_t kClock = 4;

constexpr int kVolumeStep = 256;  // 1 dB in the unit of the audio class
constexpr int kVolumeMin = -30 * kVolumeStep;
constexpr int kVolumeMax = 12 * kVolumeStep;

StreamBufferHandle_t g_samples = nullptr;
std::atomic<bool> g_recording{false};
// Only touched by the USB task.
bool g_prefill = false;
// Index 0 is the master channel.
bool g_mute[2];
int16_t g_volume[2];

const tusb_desc_device_t kDeviceDescriptor = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x303A,
    .idProduct = 0x4010,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 0,
    .bNumConfigurations = 1,
};

constexpr int kConfigLength = TUD_CONFIG_DESC_LEN + TUD_AUDIO_MIC_ONE_CH_DESC_LEN;
const uint8_t kConfigDescriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, kConfigLength, 0, 500),
    TUD_AUDIO_MIC_ONE_CH_DESCRIPTOR(0, 2, USB_MIC_BYTES_PER_SAMPLE, USB_MIC_BYTES_PER_SAMPLE * 8,
                                    0x81, CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX),
};
static_assert(sizeof(kConfigDescriptor) == kConfigLength);

// Leaves the connector to the built-in serial port, which is how the chip starts.
void SelectSerialPort() {
    CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_HW_USB_PHY_SEL |
                                                   RTC_CNTL_SW_USB_PHY_SEL |
                                                   RTC_CNTL_USB_PAD_ENABLE);
    CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL);
    const usb_serial_jtag_pull_override_vals_t pulls = {
        .dp_pu = true, .dm_pu = false, .dp_pd = false, .dm_pd = false};
    usb_serial_jtag_ll_phy_enable_pull_override(&pulls);
    usb_serial_jtag_ll_phy_disable_pull_override();
    usb_serial_jtag_ll_phy_enable_pad(true);
}

// Linear gain in 1/4096, 0 when muted.
int32_t Gain() {
    if (g_mute[0] || g_mute[1]) {
        return 0;
    }
    return static_cast<int32_t>(4096 * std::pow(10.0f, (g_volume[0] + g_volume[1]) / 5120.0f));
}
}  // namespace

void UsbMic::Start() {
    if (GET_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_HW_USB_PHY_SEL)) {
        SelectSerialPort();
    }
    g_samples = xStreamBufferCreate(4 * kChunk * sizeof(int16_t), 1);
    TaskHandle_t task = nullptr;
    if (g_samples == nullptr || xTaskCreate(Task, "usb_mic", 4096, this, 5, &task) != pdPASS) {
        ESP_LOGE(TAG, "Failed to start");
        return;
    }
    task_ = task;
}

void UsbMic::Toggle() {
    if (task_ == nullptr) {
        return;
    }
    const bool on = !wanted_;
    state_ = on ? State::kConnecting : State::kOff;
    wanted_ = on;
    xTaskNotifyGive(static_cast<TaskHandle_t>(task_));
}

bool UsbMic::Recording() { return g_recording; }

void UsbMic::Feed(const int16_t* data, int samples) {
    if (g_recording) {
        xStreamBufferSend(g_samples, data, samples * sizeof(int16_t), 0);
    }
}

void UsbMic::Task(void* arg) {
    auto mic = static_cast<UsbMic*>(arg);
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!mic->wanted_) {
            continue;
        }
        if (mic->Attach()) {
            mic->Run();
        } else {
            mic->wanted_ = false;
            mic->state_ = State::kNoComputer;
        }
        mic->Detach();
        if (!mic->wanted_ && mic->state_ != State::kNoComputer) {
            mic->state_ = State::kOff;
        }
    }
}

bool UsbMic::Attach() {
    ESP_LOGI(TAG, "Taking the USB connector; the serial port is back when the microphone is off");
    usb_phy_config_t config = {};
    config.controller = USB_PHY_CTRL_OTG;
    config.target = USB_PHY_TARGET_INT;
    config.otg_mode = USB_OTG_MODE_DEVICE;
    config.otg_speed = USB_PHY_SPEED_FULL;
    usb_phy_handle_t phy = nullptr;
    if (usb_new_phy(&config, &phy) != ESP_OK) {
        return false;
    }
    phy_ = phy;
    const tusb_rhport_init_t init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_FULL};
    return tusb_init(kPort, &init);
}

void UsbMic::Detach() {
    g_recording = false;
    if (tud_inited()) {
        tud_disconnect();
        // Long enough for the computer to notice that the microphone is gone.
        vTaskDelay(pdMS_TO_TICKS(200));
        tusb_deinit(kPort);
    }
    if (phy_ != nullptr) {
        usb_del_phy(static_cast<usb_phy_handle_t>(phy_));
        phy_ = nullptr;
    }
    SelectSerialPort();
    ESP_LOGI(TAG, "The serial port has the USB connector again");
}

// Serves the computer until the microphone is switched off.
void UsbMic::Run() {
    static int16_t chunk[kChunk];
    const int64_t started_us = esp_timer_get_time();
    while (wanted_) {
        tud_task_ext(4, false);
        if (tud_mounted()) {
            if (state_ == State::kConnecting) {
                state_ = State::kOn;
                ESP_LOGI(TAG, "Connected");
            }
        } else if (state_ == State::kConnecting &&
                   esp_timer_get_time() - started_us > kConnectTimeoutUs) {
            wanted_ = false;
            state_ = State::kNoComputer;
            return;
        }

        if (g_prefill) {
            g_prefill = false;
            // Start half full: that is the level TinyUSB aims for, and it hides the 32 ms steps
            // in which the codec delivers.
            std::memset(chunk, 0, sizeof(chunk));
            for (int left = CFG_TUD_AUDIO_FUNC_1_EP_IN_SW_BUF_SZ / 2; left > 0;
                 left -= sizeof(chunk)) {
                tud_audio_write(chunk, std::min<int>(left, sizeof(chunk)));
            }
        }

        const size_t bytes = xStreamBufferReceive(g_samples, chunk, sizeof(chunk), 0);
        if (bytes == 0 || !g_recording) {
            continue;
        }
        const int32_t gain = Gain();
        for (size_t i = 0; i < bytes / sizeof(int16_t); ++i) {
            chunk[i] = std::clamp<int32_t>((chunk[i] * gain) >> 12, INT16_MIN, INT16_MAX);
        }
        tud_audio_write(chunk, bytes);
    }
}

// Called by TinyUSB, in the USB task.
extern "C" {
const uint8_t* tud_descriptor_device_cb(void) {
    return reinterpret_cast<const uint8_t*>(&kDeviceDescriptor);
}

const uint8_t* tud_descriptor_configuration_cb(uint8_t) { return kConfigDescriptor; }

const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t) {
    static uint16_t text[32];
    static const char* const kStrings[] = {"", "Iris", "Iris Desk Mic"};
    int length = 0;
    if (index == 0) {
        text[++length] = 0x0409;  // English
    } else if (index < std::size(kStrings)) {
        for (const char* c = kStrings[index]; *c != '\0'; ++c) {
            text[++length] = *c;
        }
    } else {
        return nullptr;
    }
    text[0] = (TUSB_DESC_STRING << 8) | (2 * length + 2);
    return text;
}

bool tud_audio_set_itf_cb(uint8_t, const tusb_control_request_t* request) {
    // Alternate setting 1 of the streaming interface: some program is recording.
    if (tu_u16_low(request->wIndex) == 1) {
        g_recording = tu_u16_low(request->wValue) != 0;
        g_prefill = g_recording;
    }
    return true;
}

bool tud_audio_set_itf_close_ep_cb(uint8_t, const tusb_control_request_t*) {
    g_recording = false;
    return true;
}

bool tud_audio_set_req_entity_cb(uint8_t, const tusb_control_request_t* request, uint8_t* data) {
    const uint8_t channel = tu_u16_low(request->wValue);
    TU_VERIFY(request->bRequest == AUDIO_CS_REQ_CUR &&
              tu_u16_high(request->wIndex) == kFeatureUnit && channel < 2);
    switch (tu_u16_high(request->wValue)) {
        case AUDIO_FU_CTRL_MUTE:
            TU_VERIFY(request->wLength == 1);
            g_mute[channel] = data[0] != 0;
            return true;
        case AUDIO_FU_CTRL_VOLUME:
            TU_VERIFY(request->wLength == 2);
            g_volume[channel] = std::clamp<int>(static_cast<int16_t>(tu_unaligned_read16(data)),
                                                kVolumeMin, kVolumeMax);
            return true;
        default:
            return false;
    }
}

bool tud_audio_get_req_entity_cb(uint8_t port, const tusb_control_request_t* request) {
    const uint8_t channel = tu_u16_low(request->wValue);
    const uint8_t control = tu_u16_high(request->wValue);
    const uint8_t entity = tu_u16_high(request->wIndex);
    const bool range = request->bRequest == AUDIO_CS_REQ_RANGE;
    const auto reply = [&](auto value) {
        return tud_audio_buffer_and_schedule_control_xfer(port, request, &value, sizeof(value));
    };
    if (entity == kInputTerminal && control == AUDIO_TE_CTRL_CONNECTOR) {
        audio_desc_channel_cluster_t cluster = {};
        cluster.bNrChannels = 1;
        return reply(cluster);
    }
    if (entity == kFeatureUnit && channel < 2) {
        if (control == AUDIO_FU_CTRL_MUTE) {
            return reply(static_cast<uint8_t>(g_mute[channel]));
        }
        if (control == AUDIO_FU_CTRL_VOLUME && !range) {
            return reply(g_volume[channel]);
        }
        if (control == AUDIO_FU_CTRL_VOLUME) {
            audio_control_range_2_n_t(1) volume;
            volume.wNumSubRanges = 1;
            volume.subrange[0].bMin = kVolumeMin;
            volume.subrange[0].bMax = kVolumeMax;
            volume.subrange[0].bRes = kVolumeStep;
            return reply(volume);
        }
    }
    if (entity == kClock) {
        if (control == AUDIO_CS_CTRL_CLK_VALID) {
            return reply(uint8_t{1});
        }
        if (control == AUDIO_CS_CTRL_SAM_FREQ && !range) {
            return reply(uint32_t{USB_MIC_SAMPLE_RATE});
        }
        if (control == AUDIO_CS_CTRL_SAM_FREQ) {
            audio_control_range_4_n_t(1) rate;
            rate.wNumSubRanges = 1;
            rate.subrange[0].bMin = USB_MIC_SAMPLE_RATE;
            rate.subrange[0].bMax = USB_MIC_SAMPLE_RATE;
            rate.subrange[0].bRes = 0;
            return reply(rate);
        }
    }
    return false;
}
}
#endif  // CONFIG_USE_DESK_DISPLAY
