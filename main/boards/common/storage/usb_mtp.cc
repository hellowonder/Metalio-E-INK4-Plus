#include "usb_mtp.h"
#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_TINYUSB_MTP_ENABLED
#include "usb_virtual_disk.h"
#include "config.h"

#include <atomic>
#include <mutex>
#include <esp_log.h>
#include <esp_private/usb_phy.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_mtp.h"
#include "device/usbd_pvt.h"
#include "SdCardManager.hpp"
#include "sd_access.h"
#include "sd_log_writer.h"
#include "usb_role.h"
#include "infra/tasks/task_create.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "boards/common/display/epdiy/panel/epd_board_adapter.h"
#include "hal/usb_serial_jtag_ll.h"

namespace {
constexpr char kTag[] = "UsbMtp";
constexpr uint32_t kDisconnectMs = 250;
std::atomic<UsbMtp::State> s_state{UsbMtp::State::Disabled};
std::atomic<UsbMtp::Error> s_last_error{UsbMtp::Error::None};
std::atomic<int> s_last_error_code{0};
std::atomic<bool> s_want_active{false};
std::atomic<bool> s_active{false};
std::atomic<bool> s_host_connected{false};
std::mutex s_mutex;
TaskHandle_t s_waiting_worker = nullptr;  // guarded by s_mutex
std::atomic<unsigned> s_protocol{0};  // command in high half, response in low half
std::atomic<bool> s_restart_required{false};
bool s_worker_running = false;  // guarded by s_mutex
UsbMtp::UiNotifyFn s_notify;
tinyusb_mtp_storage_handle_t s_storage = nullptr;
std::atomic<bool> s_driver_installed{false};
std::atomic<bool> s_role_owned{false};
std::atomic<bool> s_sd_quiesced{false};
bool s_standby_held = false;
bool s_phy_routed = false;

void RecordError(UsbMtp::Error error, esp_err_t code = ESP_OK) {
    auto expected = UsbMtp::Error::None;
    if (s_last_error.compare_exchange_strong(expected, error)) {
        s_last_error_code.store(static_cast<int>(code));
    }
}

constexpr uint16_t kConfigLength = TUD_CONFIG_DESC_LEN + TUD_MTP_DESC_LEN;
const tusb_desc_device_t s_device = {
    .bLength = sizeof(tusb_desc_device_t), .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200, .bDeviceClass = 0, .bDeviceSubClass = 0, .bDeviceProtocol = 0,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE, .idVendor = 0x303A, .idProduct = 0x4040,
    .bcdDevice = 0x0100, .iManufacturer = 1, .iProduct = 2, .iSerialNumber = 3,
    .bNumConfigurations = 1,
};
const uint8_t s_fs_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, kConfigLength, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_MTP_DESCRIPTOR(0, 4, 0x81, 64, 1, 0x02, 0x82, 64),
};
const uint8_t s_hs_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, kConfigLength, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_MTP_DESCRIPTOR(0, 4, 0x81, 64, 1, 0x02, 0x82, 512),
};
const char* const s_strings[] = { (const char[]){0x09,0x04}, BOARD_USB_MANUFACTURER,
    "Metalio Ink MTP", "123456", "MTP" };

void Notify() {
    UsbMtp::UiNotifyFn fn;
    { std::lock_guard<std::mutex> lock(s_mutex); fn = s_notify; }
    if (fn) fn();
}

std::atomic<UsbMtp::Progress> s_progress{UsbMtp::Progress::None};
void ProgressChanged(UsbMtp::Progress step) {
    s_progress.store(step);
    Notify();
}

void RouteToDevice() { epd_board_adapter_ana_sw_set(false); }
void RouteToDebug() {
    usb_serial_jtag_ll_enable_bus_clock(true);
    usb_serial_jtag_ll_phy_enable_pad(false);
    epd_board_adapter_ana_sw_set(true);
    vTaskDelay(pdMS_TO_TICKS(kDisconnectMs));
    usb_serial_jtag_ll_phy_set_defaults();
    usb_serial_jtag_ll_phy_enable_pad(true);
}

void UsbEventCb(tinyusb_event_t* event, void*) {
    if (!event) return;
    if (event->id == TINYUSB_EVENT_ATTACHED) {
        SdAccessSetMtpTask(true);
        s_host_connected.store(true);
        ESP_LOGI(kTag, "USB host enumeration complete");
        Notify();
    } else if (event->id == TINYUSB_EVENT_DETACHED) {
        SdAccessSetMtpTask(false);
        s_protocol.store(0);
        s_host_connected.store(false);
        ESP_LOGI(kTag, "USB host detached");
        Notify();
    }
}

