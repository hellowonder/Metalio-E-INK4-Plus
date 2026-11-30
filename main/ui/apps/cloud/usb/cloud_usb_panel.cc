#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <cstdio>
#include <lvgl.h>
#include <esp_log.h>
#include <esp_err.h>
#include "ui/common/widgets/storage_error_text.h"
#include "boards/common/storage/sd_access.h"
#include "ui/common/runtime/page_lifecycle.h"
#include "ui/apps/cloud/usb/cloud_usb_panel.h"
#include "assets/lang_config.h"
#include "assets/lang_screen.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "infra/storage/sd_paths.h"
#include "boards/common/storage/usb_virtual_disk.h"
#include "boards/common/storage/usb_mtp.h"
#include "ui/common/drawing/font/ui_fonts.h"
#include "ui/common/runtime/haptic_feedback.h"
#include "ui/common/drawing/ui_scale.h"
#include "ui/common/drawing/ui_theme.h"

static constexpr const char* TAG = "CloudUsbPanel";

struct CloudUsbPanelUi {
    lv_obj_t* status_lbl = nullptr;
    lv_obj_t* capacity_lbl = nullptr;
    lv_obj_t* usb_btn = nullptr;
    lv_obj_t* usb_btn_lbl = nullptr;
    bool show_mtp = false;
    lv_obj_t* mtp_btn = nullptr;
    lv_obj_t* mtp_btn_lbl = nullptr;
    lv_obj_t* transfer_status = nullptr;
    unsigned protocol = 0;
    bool alive = false;
    bool capacity_applied = false;                     // 只消费一次查询结果
    std::shared_ptr<const SdCapacityResult> capacity;  // 工作任务和页面分别持有
};

static CloudUsbPanelUi s_ui;
static UiPageLifecycle s_page;

static std::atomic<bool> s_usb_changed{false};  // 工作任务只发布状态变化

static void SetStorageText(lv_obj_t* label, const char* text) {
    if (label && std::strcmp(lv_label_get_text(label), text) != 0) {
        lv_label_set_text(label, text);
    }
}

static const char* MtpErrorText(UsbMtp::Error error) {
    switch (error) {
        case UsbMtp::Error::UsbRoleBusy: return LangString_SETTINGS_STORAGE_MTP_ERR_ROLE;
        case UsbMtp::Error::SdNotMounted: return LangString_SETTINGS_STORAGE_MTP_ERR_SD_MISSING;
        case UsbMtp::Error::SdBusy: return LangString_SETTINGS_STORAGE_MTP_ERR_SD_BUSY;
        case UsbMtp::Error::MtpDriverInstall: return LangString_SETTINGS_STORAGE_MTP_ERR_DRIVER_INIT;
        case UsbMtp::Error::StorageRegister: return LangString_SETTINGS_STORAGE_MTP_ERR_STORAGE;
        case UsbMtp::Error::UsbDriverInstall: return LangString_SETTINGS_STORAGE_MTP_ERR_USB_START;
        case UsbMtp::Error::UsbDriverStop: return LangString_SETTINGS_STORAGE_MTP_ERR_USB_STOP;
        case UsbMtp::Error::MtpDriverStop: return LangString_SETTINGS_STORAGE_MTP_ERR_MTP_STOP;
        case UsbMtp::Error::WorkerTaskCreate: return LangString_SETTINGS_STORAGE_MTP_ERR_WORKER;
        case UsbMtp::Error::SdTransition: return LangString_SETTINGS_STORAGE_MTP_ERR_TRANSITION;
        case UsbMtp::Error::None: return LangString_SETTINGS_STORAGE_MTP_FAIL;
    }
    return LangString_SETTINGS_STORAGE_MTP_FAIL;
}

