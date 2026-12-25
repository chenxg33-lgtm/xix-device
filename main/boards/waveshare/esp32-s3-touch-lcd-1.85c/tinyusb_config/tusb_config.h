#ifndef TUSB_CONFIG_H
#define TUSB_CONFIG_H

// Configures the TinyUSB component for usb_mic.cc: one mono microphone and nothing else.

#define CFG_TUSB_OS OPT_OS_FREERTOS
#define CFG_TUSB_OS_INC_PATH freertos/

#define CFG_TUD_ENABLED 1
#define CFG_TUD_MAX_SPEED OPT_MODE_FULL_SPEED
#define CFG_TUD_ENDPOINT0_SIZE 64

#define CFG_TUD_AUDIO 1
#define CFG_TUD_CDC 0
#define CFG_TUD_MSC 0
#define CFG_TUD_HID 0
#define CFG_TUD_MIDI 0
#define CFG_TUD_VENDOR 0

#define USB_MIC_SAMPLE_RATE 16000
#define USB_MIC_BYTES_PER_SAMPLE 2

#define CFG_TUD_AUDIO_FUNC_1_DESC_LEN TUD_AUDIO_MIC_ONE_CH_DESC_LEN
#define CFG_TUD_AUDIO_FUNC_1_CTRL_BUF_SZ 64
#define CFG_TUD_AUDIO_ENABLE_EP_IN 1
#define CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX \
    TUD_AUDIO_EP_SIZE(USB_MIC_SAMPLE_RATE, USB_MIC_BYTES_PER_SAMPLE, 1)
// The codec delivers up to 32 ms at a time and TinyUSB keeps the buffer half full.
#define CFG_TUD_AUDIO_FUNC_1_EP_IN_SW_BUF_SZ (120 * CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX)

#endif