void ResumeSd() {
    if (!s_sd_quiesced) return;
    SdAccessResume();
    s_sd_quiesced = false;
    SdLogWriter_OnSdMounted();
}

bool StopMtp() {
    ESP_LOGI(kTag, "stop begin active=%d driver=%d storage=%d", s_active.load(), s_driver_installed.load(),
             s_storage != nullptr);
    if (s_driver_installed) {
        ProgressChanged(UsbMtp::Progress::StopUsb);
        tud_disconnect();
        vTaskDelay(pdMS_TO_TICKS(kDisconnectMs));
        const esp_err_t err = tinyusb_driver_uninstall();
        SdAccessSetMtpTask(false);
        if (err != ESP_OK) {
            s_restart_required.store(true);
            RecordError(UsbMtp::Error::UsbDriverStop, err);
            ESP_LOGE(kTag, "USB driver uninstall failed code=%s", esp_err_to_name(err));
            return false;
        }
        s_driver_installed = false;
        ESP_LOGI(kTag, "USB device stack stopped");
    }
    // Disconnecting the host can leave an MTP transaction marked in-flight.
    // tinyusb_mtp_unregister_storage() rejects that state, while uninstalling
    // the MTP driver resets/cancels transfers and frees its storage table.
    // The USB stack has already been stopped above, so tear down the MTP class
    // as a whole instead of trying to unregister an individual live handle.
    ProgressChanged(UsbMtp::Progress::StopClass);
    const esp_err_t mtp_err = tinyusb_mtp_uninstall_driver();
    if (mtp_err != ESP_OK && mtp_err != ESP_ERR_INVALID_STATE) {
        RecordError(UsbMtp::Error::MtpDriverStop, mtp_err);
        ESP_LOGE(kTag, "MTP driver uninstall failed code=%s", esp_err_to_name(mtp_err));
        return false;
    }
    if (s_storage) {
        s_storage = nullptr;
        ESP_LOGI(kTag, "MTP storage released with class driver");
    }
    if (s_phy_routed) { RouteToDebug(); s_phy_routed = false; }
    s_host_connected.store(false);
    s_active.store(false);
    if (s_standby_held) { PowerPolicy::GetInstance().Release(PowerNeed::UsbVirtualDisk); s_standby_held = false; }
    if (s_role_owned) { UsbRoleRelease(UsbRole::DiskDevice); s_role_owned = false; }
    ProgressChanged(UsbMtp::Progress::Restore);
    ResumeSd();
    ESP_LOGI(kTag, "stop complete");
    return true;
}

