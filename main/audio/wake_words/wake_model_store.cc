#include "wake_model_store.h"
#include "wake_net.h"

#include <sdkconfig.h>

#include <esp_log.h>
#include <esp_partition.h>
#include <esp_rom_crc.h>
#include <cstring>

#define TAG "WakeModelStore"

#ifdef CONFIG_BUILTIN_WAKE_NET
extern const uint8_t kBuiltinStart[] asm("_binary_wake_word_xwn_start");
extern const uint8_t kBuiltinEnd[] asm("_binary_wake_word_xwn_end");
#endif

namespace {
constexpr uint32_t kMagic = 0x4C535758;  // "XWSL"
constexpr size_t kSlotSize = 0x10000;
constexpr int kSlots = 2;

bool Usable(const std::vector<uint8_t>& model) {
    return WakeNet().Load(model.data(), model.size());
}

size_t Offset(const esp_partition_t* partition, int slot) {
    return partition->size - (kSlots - slot) * kSlotSize;
}
}  // namespace

WakeModelStore& WakeModelStore::GetInstance() {
    static WakeModelStore store;
    return store;
}

WakeModelStore::WakeModelStore() {
    auto partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (partition == nullptr || partition->size < 2 * kSlots * kSlotSize) {
        ESP_LOGW(TAG, "No room for trained wake words");
        return;
    }
    partition_ = partition;
    for (int slot = 0; slot < kSlots; ++slot) {
        count_ += Read(slot, nullptr) != 0;
    }
}

uint32_t WakeModelStore::Read(int slot, std::vector<uint8_t>* model) {
    auto partition = static_cast<const esp_partition_t*>(partition_);
    Slot head;
    if (partition == nullptr ||
        esp_partition_read(partition, Offset(partition, slot), &head, sizeof(head)) != ESP_OK ||
        head.magic != kMagic || head.sequence == 0 || head.size > kMaxSize) {
        return 0;
    }
    std::vector<uint8_t> data(head.size);
    if (esp_partition_read(partition, Offset(partition, slot) + sizeof(head), data.data(),
                           data.size()) != ESP_OK ||
        esp_rom_crc32_le(0, data.data(), data.size()) != head.crc || !Usable(data)) {
        return 0;
    }
    if (model != nullptr) {
        *model = std::move(data);
    }
    return head.sequence;
}

std::vector<uint8_t> WakeModelStore::Load() {
    std::vector<uint8_t> newest;
    uint32_t sequence = 0;
    for (int slot = 0; slot < kSlots; ++slot) {
        std::vector<uint8_t> model;
        const uint32_t found = Read(slot, &model);
        if (found > sequence) {
            sequence = found;
            newest = std::move(model);
        }
    }
    if (sequence != 0) {
        ESP_LOGI(TAG, "Using trained wake word %u", static_cast<unsigned>(sequence));
        return newest;
    }
#ifdef CONFIG_BUILTIN_WAKE_NET
    newest.assign(kBuiltinStart, kBuiltinEnd);
    if (Usable(newest)) {
        ESP_LOGI(TAG, "Using the wake word of the firmware");
        return newest;
    }
#endif
    return {};
}

bool WakeModelStore::Save(const std::vector<uint8_t>& model) {
    auto partition = static_cast<const esp_partition_t*>(partition_);
    if (partition == nullptr || model.size() > kMaxSize || !Usable(model)) {
        return false;
    }
    // Overwrites the older one.
    const uint32_t sequences[kSlots] = {Read(0, nullptr), Read(1, nullptr)};
    const int slot = sequences[0] <= sequences[1] ? 0 : 1;
    const Slot head = {kMagic, sequences[1 - slot] + 1, static_cast<uint32_t>(model.size()),
                       esp_rom_crc32_le(0, model.data(), model.size())};
    const size_t offset = Offset(partition, slot);
    // The head comes last, so a slot that was not written completely never counts.
    const bool written = esp_partition_erase_range(partition, offset, kSlotSize) == ESP_OK &&
                         esp_partition_write(partition, offset + sizeof(head), model.data(),
                                             model.size()) == ESP_OK &&
                         esp_partition_write(partition, offset, &head, sizeof(head)) == ESP_OK &&
                         Read(slot, nullptr) == head.sequence;
    count_ = (Read(0, nullptr) != 0) + (Read(1, nullptr) != 0);
    ++revision_;
    ESP_LOGI(TAG, "Trained wake word %u: %s", static_cast<unsigned>(head.sequence),
             written ? "saved" : "could not be saved");
    return written;
}

void WakeModelStore::Revert() {
    const uint32_t sequences[kSlots] = {Read(0, nullptr), Read(1, nullptr)};
    const int newest = sequences[0] > sequences[1] ? 0 : 1;
    if (sequences[newest] == 0) {
        return;
    }
    auto partition = static_cast<const esp_partition_t*>(partition_);
    esp_partition_erase_range(partition, Offset(partition, newest), 0x1000);
    count_ = (Read(0, nullptr) != 0) + (Read(1, nullptr) != 0);
    ++revision_;
    ESP_LOGI(TAG, "Went back, %d trained wake words left", count_.load());
}