static void RefreshStorageUi() {
    if (!s_ui.alive) {
        return;
    }

    auto& sd = SdCardManager::GetInstance();
    auto& vd = UsbVirtualDisk::GetInstance();
    auto& mtp = UsbMtp::GetInstance();
    const bool exported = vd.IsSdExportedToHost();
    const bool has_card = sd.IsMounted() || vd.IsGadgetActive() || exported;
    const auto status = SdAccessStatus();
    const bool usable = !status && !exported && !vd.IsBusy();

    if (s_ui.status_lbl != nullptr) {
        if (status) {
            SetStorageText(s_ui.status_lbl, StorageErrorText(status));
        } else if (has_card) {
            SetStorageText(s_ui.status_lbl,
                           exported ? LangString_SETTINGS_STORAGE_PC_BUSY : LangString_SETTINGS_STORAGE_INSERTED);
        } else {
            SetStorageText(s_ui.status_lbl, LangString_SETTINGS_STORAGE_MISSING);
        }
    }

    if (!usable) {
        s_ui.capacity.reset();
        s_ui.capacity_applied = false;
    }
    if (s_ui.capacity_lbl != nullptr) {
        if (!has_card) {
            SetStorageText(s_ui.capacity_lbl, LangString_SETTINGS_STORAGE_CAP_DASH);
        } else if (!usable) {
            SetStorageText(s_ui.capacity_lbl, LangString_SETTINGS_STORAGE_CAP_EXPORT);
        } else {
            if (!s_ui.capacity || s_ui.capacity->mount_generation != SdAccessMountGeneration()) {
                s_ui.capacity = sd.QueryCapacityAsync();
                s_ui.capacity_applied = false;
            }
            if (!s_ui.capacity) {
                SetStorageText(s_ui.capacity_lbl, LangString_SETTINGS_STORAGE_CAP_FAIL);
            } else {
                const auto& request = *s_ui.capacity;
                char line[96];
                if (!request.ready.load(std::memory_order_acquire)) {
                    SetStorageText(s_ui.capacity_lbl, LangString_SETTINGS_STORAGE_CAP_DASH);
                } else if (request.ok) {
                    s_ui.capacity_applied = true;
                    const double gb = 1024.0 * 1024.0 * 1024.0;
                    std::snprintf(line, sizeof(line), LangString_SETTINGS_STORAGE_CAP_FMT,
                                  static_cast<double>(request.free_bytes) / gb,
                                  static_cast<double>(request.total_bytes) / gb);
                    SetStorageText(s_ui.capacity_lbl, line);
                } else {
                    s_ui.capacity_applied = true;
                    SetStorageText(s_ui.capacity_lbl, StorageErrorText(request.error));
                }
            }
        }
    }

    if (s_ui.usb_btn_lbl != nullptr) {
        SetStorageText(s_ui.usb_btn_lbl,
                       vd.IsGadgetActive() ? LangString_SETTINGS_STORAGE_USB_OFF : LangString_SETTINGS_STORAGE_USB_ON);
    }
    if (s_ui.usb_btn != nullptr) {
        const bool on = vd.IsGadgetActive();
        lv_obj_set_style_bg_color(s_ui.usb_btn, on ? UiColorForeground() : UiColorBackground(), 0);
        if (s_ui.usb_btn_lbl != nullptr) {
            lv_obj_set_style_text_color(s_ui.usb_btn_lbl, on ? UiColorBackground() : UiColorForeground(), 0);
        }
        // 忙时仍可点：翻转期望态，避免反复开关时点击被吞掉。
        const bool can_click = vd.IsSupported() && !mtp.IsActive() && !mtp.IsBusy() && (vd.IsGadgetActive() || has_card || vd.IsBusy());
        if (can_click) {
            lv_obj_add_flag(s_ui.usb_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_clear_state(s_ui.usb_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_clear_flag(s_ui.usb_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_state(s_ui.usb_btn, LV_STATE_DISABLED);
        }
    }
    if (s_ui.mtp_btn_lbl) SetStorageText(s_ui.mtp_btn_lbl, mtp.IsActive() ? LangString_SETTINGS_STORAGE_MTP_OFF : LangString_SETTINGS_STORAGE_MTP_ON);
    if (s_ui.mtp_btn) {
        const bool on = mtp.IsActive();
        lv_obj_set_style_bg_color(s_ui.mtp_btn, on ? UiColorForeground() : UiColorBackground(), 0);
        if (s_ui.mtp_btn_lbl) lv_obj_set_style_text_color(s_ui.mtp_btn_lbl, on ? UiColorBackground() : UiColorForeground(), 0);
        const bool can_click = mtp.IsSupported() && !mtp.IsBusy() && mtp.GetLastError() != UsbMtp::Error::UsbDriverStop &&
                               (on || (has_card && !vd.IsGadgetActive() && !vd.IsBusy()));
        if (can_click) {
            lv_obj_add_flag(s_ui.mtp_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_clear_state(s_ui.mtp_btn, LV_STATE_DISABLED);
        } else {
            lv_obj_clear_flag(s_ui.mtp_btn, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_state(s_ui.mtp_btn, LV_STATE_DISABLED);
        }
    }
    if (s_ui.transfer_status) {
        s_ui.protocol = mtp.ProtocolStatus();
        if (!s_ui.show_mtp) {
            const auto hint = vd.GetUiHint();
            const char* message = vd.IsSupported() ? UsbVirtualDisk::HintText(hint) : LangString_SETTINGS_STORAGE_USB_DISABLED;
            const int error = vd.LastError();
            if (error && (hint == UsbVirtualDisk::UiHint::EnableFailed || hint == UsbVirtualDisk::UiHint::DisableFailed)) {
                char detail[192];
                std::snprintf(detail, sizeof(detail), "%s\n%s (0x%X)", message, esp_err_to_name(error), unsigned(error));
                SetStorageText(s_ui.transfer_status, detail);
            } else {
                SetStorageText(s_ui.transfer_status, message);
            }
            return;
        }
        const auto state = mtp.GetState();
        const char* hint = LangString_SETTINGS_STORAGE_MTP_IDLE;
        if (!mtp.IsSupported()) hint = LangString_SETTINGS_STORAGE_MTP_DISABLED;
        else if (state == UsbMtp::State::Enabling) hint = LangString_SETTINGS_STORAGE_MTP_ENABLING;
        else if (state == UsbMtp::State::Disabling) hint = LangString_SETTINGS_STORAGE_MTP_DISABLING;
        else if (state == UsbMtp::State::Enabled && mtp.IsHostConnected() && s_ui.protocol) {
            char line[160];
            std::snprintf(line, sizeof(line), "%s\nMTP 0x%04X → 0x%04X",
                          LangString_SETTINGS_STORAGE_MTP_HOST_ENUMERATED, s_ui.protocol >> 16,
                          s_ui.protocol & 0xffff);
            SetStorageText(s_ui.transfer_status, line);
            return;
        }
        else if (state == UsbMtp::State::Enabled) {
            hint = mtp.IsHostConnected() ? LangString_SETTINGS_STORAGE_MTP_HOST_ENUMERATED
                                         : LangString_SETTINGS_STORAGE_MTP_WAIT_HOST;
        }
        else if (state == UsbMtp::State::Failed) {
            char detail[256];
            const char* reason = MtpErrorText(mtp.GetLastError());
            const int code = mtp.GetLastErrorCode();
            if (code != 0) {
                char code_line[40];
                std::snprintf(code_line, sizeof(code_line), LangString_SETTINGS_STORAGE_MTP_ERROR_CODE_FMT,
                              static_cast<unsigned>(code));
                std::snprintf(detail, sizeof(detail), "%s\n%s", reason, code_line);
            } else {
                std::snprintf(detail, sizeof(detail), "%s", reason);
            }
            if (mtp.IsActive() && mtp.GetLastError() != UsbMtp::Error::UsbDriverStop) {
                const size_t used = std::strlen(detail);
                if (used < sizeof(detail) - 2) {
                    std::snprintf(detail + used, sizeof(detail) - used, "\n%s",
                                  LangString_SETTINGS_STORAGE_MTP_PARTIAL);
                }
            }
            SetStorageText(s_ui.transfer_status, detail);
            return;
        }
        else if (state == UsbMtp::State::Busy) hint = LangString_SETTINGS_STORAGE_MTP_MODE_BUSY;
        if (state == UsbMtp::State::Enabling || state == UsbMtp::State::Disabling) {
            switch (mtp.GetProgress()) {
                case UsbMtp::Progress::Prepare: hint = LangString_SETTINGS_STORAGE_MTP_PROGRESS_PREPARE; break;
                case UsbMtp::Progress::Register: hint = LangString_SETTINGS_STORAGE_MTP_PROGRESS_REGISTER; break;
                case UsbMtp::Progress::StartUsb: hint = LangString_SETTINGS_STORAGE_MTP_PROGRESS_STARTUSB; break;
                case UsbMtp::Progress::Reconnect: hint = LangString_SETTINGS_STORAGE_MTP_PROGRESS_RECONNECT; break;
                case UsbMtp::Progress::StopUsb: hint = LangString_SETTINGS_STORAGE_MTP_PROGRESS_STOPUSB; break;
                case UsbMtp::Progress::StopClass: hint = LangString_SETTINGS_STORAGE_MTP_PROGRESS_STOPCLASS; break;
                case UsbMtp::Progress::Restore: hint = LangString_SETTINGS_STORAGE_MTP_PROGRESS_RESTORE; break;
                case UsbMtp::Progress::None: break;
            }
        }
        SetStorageText(s_ui.transfer_status, hint);
    }
}

static void OnUsbVirtualDiskNotify() {
    s_usb_changed.store(true, std::memory_order_release);
}

static void OnUsbButtonClicked(lv_event_t* /*e*/) {
    auto& vd = UsbVirtualDisk::GetInstance();
    if (!vd.IsSupported()) {
        return;
    }
    s_ui.show_mtp = false;
    vd.Toggle();
    RefreshStorageUi();
}

static void OnMtpButtonClicked(lv_event_t* /*e*/) {
    s_ui.show_mtp = true;
    UsbMtp::GetInstance().Toggle();
    RefreshStorageUi();
}

static lv_obj_t* AddCenterLabel(lv_obj_t* page, const char* text) {
    lv_obj_t* lbl = lv_label_create(page);
    lv_label_set_text(lbl, text);
    lv_obj_set_width(lbl, lv_pct(100));
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lbl, UiFont(), 0);
    lv_obj_set_style_text_color(lbl, UiColorForeground(), 0);
    lv_obj_clear_flag(lbl, LV_OBJ_FLAG_CLICKABLE);
    return lbl;
}

static lv_obj_t* AddTransferStatusBox(lv_obj_t* page) {
    lv_obj_t* box = lv_obj_create(page);
    lv_obj_remove_style_all(box);
    lv_obj_set_width(box, lv_pct(100));
    lv_obj_set_height(box, UiSy(140));
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(box, UiColorBackground(), 0);
    lv_obj_set_style_border_color(box, UiColorForeground(), 0);
    lv_obj_set_style_border_width(box, UiSx(1), 0);
    lv_obj_set_style_radius(box, UiSx(10), 0);
    lv_obj_set_style_pad_hor(box, UiSx(14), 0);
    lv_obj_set_style_pad_ver(box, UiSy(10), 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* label = lv_label_create(box);
    lv_obj_set_width(label, lv_pct(100));
    lv_obj_set_height(label, lv_pct(100));
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_font(label, UiFont(), 0);
    lv_obj_set_style_text_color(label, UiColorForeground(), 0);
    lv_obj_center(label);
    lv_obj_clear_flag(label, LV_OBJ_FLAG_CLICKABLE);
    return label;
}

void CloudUsbPanelBuild(lv_obj_t* page) {
    s_ui = {};
    s_ui.alive = true;
    s_ui.show_mtp = UsbMtp::GetInstance().IsActive() || UsbMtp::GetInstance().IsBusy();

    AddCenterLabel(page, LangString_CLOUD_USB_WAY);

    s_ui.usb_btn = lv_obj_create(page);
    lv_obj_remove_style_all(s_ui.usb_btn);
    lv_obj_set_width(s_ui.usb_btn, lv_pct(100));
    lv_obj_set_height(s_ui.usb_btn, UiSy(64));
    lv_obj_set_style_bg_opa(s_ui.usb_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_ui.usb_btn, UiColorForeground(), 0);
    lv_obj_set_style_border_width(s_ui.usb_btn, UiSx(2), 0);
    lv_obj_set_style_radius(s_ui.usb_btn, UiSx(16), 0);
    lv_obj_clear_flag(s_ui.usb_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ui.usb_btn, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(s_ui.usb_btn);
    lv_obj_add_event_cb(s_ui.usb_btn, OnUsbButtonClicked, LV_EVENT_CLICKED, nullptr);
    s_ui.usb_btn_lbl = lv_label_create(s_ui.usb_btn);
    SetStorageText(s_ui.usb_btn_lbl, LangString_SETTINGS_STORAGE_USB_ON);
    lv_obj_set_style_text_font(s_ui.usb_btn_lbl, UiFont(), 0);
    lv_obj_center(s_ui.usb_btn_lbl);
    lv_obj_clear_flag(s_ui.usb_btn_lbl, LV_OBJ_FLAG_CLICKABLE);

    AddCenterLabel(page, LangString_SETTINGS_STORAGE_MTP_WAY);
    s_ui.mtp_btn = lv_obj_create(page);
    lv_obj_remove_style_all(s_ui.mtp_btn);
    lv_obj_set_width(s_ui.mtp_btn, lv_pct(100));
    lv_obj_set_height(s_ui.mtp_btn, UiSy(64));
    lv_obj_set_style_bg_opa(s_ui.mtp_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_ui.mtp_btn, UiColorForeground(), 0);
    lv_obj_set_style_border_width(s_ui.mtp_btn, UiSx(2), 0);
    lv_obj_set_style_radius(s_ui.mtp_btn, UiSx(16), 0);
    lv_obj_clear_flag(s_ui.mtp_btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ui.mtp_btn, LV_OBJ_FLAG_CLICKABLE);
    HapticAttachClick(s_ui.mtp_btn);
    lv_obj_add_event_cb(s_ui.mtp_btn, OnMtpButtonClicked, LV_EVENT_CLICKED, nullptr);
    s_ui.mtp_btn_lbl = lv_label_create(s_ui.mtp_btn);
    lv_obj_set_style_text_font(s_ui.mtp_btn_lbl, UiFont(), 0);
    lv_obj_center(s_ui.mtp_btn_lbl);
    lv_obj_clear_flag(s_ui.mtp_btn_lbl, LV_OBJ_FLAG_CLICKABLE);
    s_ui.transfer_status = AddTransferStatusBox(page);
    s_ui.status_lbl = AddCenterLabel(page, "");
    s_ui.capacity_lbl = AddCenterLabel(page, "");

    auto& vd = UsbVirtualDisk::GetInstance();
    vd.SetUiNotify(OnUsbVirtualDiskNotify);
    UsbMtp::GetInstance().SetUiNotify(OnUsbVirtualDiskNotify);
    s_page.Bind(page, {[] {
        if (s_ui.protocol != UsbMtp::GetInstance().ProtocolStatus() || s_usb_changed.exchange(false) ||
            (s_ui.capacity && !s_ui.capacity_applied && s_ui.capacity->ready.load(std::memory_order_acquire))) {
            RefreshStorageUi();
        }
    }, nullptr, nullptr, 250}, true);
    RefreshStorageUi();
}

void CloudUsbPanelReset() {
    auto& vd = UsbVirtualDisk::GetInstance();
    UsbMtp::GetInstance().DisableIfActive();
    UsbMtp::GetInstance().SetUiNotify(nullptr);
    vd.DisableIfActive();
    vd.SetUiNotify(nullptr);
    s_page.Unbind();
    s_ui = {};
}