bool StartMtp() {
    ESP_LOGI(kTag, "start begin sd_mounted=%d", SdCardManager::GetInstance().IsMounted());
    if (!UsbRoleAcquire(UsbRole::DiskDevice)) {
        RecordError(UsbMtp::Error::UsbRoleBusy);
        ESP_LOGW(kTag, "start rejected USB role owner=%d", static_cast<int>(UsbRoleOwner().load()));
        return false;
    }
    s_role_owned = true;
    if (!SdCardManager::GetInstance().IsMounted()) {
        RecordError(UsbMtp::Error::SdNotMounted);
        ESP_LOGE(kTag, "start failed SD card is not mounted");
        return false;
    }
    SdLogWriter_OnSdUnmounting();
    ProgressChanged(UsbMtp::Progress::Prepare);
    SdAccessQuiesce();
    s_sd_quiesced = true;
    if (!SdAccessIsIdle()) {
        RecordError(UsbMtp::Error::SdBusy);
        ESP_LOGW(kTag, "start failed SD access did not quiesce pending=%u", SdAccessPending());
        return false;
    }
    tinyusb_mtp_driver_config_t mtp_cfg = { .manufacturer = BOARD_USB_MANUFACTURER,
        .model = "Metalio Ink", .version = "1.0", .serial = "123456", .friendly_name = "Metalio Ink" };
    esp_err_t err = tinyusb_mtp_install_driver(&mtp_cfg);
    if (err != ESP_OK) {
        RecordError(UsbMtp::Error::MtpDriverInstall, err);
        ESP_LOGE(kTag, "MTP driver install failed code=%s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(kTag, "MTP class driver installed");
    tinyusb_mtp_storage_config_t storage_cfg = { .base_path = SD_MOUNT_POINT,
        .display_name = "SD Card", .removable = true };
    ProgressChanged(UsbMtp::Progress::Register);
    err = tinyusb_mtp_register_storage(&storage_cfg, &s_storage);
    if (err != ESP_OK) {
        RecordError(UsbMtp::Error::StorageRegister, err);
        ESP_LOGE(kTag, "storage registration failed path=%s code=%s", storage_cfg.base_path, esp_err_to_name(err));
        tinyusb_mtp_uninstall_driver(); return false;
    }
    ESP_LOGI(kTag, "storage registered path=%s name=%s", storage_cfg.base_path, storage_cfg.display_name);
    tinyusb_config_t cfg = TINYUSB_CONFIG_HIGH_SPEED(UsbEventCb, nullptr);
    cfg.task = TINYUSB_TASK_CUSTOM(TINYUSB_DEFAULT_TASK_SIZE, TINYUSB_DEFAULT_TASK_PRIO, 0);
    cfg.descriptor.device = &s_device;
    cfg.descriptor.full_speed_config = s_fs_desc;
    cfg.descriptor.high_speed_config = s_hs_desc;
    cfg.descriptor.string = (const char**)s_strings;
    cfg.descriptor.string_count = sizeof(s_strings) / sizeof(s_strings[0]);
    ProgressChanged(UsbMtp::Progress::StartUsb);
    err = tinyusb_driver_install(&cfg);
    if (err != ESP_OK) {
        RecordError(UsbMtp::Error::UsbDriverInstall, err);
        ESP_LOGE(kTag, "USB device install failed code=%s", esp_err_to_name(err));
        return false;
    }
    s_driver_installed = true;
    ProgressChanged(UsbMtp::Progress::Reconnect);
    ESP_LOGI(kTag, "USB device stack installed, reconnecting host");
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(kDisconnectMs));
    RouteToDevice();
    s_phy_routed = true;
    s_host_connected.store(false);
    s_protocol.store(0);
    s_active.store(true);
    PowerPolicy::GetInstance().Acquire(PowerNeed::UsbVirtualDisk);
    s_standby_held = true;
    return true;
}

void Worker(void*) {
    for (;;) {
        const bool enable = s_want_active.load();
        s_state.store(enable ? UsbMtp::State::Enabling : UsbMtp::State::Disabling);
        Notify();
        bool ok = true;
        if (enable && !s_active.load()) {
            {
                SdAccessTransition transition;
                if (!transition) {
                    RecordError(UsbMtp::Error::SdTransition);
                    ok = false;
                } else {
                    ok = StartMtp();
                }
            }
            // Host storage requests run on TinyUSB's task after the transition lock is released.
            if (ok) tud_connect();
            if (!ok) {
                ESP_LOGE(kTag, "start failed, rolling back partial resources");
                ok = StopMtp() && ok;
            }
        } else if (!enable && (s_active.load() || s_role_owned || s_driver_installed || s_storage)) {
            ok = StopMtp();
        }
        if (!ok) {
            {
                std::lock_guard<std::mutex> lock(s_mutex);
                s_want_active.store(s_active.load() || s_role_owned || s_driver_installed ||
                                    s_storage != nullptr || s_sd_quiesced);
                s_state.store(UsbMtp::State::Failed);
                s_worker_running = false;
            }
            ESP_LOGE(kTag, "operation failed; resources retained active=%d role=%d driver=%d storage=%d sd_quiesced=%d",
                     s_active.load(), s_role_owned.load(), s_driver_installed.load(), s_storage != nullptr,
                     s_sd_quiesced.load());
            Notify();
            vTaskDelete(nullptr);
            return;
        }
        if (s_want_active.load() != s_active.load()) {
            ESP_LOGI(kTag, "coalesced request requires follow-up target=%d active=%d", s_want_active.load(), s_active.load());
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_want_active.load() != s_active.load()) continue;
            s_state.store(s_active.load() ? UsbMtp::State::Enabled : UsbMtp::State::Disabled);
            if (enable) s_waiting_worker = xTaskGetCurrentTaskHandle();
            else s_worker_running = false;
        }
        ESP_LOGI(kTag, "worker idle active=%d", s_active.load());
        Notify();
        if (enable) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        vTaskDelete(nullptr);
        return;
    }
}

void Schedule(bool enable) {
    bool start_worker = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_restart_required.load()) return;
        if (s_waiting_worker) {
            xTaskNotifyGive(s_waiting_worker);
            s_waiting_worker = nullptr;
        }
        s_progress.store(UsbMtp::Progress::None);
        s_want_active.store(enable);
        if (!s_worker_running) {
            s_last_error.store(UsbMtp::Error::None);
            s_last_error_code.store(0);
            s_worker_running = true;
            start_worker = true;
        }
        s_state.store(enable ? UsbMtp::State::Enabling : UsbMtp::State::Disabling);
    }
    ESP_LOGI(kTag, "request target=%d active=%d worker_start=%d", enable, s_active.load(), start_worker);
    if (start_worker && FirmwareCreateTask(Worker, "usb_mtp", 8192, nullptr, 5, nullptr, 0,
                                           0) != pdPASS) {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_worker_running = false;
        s_want_active.store(s_active.load());
        s_state.store(UsbMtp::State::Failed);
        RecordError(UsbMtp::Error::WorkerTaskCreate);
        ESP_LOGE(kTag, "worker task creation failed");
    }
    Notify();
}
}

// The bundled esp_tinyusb scanner interprets the two enumeration sentinels
// backwards. Translate only these two operations, keeping the wire command intact.
using EnumerationHandler = int32_t (*)(tud_mtp_cb_data_t*);
static int32_t Enumerate(tud_mtp_cb_data_t* data, EnumerationHandler handler) {
    auto command = *data->command_container;
    const auto parent = command.params[2];
    if (parent != 0 && parent != UINT32_MAX) return handler(data);
    command.params[2] = parent == UINT32_MAX ? 0 : UINT32_MAX;
    const auto* original = data->command_container;
    data->command_container = &command;
    const auto result = handler(data);
    data->command_container = original;
    return result;
}
extern "C" int32_t __real_mtp_op_get_object_handles(tud_mtp_cb_data_t*);
extern "C" int32_t __real_mtp_op_get_num_objects(tud_mtp_cb_data_t*);
extern "C" int32_t __wrap_mtp_op_get_object_handles(tud_mtp_cb_data_t* data) {
    return Enumerate(data, __real_mtp_op_get_object_handles);
}
extern "C" int32_t __wrap_mtp_op_get_num_objects(tud_mtp_cb_data_t* data) {
    return Enumerate(data, __real_mtp_op_get_num_objects);
}
extern "C" int32_t tud_mtp_response_complete_cb(tud_mtp_cb_data_t* data) {
    s_protocol.store((static_cast<unsigned>(data->command_container->header.code) << 16) |
                     data->io_container.header->code);
    return 0;
}
unsigned UsbMtp::ProtocolStatus() const { return s_protocol.load(); }
bool UsbMtp::IsSupported() const { return true; }
bool UsbMtp::IsActive() const {
    return s_active.load() || s_role_owned.load() || s_driver_installed.load() || s_sd_quiesced.load();
}
UsbMtp::Progress UsbMtp::GetProgress() const { return s_progress.load(); }
bool UsbMtp::IsHostConnected() const { return s_host_connected.load(); }
bool UsbMtp::IsBusy() const { auto s = s_state.load(); return s == State::Enabling || s == State::Disabling; }
UsbMtp::State UsbMtp::GetState() const { return IsSupported() ? s_state.load() : State::Unsupported; }
UsbMtp::Error UsbMtp::GetLastError() const { return s_last_error.load(); }
int UsbMtp::GetLastErrorCode() const { return s_last_error_code.load(); }
void UsbMtp::SetUiNotify(UiNotifyFn fn) { std::lock_guard<std::mutex> lock(s_mutex); s_notify = std::move(fn); }
void UsbMtp::Toggle() {
    if (!IsSupported()) return;
    if (IsBusy()) { ESP_LOGI(kTag, "toggle ignored while operation is active"); return; }
    if (UsbVirtualDisk::GetInstance().IsGadgetActive() || UsbVirtualDisk::GetInstance().IsBusy()) {
        ESP_LOGW(kTag, "toggle rejected because MSC is active or switching");
        s_state.store(State::Busy); Notify(); return;
    }
    Schedule(!IsActive());
}
void UsbMtp::DisableIfActive() {
    if (IsActive() || IsBusy()) {
        ESP_LOGI(kTag, "page exit requests serialized shutdown");
        Schedule(false);
    }
}

#else
bool UsbMtp::IsSupported() const { return false; }
bool UsbMtp::IsActive() const { return false; }
bool UsbMtp::IsHostConnected() const { return false; }
bool UsbMtp::IsBusy() const { return false; }
unsigned UsbMtp::ProtocolStatus() const { return 0; }
UsbMtp::State UsbMtp::GetState() const { return State::Unsupported; }
UsbMtp::Progress UsbMtp::GetProgress() const { return Progress::None; }
UsbMtp::Error UsbMtp::GetLastError() const { return Error::None; }
int UsbMtp::GetLastErrorCode() const { return 0; }
void UsbMtp::SetUiNotify(UiNotifyFn) {}
void UsbMtp::Toggle() {}
void UsbMtp::DisableIfActive() {}
#endif

UsbMtp& UsbMtp::GetInstance() { static UsbMtp instance; return instance; }
